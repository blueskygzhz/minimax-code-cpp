#include "agent-runtime/http.h"

#include <cstdlib>
#include <fstream>
#include <optional>

#include "httplib.h"

namespace mcode::agent_runtime {
namespace {

struct ParsedUrl {
  bool https = false;
  std::string host;
  int port = 0;
  std::string path;  // includes query string
};

std::optional<ParsedUrl> ParseUrl(const std::string& url) {
  ParsedUrl parsed;
  std::string rest;
  if (url.rfind("https://", 0) == 0) {
    parsed.https = true;
    parsed.port = 443;
    rest = url.substr(8);
  } else if (url.rfind("http://", 0) == 0) {
    parsed.port = 80;
    rest = url.substr(7);
  } else {
    return std::nullopt;
  }

  std::size_t slash = rest.find('/');
  std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
  parsed.path = slash == std::string::npos ? "/" : rest.substr(slash);

  std::size_t colon = authority.rfind(':');
  if (colon != std::string::npos && authority.find(']') == std::string::npos) {
    parsed.host = authority.substr(0, colon);
    parsed.port = std::atoi(authority.substr(colon + 1).c_str());
  } else {
    parsed.host = authority;
  }
  if (parsed.host.empty()) return std::nullopt;
  return parsed;
}

// Parses "http://host:port" (optionally with a trailing slash) from a proxy variable.
std::optional<std::pair<std::string, int>> ParseProxy(const std::string& value) {
  if (value.empty()) return std::nullopt;
  std::string rest = value;
  if (rest.rfind("http://", 0) == 0) rest = rest.substr(7);
  if (rest.rfind("https://", 0) == 0) rest = rest.substr(8);
  while (!rest.empty() && rest.back() == '/') rest.pop_back();
  std::size_t colon = rest.rfind(':');
  if (colon == std::string::npos) return std::make_pair(rest, 80);
  return std::make_pair(rest.substr(0, colon), std::atoi(rest.substr(colon + 1).c_str()));
}

std::string EnvFirst(const char* upper, const char* lower) {
  if (const char* value = std::getenv(upper); value && *value) return value;
  if (const char* value = std::getenv(lower); value && *value) return value;
  return "";
}

// True when NO_PROXY lists the host (or "*"), or the host is loopback.
bool BypassProxy(const std::string& host) {
  if (host == "localhost" || host == "127.0.0.1" || host == "::1") return true;
  std::string list = EnvFirst("NO_PROXY", "no_proxy");
  std::size_t start = 0;
  while (start <= list.size()) {
    std::size_t comma = list.find(',', start);
    std::string entry = list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
    while (!entry.empty() && entry.front() == ' ') entry.erase(0, 1);
    while (!entry.empty() && entry.back() == ' ') entry.pop_back();
    if (!entry.empty() && entry[0] == '.') entry.erase(0, 1);
    if (entry == "*" || (!entry.empty() && (host == entry || (host.size() > entry.size() &&
                                                              host.compare(host.size() - entry.size(), entry.size(), entry) == 0 &&
                                                              host[host.size() - entry.size() - 1] == '.')))) {
      return true;
    }
    if (comma == std::string::npos) break;
    start = comma + 1;
  }
  return false;
}

class HttplibTransport : public HttpTransport {
 public:
  HttpResult PostStream(const HttpRequest& request, const StatusHandler& on_status,
                        const BodyHandler& on_body) override {
    HttpResult result;
    auto parsed = ParseUrl(request.url);
    if (!parsed) {
      result.error = "unsupported URL: " + request.url;
      return result;
    }

    std::string proxy_env = parsed->https ? EnvFirst("HTTPS_PROXY", "https_proxy")
                                          : EnvFirst("HTTP_PROXY", "http_proxy");
    std::optional<std::pair<std::string, int>> proxy =
        BypassProxy(parsed->host) ? std::nullopt : ParseProxy(proxy_env);

    httplib::Request req;
    req.method = "POST";
    req.path = parsed->path;
    for (const auto& [name, value] : request.headers) {
      req.set_header(name, value);
    }
    req.body = request.body;
    std::vector<std::pair<std::string, std::string>> response_headers;
    req.response_handler = [&on_status, &response_headers](const httplib::Response& response) {
      response_headers.clear();
      for (const auto& [name, value] : response.headers) {
        response_headers.emplace_back(name, value);
      }
      on_status(response.status);
      return true;
    };
    req.content_receiver = [&on_body](const char* data, std::size_t size, std::uint64_t,
                                      std::uint64_t) { return on_body(data, size); };

    httplib::Response response;
    httplib::Error error = httplib::Error::Success;
    bool sent = false;
    if (parsed->https) {
      httplib::SSLClient client(parsed->host, parsed->port);
      Configure(client, proxy);
      ConfigureTrust(client);
      sent = client.send(req, response, error);
    } else {
      httplib::Client client(parsed->host, parsed->port);
      Configure(client, proxy);
      sent = client.send(req, response, error);
    }

    if (!sent) {
      result.error = "request failed: " + httplib::to_string(error);
      return result;
    }
    result.transport_ok = true;
    result.status = response.status;
    result.headers = std::move(response_headers);
    return result;
  }

 private:
  template <typename Client>
  static void Configure(Client& client, const std::optional<std::pair<std::string, int>>& proxy) {
    client.set_connection_timeout(30, 0);
    client.set_read_timeout(600, 0);
    client.set_write_timeout(60, 0);
    if (proxy) client.set_proxy(proxy->first, proxy->second);
  }

  // Configures the trust store for an SSL client, since OpenSSL 1.1+ does not
  // always find the system bundle by itself.
  static void ConfigureTrust(httplib::SSLClient& client) {
    if (std::string bundle = CaBundlePath(); !bundle.empty()) {
      client.set_ca_cert_path(bundle);
    }
    client.enable_server_certificate_verification(true);
  }

  static std::string CaBundlePath() {
    std::string override_path = EnvFirst("SSL_CERT_FILE", "CURL_CA_BUNDLE");
    if (!override_path.empty()) return override_path;
    static const char* const kCandidates[] = {
        "/etc/pki/tls/certs/ca-bundle.crt",        // RHEL / CentOS
        "/etc/ssl/certs/ca-certificates.crt",      // Debian / Ubuntu
        "/etc/ssl/cert.pem",                       // macOS / Alpine
    };
    for (const char* candidate : kCandidates) {
      if (std::ifstream(candidate).good()) return candidate;
    }
    return "";
  }
};

}  // namespace

std::unique_ptr<HttpTransport> CreateHttplibTransport() {
  return std::make_unique<HttplibTransport>();
}

}  // namespace mcode::agent_runtime
