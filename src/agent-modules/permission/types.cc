#include "agent-modules/permission/types.h"

#include <algorithm>
#include <cctype>
#include <fnmatch.h>

#include "shared/strings.h"

namespace mcode::agent_modules::permission {
namespace {

bool MatchName(const std::string& pattern, const std::string& name) {
  return fnmatch(pattern.c_str(), name.c_str(), FNM_CASEFOLD) == 0;
}

}  // namespace

const char* BehaviorName(Behavior behavior) {
  switch (behavior) {
    case Behavior::kAllow:
      return "allow";
    case Behavior::kDeny:
      return "deny";
    case Behavior::kAsk:
      return "ask";
  }
  return "ask";
}

bool ParseBehavior(const std::string& text, Behavior& out) {
  if (text == "allow") {
    out = Behavior::kAllow;
    return true;
  }
  if (text == "deny") {
    out = Behavior::kDeny;
    return true;
  }
  if (text == "ask") {
    out = Behavior::kAsk;
    return true;
  }
  return false;
}

const char* ModeName(Mode mode) {
  switch (mode) {
    case Mode::kDefault:
      return "default";
    case Mode::kAcceptEdits:
      return "acceptEdits";
    case Mode::kBypassPermissions:
      return "bypassPermissions";
    case Mode::kAuto:
      return "auto";
    case Mode::kDontAsk:
      return "dontAsk";
    case Mode::kOff:
      return "off";
  }
  return "default";
}

bool ParseMode(const std::string& text, Mode& out) {
  if (text == "default" || text == "ask") {
    out = Mode::kDefault;
    return true;
  }
  if (text == "acceptEdits") {
    out = Mode::kAcceptEdits;
    return true;
  }
  if (text == "bypassPermissions" || text == "full") {
    out = Mode::kBypassPermissions;
    return true;
  }
  if (text == "auto" || text == "smart") {
    out = Mode::kAuto;
    return true;
  }
  if (text == "dontAsk") {
    out = Mode::kDontAsk;
    return true;
  }
  if (text == "off") {
    out = Mode::kOff;
    return true;
  }
  return false;
}

const char* RuleSourceName(RuleSource source) {
  switch (source) {
    case RuleSource::kGlobal:
      return "global";
    case RuleSource::kAgent:
      return "agent";
    case RuleSource::kSession:
      return "session";
  }
  return "global";
}

bool IsSensitivePath(const std::string& path) {
  const std::string normalized = shared::ReplaceAll(path, "\\", "/");
  const std::vector<std::string> segments = shared::Split(normalized, '/');
  for (const std::string& segment : segments) {
    if (segment == ".git" || segment == ".svn" || segment == ".hg" || segment == ".bzr" ||
        segment == ".jj" || segment == ".sl" || segment == ".ssh" || segment == ".aws" ||
        segment == ".azure" || segment == ".gcloud" || segment == ".kube") {
      return true;
    }
  }
  const std::string name = std::filesystem::path(normalized).filename().string();
  static const char* const kPatterns[] = {
      ".env",   ".env.*",  "*.key",   "*.pem",      "*.p12",   "*.pfx",  ".npmrc",
      "id_rsa", "id_dsa",  "id_ecdsa", "id_ed25519", ".netrc",  ".pypirc",
      ".git-credentials", ".pgpass", ".npmrc",    "credentials"};
  for (const char* pattern : kPatterns) {
    if (MatchName(pattern, name)) return true;
  }
  return false;
}

bool IsDangerousFile(const std::string& path) {
  const std::string name = shared::ToLower(std::filesystem::path(path).filename().string());
  static const char* const kFiles[] = {
      ".gitconfig", ".gitmodules", ".bashrc",  ".bash_profile", ".zshrc",
      ".zprofile",  ".profile",    ".ripgreprc", ".mcp.json",   "id_rsa",
      "id_dsa",     "id_ecdsa",    "id_ed25519", "credentials", ".netrc",
      ".pypirc",    ".git-credentials", ".pgpass", ".mysql_history", ".psql_history",
      ".bash_history", ".zsh_history", ".dockercfg"};
  for (const char* file : kFiles) {
    if (name == file) return true;
  }
  return false;
}

}  // namespace mcode::agent_modules::permission
