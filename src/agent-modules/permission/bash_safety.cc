#include "agent-modules/permission/bash_safety.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <set>
#include <utility>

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

std::vector<std::string> ShellWords(const std::string& command) {
  std::vector<std::string> words;
  std::string current;
  bool in_single = false;
  bool in_double = false;
  bool escaped = false;
  bool active = false;
  for (const char c : command) {
    if (escaped) {
      current.push_back(c);
      escaped = false;
      active = true;
      continue;
    }
    if (c == '\\' && !in_single) {
      escaped = true;
      active = true;
      continue;
    }
    if (c == '\'' && !in_double) {
      in_single = !in_single;
      active = true;
      continue;
    }
    if (c == '"' && !in_single) {
      in_double = !in_double;
      active = true;
      continue;
    }
    if (IsBlank(c) && !in_single && !in_double) {
      if (active) {
        words.push_back(std::move(current));
        current.clear();
        active = false;
      }
      continue;
    }
    current.push_back(c);
    active = true;
  }
  if (escaped) current.push_back('\\');
  if (active) words.push_back(std::move(current));
  return words;
}

std::string ExecutableName(const std::string& word) {
  const std::size_t slash = word.find_last_of('/');
  return slash == std::string::npos ? word : word.substr(slash + 1);
}

bool HasWrappedFindDelete(const std::string& command, std::size_t depth);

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
    const bool doubled_separator =
        (c == '|' || c == '&') && i + 1 < command.size() && command[i + 1] == c;
    const bool redirection_ampersand =
        c == '&' && ((i > 0 && command[i - 1] == '>') ||
                     (i + 1 < command.size() && command[i + 1] == '>'));
    if (c == ';' || c == '\n' || c == '|' ||
        (c == '&' && (doubled_separator || !redirection_ampersand))) {
      parts.push_back(shared::Trim(current));
      current.clear();
      if (doubled_separator) ++i;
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

namespace {

bool IsFindDeletePart(const std::string& part, std::size_t depth) {
  if (depth > 4) return false;
  const std::vector<std::string> words = ShellWords(part);
  std::size_t i = 0;
  while (i < words.size() && words[i].find('=') != std::string::npos &&
         words[i][0] != '-' && words[i].find('/') == std::string::npos) {
    ++i;
  }

  for (std::size_t wrappers = 0; wrappers < 8 && i < words.size(); ++wrappers) {
    const std::string executable = ExecutableName(words[i]);
    if (executable == "env") {
      ++i;
      while (i < words.size()) {
        const std::string& option = words[i];
        if (option == "--") {
          ++i;
          break;
        }
        if (option == "-i" || option == "--ignore-environment" ||
            option == "-0" || option == "--null" || option == "-v" ||
            option == "--debug") {
          ++i;
          continue;
        }
        if (option == "-u" || option == "--unset" || option == "-C" ||
            option == "--chdir" || option == "-P" || option == "--path" ||
            option == "--argv0") {
          i = std::min(i + 2, words.size());
          continue;
        }
        if (option.rfind("--unset=", 0) == 0 || option.rfind("--chdir=", 0) == 0 ||
            option.rfind("--path=", 0) == 0 || option.rfind("--argv0=", 0) == 0) {
          ++i;
          continue;
        }
        if (option == "-S" || option == "--split-string") {
          if (i + 1 >= words.size()) return false;
          std::string split_command = words[i + 1];
          for (std::size_t arg = i + 2; arg < words.size(); ++arg) {
            split_command += " " + words[arg];
          }
          return HasWrappedFindDelete(split_command, depth + 1);
        }
        if (!option.empty() && option[0] == '-') break;
        if (option.find('=') != std::string::npos) {
          ++i;
          continue;
        }
        break;
      }
      continue;
    }
    if (executable == "command") {
      ++i;
      if (i < words.size() && words[i] == "-p") ++i;
      if (i < words.size() && words[i] == "--") ++i;
      if (i < words.size() && (words[i] == "-v" || words[i] == "-V")) return false;
      continue;
    }
    if (executable == "exec") {
      ++i;
      while (i < words.size() && words[i].size() > 1 && words[i][0] == '-') {
        if (words[i] == "-a") i = std::min(i + 2, words.size());
        else ++i;
      }
      continue;
    }
    if (executable == "nohup" || executable == "setsid") {
      ++i;
      if (executable == "setsid") {
        while (i < words.size() && !words[i].empty() && words[i][0] == '-') ++i;
      }
      continue;
    }
    if (executable == "timeout") {
      ++i;
      while (i < words.size() && !words[i].empty() && words[i][0] == '-') {
        const std::string option = words[i++];
        if ((option == "-k" || option == "--kill-after" || option == "-s" ||
             option == "--signal") && i < words.size()) {
          ++i;
        }
      }
      if (i < words.size()) ++i;  // duration
      continue;
    }
    if (executable == "nice") {
      ++i;
      if (i < words.size() && (words[i] == "-n" || words[i] == "--adjustment")) {
        i = std::min(i + 2, words.size());
      } else if (i < words.size() && words[i].rfind("--adjustment=", 0) == 0) {
        ++i;
      } else if (i < words.size() && words[i] == "--") {
        ++i;
      } else if (i < words.size() && words[i].size() > 1 && words[i][0] == '-') {
        ++i;
      }
      continue;
    }
    if (executable == "busybox") {
      ++i;
      continue;
    }
    if (executable == "bash" || executable == "sh" || executable == "zsh" ||
        executable == "dash" || executable == "ksh" || executable == "fish") {
      for (std::size_t flag = i + 1; flag < words.size(); ++flag) {
        if (words[flag].size() > 1 && words[flag][0] == '-' &&
            words[flag].find('c') != std::string::npos) {
          return flag + 1 < words.size() &&
                 HasWrappedFindDelete(words[flag + 1], depth + 1);
        }
      }
      return false;
    }
    if (executable != "find") return false;
    return std::find(words.begin() + static_cast<std::ptrdiff_t>(i + 1), words.end(),
                     "-delete") != words.end();
  }
  return false;
}

bool HasWrappedFindDelete(const std::string& command, std::size_t depth) {
  if (depth > 4) return false;
  for (const std::string& part : SplitShellCommands(command)) {
    if (IsFindDeletePart(part, depth)) return true;
  }
  return false;
}

}  // namespace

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
  if (HasWrappedFindDelete(command, 0)) return true;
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
