#include <iostream>
#include <string>
#include <vector>

#include "tui/cli/program.h"

int main(int argc, char** argv) {
  std::vector<std::string> args(argv + 1, argv + argc);
  std::ios::sync_with_stdio(false);
  return mcode::tui::RunProgram(args, std::cin, std::cout, std::cerr);
}
