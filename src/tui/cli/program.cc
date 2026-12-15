#include "tui/cli/program.h"

#include <iostream>
#include <string>
#include <vector>

#include "tui/cli/acp_command.h"
#include "tui/cli/exec_command.h"
#include "version.h"

namespace mcode::tui {

void PrintUsage(std::ostream& out) {
  out << "Usage: minimax-code-cpp <command> [options]\n"
         "\n"
         "Commands:\n"
         "  exec [options] [prompt]  run one prompt without starting the TUI\n"
         "  acp [options]            serve the Agent Client Protocol over stdio\n"
         "\n"
         "Flags:\n"
         "  -V, --version  print the version\n"
         "  -h, --help     show this help\n";
}

int RunProgram(const std::vector<std::string>& args, std::istream& in, std::ostream& out,
               std::ostream& err) {
  if (args.empty()) {
    PrintUsage(out);
    return 2;
  }

  const std::string& command = args.front();
  if (command == "--version" || command == "-V" || command == "version") {
    out << "minimax-code-cpp " << mcode::kVersion << "\n";
    return 0;
  }
  if (command == "-h" || command == "--help" || command == "help") {
    PrintUsage(out);
    return 0;
  }
  if (command == "exec") {
    std::vector<std::string> rest(args.begin() + 1, args.end());
    return RunExecCommand(rest, in, out, err);
  }
  if (command == "acp") {
    std::vector<std::string> rest(args.begin() + 1, args.end());
    return RunAcpCommand(rest, in, out, err);
  }

  err << "error: unknown command \"" << command << "\"\n";
  PrintUsage(err);
  return 2;
}

}  // namespace mcode::tui
