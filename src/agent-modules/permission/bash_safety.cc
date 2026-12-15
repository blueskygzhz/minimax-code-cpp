#include "agent-modules/permission/bash_safety.h"

#include <cctype>
#include <set>

#include "shared/strings.h"

namespace mcode::agent_modules::permission {
namespace {

bool IsBlank(char c) { return c == ' ' || c == '\t'; }

std::string TrimQuotes(const std::string& value) {
  std::string out = shared::Trim(value);
  if (out.size() >= 2 && ((out.front() == '\'' && out.back() == '\'') ||
                          (out.front() == '"' && out.back() == '"'))) {
    out = out.substr(1, out.size() - 2);
  }
  return out;
}

}  // namespace

std::vector<std::string> SplitShellCommands(const std::string& command) {
  std::vector<std::string> parts;
  std::string current;
  bool in_single = false;
  bool in_double = false;
  for (std::size_t i = 0; i < command.size(); ++i) {
    const char c = command[i];
    if (c == '\'' && !in_double) in_single = !in_single;
    if (c == '"' && !in_single) in_double = !in_double;
    if (in_single || in_double) {
      current.push_back(c);
      continue;
    }
    if (c == ';' || c == '\n' || c == '|' ||
        (c == '&' && i + 1 < command.size() && command[i + 1] == '&')) {
      parts.push_back(shared::Trim(current));
      current.clear();
      if ((c == '|' || c == '&') && i + 1 < command.size() && command[i + 1] == c) ++i;
      continue;
    }
    current.push_back(c);
  }
  parts.push_back(shared::Trim(current));
  std::vector<std::string> out;
  for (const std::string& part : parts) {
    if (!part.empty()) out.push_back(part);
  }
  return out;
}

bool IsDangerousCommand(const std::string& command) {
  const std::string lower = shared::ToLower(command);
  static const char* const kPatterns[] = {
      "rm -rf /",        "rm -fr /",       "rm -rf /*",      "mkfs",
      "dd if=/dev/zero", "shutdown",       "reboot",         ":(){",
      "chmod -r 777 /",  "chmod -R 777 /", "> /dev/sda",     "sudo ",
      "su -",            "dd if=/dev/random", "wipefs",      "parted",
      "fdisk",           "kill -9 -1",     "chown -R /",     "mv / /dev/null",
  };
  for (const char* pattern : kPatterns) {
    if (lower.find(shared::ToLower(pattern)) != std::string::npos) return true;
  }
  return false;
}

std::string FirstCommandWord(const std::string& command) {
  const std::string trimmed = shared::Trim(command);
  std::string rest = trimmed;
  // Skip leading VAR=value assignments.
  while (true) {
    const std::size_t space = rest.find(' ');
    if (space == std::string::npos) break;
    const std::string token = rest.substr(0, space);
    if (token.find('=') != std::string::npos && token[0] != '-' &&
        token.find('/') == std::string::npos) {
      rest = shared::TrimLeft(rest.substr(space + 1));
      continue;
    }
    break;
  }
  std::size_t end = 0;
  while (end < rest.size() && !IsBlank(rest[end])) ++end;
  return TrimQuotes(rest.substr(0, end));
}

bool IsSafeFirstWord(const std::string& word) {
  static const std::set<std::string> kSafe = {
      "ls",    "cat",    "head",  "tail",   "wc",     "pwd",    "echo",  "printf",
      "grep",  "rg",     "find",  "stat",   "file",   "du",     "df",    "tree",
      "git",   "go",     "cargo", "npm",    "pnpm",   "yarn",   "make",  "cmake",
      "python", "python3", "node", "pytest", "vitest", "jest",  "ctest", "true",
      "test",  "which",  "type",  "env",    "date",   "uname",  "whoami", "sleep",
  };
  return kSafe.count(word) > 0;
}

std::vector<std::string> WriteTargets(const std::string& command) {
  std::vector<std::string> targets;
  const std::vector<std::string> parts = SplitShellCommands(command);
  for (const std::string& part : parts) {
    const std::string trimmed = shared::Trim(part);
    const std::string word = FirstCommandWord(trimmed);
    if (word == "tee" || word == "rm" || word == "mv" || word == "cp" || word == "touch" ||
        word == "mkdir" || word == "truncate" || word == "sed") {
      // Every non-flag argument may be a path; over-approximating is safe.
      std::vector<std::string> tokens = shared::Split(trimmed, ' ');
      for (const std::string& token : tokens) {
        if (!token.empty() && token[0] != '-') {
          targets.push_back(TrimQuotes(token));
        }
      }
    }
    // Redirections: > path, >> path (outside quotes is approximated).
    for (std::size_t i = 0; i < part.size(); ++i) {
      if (part[i] != '>') continue;
      std::size_t start = i + 1;
      if (start < part.size() && part[start] == '>') ++start;
      while (start < part.size() && IsBlank(part[start])) ++start;
      std::size_t end = start;
      while (end < part.size() && !IsBlank(part[end]) && part[end] != '&') ++end;
      if (end > start) targets.push_back(TrimQuotes(part.substr(start, end - start)));
      i = end;
    }
  }
  return targets;
}

}  // namespace mcode::agent_modules::permission
