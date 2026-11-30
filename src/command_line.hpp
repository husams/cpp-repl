#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace example {

// cpp-repl [options] [script.repl] [-- compiler flags]
//
// Options of cpp-repl are listed in command_line_usage(). Everything else that
// starts with '-' is a compiler flag, as it always was, so `cpp-repl -I include
// -std=c++20 -DX=1` keeps working without a separator. Clang's own option table
// decides how many arguments a compiler flag takes, so the value of `-I dir`,
// `-isystem dir`, `-include file`, `-x c++` or `-Xclang arg` is never taken for
// a script. The one word that is not a flag and ends in ".repl" is the script.
struct CommandLine {
  bool help = false;
  bool version = false;
  bool no_startup = false;
  bool restore = false;
  bool interactive = false;
  bool json = false;
  std::vector<std::string> inputs;  // -e, in order
  std::string script;
  std::vector<std::string> compiler_flags;
  std::optional<std::size_t> history_size;
  std::string error;  // a usage error; the other fields are then incomplete

  // True when the REPL should run the script and the -e inputs and then exit.
  bool batch() const { return json || ((!script.empty() || !inputs.empty()) && !interactive); }
};

// `args` excludes argv[0].
CommandLine parse_command_line(const std::vector<std::string>& args);

std::string command_line_usage();

}  // namespace example
