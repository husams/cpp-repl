#include "command_line.hpp"

#include <utility>

#include "llvm/Config/llvm-config.h"
#include "llvm/Option/Arg.h"
#include "llvm/Option/ArgList.h"
#include "session_state.hpp"
#if LLVM_VERSION_MAJOR >= 22
#include "clang/Options/Options.h"
#else
#include "clang/Driver/Options.h"
#endif

namespace example {
namespace {

bool has_suffix(const std::string& text, const std::string& suffix) {
  return text.size() > suffix.size() &&
         text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// An option that takes its value as the next argument or after '='.
bool take_value(const std::vector<std::string>& args, std::size_t& index, const char* const* names,
                std::string& value, std::string& error) {
  const std::string& arg = args[index];
  for (const char* const* name = names; *name != nullptr; ++name) {
    const std::string option = *name;
    if (arg == option) {
      if (index + 1 == args.size()) {
        error = "missing value for " + option;
        return true;
      }
      value = args[++index];
      return true;
    }
    if (option.rfind("--", 0) == 0 && arg.rfind(option + "=", 0) == 0) {
      value = arg.substr(option.size() + 1);
      return true;
    }
  }
  return false;
}

}  // namespace

std::string command_line_usage() {
  return "Usage: cpp-repl [options] [script.repl] [-- compiler flags]\n"
         "\n"
         "A C++ REPL on Clang's incremental interpreter. Options that cpp-repl does\n"
         "not know are compiler flags: cpp-repl -I include -std=c++20 -DX=1.\n"
         "\n"
         "Options:\n"
         "  -h, --help            show this help and exit\n"
         "      --version         show the cpp-repl and Clang/LLVM versions and exit\n"
         "  -e, --eval INPUT      run INPUT (C++ or a %command) and exit; repeatable\n"
         "      --interactive     stay in the REPL after a script or -e inputs\n"
         "      --json            run the script, the -e inputs or stdin and print one\n"
         "                        JSON object per input (ok, stdout, stderr, ms)\n"
         "      --no-startup      skip the .cpp-repl/ startup scripts\n"
         "      --restore         replay the session that ended unexpectedly in this\n"
         "                        directory (see %restore-session)\n"
         "      --history-size N  keep N history lines (default 1000, 0 keeps none;\n"
         "                        also CPP_REPL_HISTORY_SIZE)\n"
         "  --                    the remaining arguments are compiler flags\n"
         "\n"
         "script.repl is a file of C++ and %commands, run as by %source. A script\n"
         "or -e input that fails stops the run with exit status 1.\n"
         "\n"
         "History is kept in .cpp-repl/history of the project, else in\n"
         "$XDG_STATE_HOME/cpp-repl/ (default ~/.local/state/cpp-repl/), and only\n"
         "when input is a terminal.\n";
}

CommandLine parse_command_line(const std::vector<std::string>& args) {
  CommandLine line;
  std::vector<const char*> argv;
  for (const std::string& arg : args) argv.push_back(arg.c_str());
  const llvm::opt::InputArgList list(argv.data(), argv.data() + argv.size());
#if LLVM_VERSION_MAJOR >= 22
  namespace options = clang::options;
  const auto& table = clang::getDriverOptTable();
#else
  namespace options = clang::driver::options;
  const auto& table = clang::driver::getDriverOptTable();
#endif

  static const char* const kEval[] = {"-e", "--eval", nullptr};
  static const char* const kHistory[] = {"--history-size", nullptr};
  bool compiler_only = false;
  for (std::size_t i = 0; i < args.size();) {
    const std::string& arg = args[i];
    if (compiler_only) {
      line.compiler_flags.push_back(arg);
      ++i;
      continue;
    }
    if (arg == "--") {
      compiler_only = true;
      ++i;
      continue;
    }
    if (arg == "-h" || arg == "--help" || arg == "-help") {
      line.help = true;
    } else if (arg == "--version" || arg == "-version") {
      line.version = true;
    } else if (arg == "--no-startup") {
      line.no_startup = true;
    } else if (arg == "--restore") {
      line.restore = true;
    } else if (arg == "--interactive") {
      line.interactive = true;
    } else if (arg == "--json") {
      line.json = true;
    } else {
      std::string value;
      std::string error;
      if (take_value(args, i, kEval, value, error)) {
        if (!error.empty()) {
          line.error = error;
          return line;
        }
        line.inputs.push_back(std::move(value));
      } else if (take_value(args, i, kHistory, value, error)) {
        if (!error.empty()) {
          line.error = error;
          return line;
        }
        line.history_size = parse_history_size(value);
        if (!line.history_size) {
          line.error = "--history-size expects a number, found: " + value;
          return line;
        }
      } else {
        // A compiler flag: Clang's table says how many arguments it spans.
        unsigned next = static_cast<unsigned>(i);
        const auto parsed = table.ParseOneArg(list, next, llvm::opt::Visibility(options::ClangOption));
        if (!parsed) {
          line.error = "missing value for compiler option: " + arg;
          return line;
        }
        if (parsed->getOption().matches(options::OPT_INPUT)) {
          if (!has_suffix(arg, ".repl")) {
            line.error = "unexpected argument: " + arg +
                         " (compiler flags start with '-'; a script ends in .repl)";
            return line;
          }
          if (!line.script.empty()) {
            line.error = "only one script is accepted, found: " + line.script + " and " + arg;
            return line;
          }
          line.script = arg;
        } else {
          for (std::size_t k = i; k < next && k < args.size(); ++k)
            line.compiler_flags.push_back(args[k]);
        }
        i = next > i ? next : i + 1;
        continue;
      }
    }
    ++i;
  }
  if (line.json && (line.interactive || line.restore))
    line.error = "--json cannot be combined with --interactive or --restore";
  return line;
}

}  // namespace example
