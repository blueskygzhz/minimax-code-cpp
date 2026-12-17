#pragma once

// `mcode acp`: serve the Agent Client Protocol over stdio. Mirrors the launcher
// contract of packages/code-acp (argv `acp [--profile <name>] [--config <path>]`)
// with the server side that lives in packages/tui/src/acp.

#include <atomic>
#include <istream>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

namespace mcode::tui {

void PrintAcpUsage(std::ostream& out);

int RunAcpCommand(const std::vector<std::string>& args, std::istream& in, std::ostream& out,
                  std::ostream& err);

// Shared by the CLI; exposed for tests.
int ServeAcp(const std::string& profile, const std::string& config_path, std::istream& in,
             std::ostream& out, std::ostream& err, const std::atomic<bool>* cancel);

int ServeAcpWithPrompts(const std::string& profile, const std::string& config_path,
                        const std::string& system_prompt, const std::string& append_system_prompt,
                        std::istream& in, std::ostream& out, std::ostream& err,
                        const std::atomic<bool>* cancel,
                        std::optional<bool> ptc_enabled = std::nullopt);

}  // namespace mcode::tui
