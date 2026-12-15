#pragma once

#include <iosfwd>
#include <string>
#include <vector>

namespace mcode::tui {

// Entry point of the CLI: dispatches `exec` and the top-level flags.
int RunProgram(const std::vector<std::string>& args, std::istream& in, std::ostream& out,
               std::ostream& err);

void PrintUsage(std::ostream& out);

}  // namespace mcode::tui
