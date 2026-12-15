#include <ctime>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "agent-runtime/provider.h"

namespace mcode::agent_runtime {
namespace {

class MockHttpTransport : public HttpTransport {
 public:
  explicit MockHttpTransport(std::vector<std::pair<std::string, std::string>> headers)
      : headers_(std::move(headers)) {}

  HttpResult PostStream(const HttpRequest&, const StatusHandler& on_status,
                        const BodyHandler& on_body) override {
    on_status(status_);
    constexpr char kErrorBody[] = "rate limited";
    on_body(kErrorBody, sizeof(kErrorBody) - 1);
    return HttpResult{true, status_, {}, headers_};
  }

 private:
  static constexpr int status_ = 429;
  std::vector<std::pair<std::string, std::string>> headers_;
};

class TestSink : public StreamEventSink {
 public:
  void OnEvent(const std::string&, const std::string&) override {}
  AssistantMessage Finish(int) override { return {}; }
};

AssistantMessage RunFailureWithHeaders(
    const std::vector<std::pair<std::string, std::string>>& headers) {
  MockHttpTransport transport(headers);
  HttpRequest request;
  ModelConfig model;
  model.id = "test-model";
  TestSink sink;
  return RunStream(transport, request, Api::kOpenAICompletions, model, sink);
}

TEST(ProviderRetryAfterTest, ReadsMixedCaseMillisecondHeaderThroughRunStream) {
  const AssistantMessage message = RunFailureWithHeaders(
      {{"rEtRy-AfTeR-Ms", "200"}, {"Retry-After", "30"}});

  EXPECT_EQ(message.http_status, 429);
  ASSERT_TRUE(message.retry_after_ms.has_value());
  EXPECT_EQ(*message.retry_after_ms, 200);
}

TEST(ProviderRetryAfterTest, ParsesHttpDateFromMixedCaseHeaderThroughRunStream) {
  const std::time_t retry_at = std::time(nullptr) + 30;
  std::tm utc{};
  ASSERT_NE(gmtime_r(&retry_at, &utc), nullptr);
  char date[64]{};
  ASSERT_NE(std::strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S GMT", &utc), 0u);

  const AssistantMessage message = RunFailureWithHeaders({{"rEtRy-AfTeR", date}});

  ASSERT_TRUE(message.retry_after_ms.has_value());
  EXPECT_GT(*message.retry_after_ms, 25000);
  EXPECT_LE(*message.retry_after_ms, 30000);
}

TEST(ProviderRetryAfterTest, KeepsValidZeroDistinctFromMissingHeader) {
  const AssistantMessage message = RunFailureWithHeaders({{"Retry-After-Ms", "0"}});

  ASSERT_TRUE(message.retry_after_ms.has_value());
  EXPECT_EQ(*message.retry_after_ms, 0);
}

TEST(ProviderRetryAfterTest, IgnoresInvalidHeader) {
  const AssistantMessage message = RunFailureWithHeaders({{"Retry-After", "not a date"}});

  EXPECT_FALSE(message.retry_after_ms.has_value());
}

}  // namespace
}  // namespace mcode::agent_runtime
