#pragma once

#include <iosfwd>
#include <string>
#include <vector>

namespace mcode::tui {

// Runs `mcode exec ...`. `args` excludes the program name and "exec".
// Returns the process exit code.
int RunExecCommand(const std::vector<std::string>& args, std::istream& in, std::ostream& out,
                   std::ostream& err);

void PrintExecUsage(std::ostream& out);

}  // namespace mcode::tui
