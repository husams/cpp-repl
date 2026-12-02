#include <sys/stat.h>
#include <unistd.h>

#include <csignal>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "command_line.hpp"
#include "commands.hpp"
#include "cpp_interpreter.hpp"
#include "editor_theme.hpp"
#include "json_batch.hpp"
#include "library_manager.hpp"
#include "process_shutdown.hpp"
#include "repl.hpp"
#include "replxx.hxx"
#include "session_control.hpp"
#include "session_journal.hpp"
#include "session_state.hpp"
#include "startup_files.hpp"
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#ifndef CPP_REPL_VERSION
#define CPP_REPL_VERSION "0.1.0"
#endif

namespace {

// A closed output pipe (`cpp-repl | head`) must end the session normally so the
// history is saved, not kill the process. A handler rather than SIG_IGN, because
// children started by %-commands inherit an ignored signal.
volatile std::sig_atomic_t output_closed = 0;
void on_output_closed(int) { output_closed = 1; }
namespace fs = std::filesystem;

// Consecutive unexpected exceptions after which the session ends cleanly.
constexpr int kMaxInternalErrors = 5;

// An unexpected exception from cpp-repl's own code (std::bad_alloc, for
// example) is reported and the loop continues; it must not end the process
// with the history unsaved. Returns false when `step` threw.
template <typename Step>
bool survive(const char* activity, Step&& step) {
  try {
    step();
    return true;
  } catch (const std::exception& failure) {
    std::cerr << "error: internal error while " << activity << ": " << failure.what() << '\n';
  } catch (...) {
    std::cerr << "error: internal error while " << activity << '\n';
  }
  return false;
}

// Ends the process the way every path of main does: the exit hook (history,
// journal) runs, then the session's objects are destroyed under the guard.
[[noreturn]] void finish(std::unique_ptr<example::CppInterpreter>& cpp, int status) {
  example::shutdown_process([&] { cpp.reset(); }, status);
}

// The path of the running executable, for %reset to start itself again.
std::string self_executable(const char* argv0) {
#ifdef __APPLE__
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::string path(size, '\0');
  if (_NSGetExecutablePath(path.data(), &size) == 0) return std::string(path.c_str());
#else
  std::error_code ec;
  const fs::path link = fs::read_symlink("/proc/self/exe", ec);
  if (!ec) return link.string();
#endif
  return argv0;
}

// Runs the script and the -e inputs, then returns the exit status.
int run_batch(example::LibraryManager& libs, example::CppInterpreter& cpp,
              const example::CommandLine& line) {
  if (!line.script.empty()) {
    const example::CommandResult result =
        example::source_repl_file(libs, cpp, std::cout, line.script, 0);
    if (!result.ok) return EXIT_FAILURE;
    if (!result.keep_running) return EXIT_SUCCESS;
  }
  for (const std::string& input : line.inputs) {
    if (example::wants_more_input(input)) {
      std::cerr << "cpp-repl: incomplete input for -e: " << input << '\n';
      return EXIT_FAILURE;
    }
    const example::CommandResult result = example::run_input(libs, cpp, input);
    if (!result.ok) return EXIT_FAILURE;
    if (!result.keep_running) break;
  }
  return EXIT_SUCCESS;
}

}  // namespace

int main(int argc, char** argv) {
  const std::vector<std::string> arguments(argv + 1, argv + argc);
  const example::CommandLine line = example::parse_command_line(arguments);
  if (!line.error.empty()) {
    std::cerr << "cpp-repl: " << line.error << "\nTry 'cpp-repl --help'.\n";
    return 2;
  }
  if (line.help) {
    std::cout << example::command_line_usage();
    return EXIT_SUCCESS;
  }
  if (line.version) {
    std::cout << "cpp-repl " << CPP_REPL_VERSION << " (built on Clang/"
              << example::CppInterpreter::version() << ")\n";
    return EXIT_SUCCESS;
  }

  example::apply_initial_theme();
  std::string error;
  std::unique_ptr<example::CppInterpreter> cpp =
      example::CppInterpreter::create(line.compiler_flags, error);
  if (!cpp) {
    std::cerr << "cpp-repl: cannot create the interpreter: " << error << '\n';
    return EXIT_FAILURE;
  }

  example::LibraryManager libs;
  libs.set_load_hook([&cpp](const std::string& path) { return cpp->load_library(path); });

  const bool terminal = isatty(STDIN_FILENO) != 0;
  // The session record is always kept in memory for %history, %save and %undo;
  // it is backed by a file only for a terminal session or --restore.
  example::SessionJournal journal;
  example::session_context().journal = &journal;
  std::error_code cwd_error;
  const fs::path start_directory = fs::current_path(cwd_error);
  const example::HistoryConfig history = example::history_config(start_directory, line.history_size);
  cpp->options().history_size = history.limit;  // $history_size; %set changes it from here
  // Runs once on every way out that goes through shutdown_process(), including
  // exit() called by the user's code: the history is saved and the journal is
  // closed, so a deliberate end is not mistaken for an interrupted session.
  std::function<void()> save_history_now;
  example::set_exit_hook([&] {
    if (save_history_now) save_history_now();
    journal.close();
  });
  const auto attach_journal = [&] {
    const auto attached = journal.attach(example::journal_directory(start_directory));
    if (!attached.warning.empty()) std::cerr << "cpp-repl: " << attached.warning << '\n';
  };

  if (line.json) {
    example::session_context().external_editor = false;  // stdout carries the JSON lines
    std::vector<std::string> inputs;
    bool incomplete = false;
    if (!line.script.empty()) {
      std::ifstream script(line.script);
      if (!script) {
        std::cerr << "cpp-repl: cannot read script file: " << line.script << '\n';
        finish(cpp, EXIT_FAILURE);
      }
      inputs = example::split_inputs(script, incomplete);
    } else if (line.inputs.empty()) {
      inputs = example::split_inputs(std::cin, incomplete);
    }
    if (!line.inputs.empty()) incomplete = false;
    for (const std::string& input : line.inputs) inputs.push_back(input);
    finish(cpp, example::run_json_batch(libs, *cpp, inputs, incomplete, !line.no_startup,
                                        STDOUT_FILENO));
  }

  if (line.batch()) {
    if (!line.no_startup && example::load_startup_directories(libs, *cpp, std::cout).quit)
      finish(cpp, EXIT_SUCCESS);
    if (line.restore) {
      attach_journal();
      if (!example::restore_interrupted_session(libs, *cpp, std::cout)) finish(cpp, EXIT_FAILURE);
    }
    finish(cpp, run_batch(libs, *cpp, line));
  }
  struct sigaction closed {};
  closed.sa_handler = on_output_closed;
  sigemptyset(&closed.sa_mask);
  sigaction(SIGPIPE, &closed, nullptr);

  replxx::Replxx rx;
  example::configure(rx, *cpp);
  // Piped runs neither read nor write the history: it records what a person typed.
  const bool keep_history = terminal && !history.file.empty() && history.limit > 0;
  const auto save_history = [&] {
    // `%set history_size = 0` keeps none: the file is left as it is.
    if (!keep_history || cpp->options().history_size == 0) return;
    std::string directory_error;
    if (!example::create_private_directory(history.file.parent_path(), directory_error)) {
      std::cerr << "cpp-repl: history not saved: " << directory_error << '\n';
      return;
    }
    rx.history_save(history.file.string());
    ::chmod(history.file.c_str(), 0600);
  };
  save_history_now = save_history;
  if (keep_history) {
    rx.set_max_history_size(static_cast<int>(history.limit));
    // The old default location is read until the first save creates the new file.
    std::error_code exists_error;
    if (fs::exists(history.file, exists_error))
      rx.history_load(history.file.string());
    else if (fs::exists(history.legacy, exists_error))
      rx.history_load(history.legacy.string());
  }

  if (terminal) {
    example::session_context().reset = [&]() -> std::string {
      const std::string executable = self_executable(argv[0]);
      if (::access(executable.c_str(), X_OK) != 0)
        return "cannot restart: " + executable + ": " + std::strerror(errno);
      std::vector<std::string> restart{executable};
      for (const std::string& argument : arguments)
        if (argument != "--restore") restart.push_back(argument);
      std::vector<char*> restart_argv;
      for (std::string& argument : restart) restart_argv.push_back(argument.data());
      restart_argv.push_back(nullptr);
      save_history();
      journal.close();  // a deliberate restart is not an interrupted session
      std::error_code ec;
      fs::current_path(start_directory, ec);
      ::execv(executable.c_str(), restart_argv.data());
      const std::string failure = std::strerror(errno);
      attach_journal();
      return "cannot restart: " + failure;
    };
  }

  std::cout << "cpp-repl (" << example::CppInterpreter::version()
            << "). Type %help for commands.\n";
  if (!cpp->compilation_database_path().empty()) {
    std::cout << "Compile options: " << cpp->compilation_database_path() << '\n';
  }
  if (!line.no_startup && example::load_startup_directories(libs, *cpp, std::cout).quit)
    finish(cpp, EXIT_SUCCESS);
  if (terminal) cpp->prepare_editor();
  if (terminal || line.restore) {
    attach_journal();
    if (journal.interrupted() && !line.restore) {
      std::cout << "The previous session in this directory ended unexpectedly ("
                << journal.interrupted()->inputs.size()
                << " inputs recorded). Type %restore-session to replay it.\n";
    }
  }
  if (line.restore) example::restore_interrupted_session(libs, *cpp, std::cout);
  if (!line.script.empty() || !line.inputs.empty()) {
    if (run_batch(libs, *cpp, line) != EXIT_SUCCESS) std::cout << "(--interactive: continuing)\n";
  }

  // Only what is typed at the prompt is paged; the -e inputs and scripts above
  // ran without it.
  example::session_context().paging = terminal;
  example::session_context().set_history_size = [&rx](std::size_t size) {
    // replxx cannot run with a history limit of 0: nothing is kept instead.
    if (size == 0) rx.history_clear();
    else rx.set_max_history_size(static_cast<int>(size));
  };

  std::string pending;
  unsigned physical_lines = 0;  // lines read in a piped run
  unsigned pending_line = 0;    // where `pending` began
  int internal_errors = 0;

  // One pass of the input loop; sets `stop` when the session should end.
  const auto iteration = [&](bool& stop) {
    errno = 0;
    // The editor's analysis worker reads the session while the line is edited.
    // The scope ends background editing on every way out, exceptions included.
    const char* raw = nullptr;
    {
      struct EditingScope {
        example::CppInterpreter& session;
        explicit EditingScope(example::CppInterpreter& target) : session(target) {
          session.begin_background_editing();
        }
        ~EditingScope() { session.end_background_editing(); }
      } editing(*cpp);
      raw = rx.input(example::prompt_text());
    }

    if (raw == nullptr) {
      if (errno == EAGAIN) {
        // Ctrl+C: drop the current line and keep going.
        return;
      }
      // Ctrl+D on an empty line, or end of piped input.
      if (!pending.empty()) {
        // Only C++ can be unfinished here, and an unclosed `(` of a macro call
        // would hang the preprocessor, so it is not run.
        if (example::is_command_line(pending))
          example::execute(libs, *cpp, pending);
        else {
          // The input may have swallowed many lines: say where it began.
          std::string first = pending.substr(0, pending.find('\n'));
          if (first.size() > 60) {
            // Do not cut a UTF-8 sequence in half.
            std::size_t cut = 60;
            while (cut > 0 && (static_cast<unsigned char>(first[cut]) & 0xC0) == 0x80) --cut;
            first.resize(cut);
          }
          std::cerr << "error: incomplete C++ input starting at line " << pending_line << ": "
                    << first << "; input was not run\n";
        }
      }
      std::cout << '\n';
      stop = true;
      return;
    }

    ++physical_lines;
    std::string input(raw);
    // replxx reads pipes one physical line at a time. Accumulate open command
    // blocks and incomplete C++ there too, using the same delimiter rules as
    // interactive Enter and as %source scripts.
    if (!pending.empty()) input = pending + '\n' + input;
    if (!terminal && example::wants_more_input(input)) {
      if (pending.empty()) pending_line = physical_lines;
      pending = std::move(input);
      return;
    }
    pending.clear();
    if (input.find_first_not_of(" \t") == std::string::npos) return;

    if (cpp->options().history_size > 0) rx.history_add(input);
    if (!example::execute(libs, *cpp, input)) stop = true;
    if (output_closed) stop = true;
  };

  for (bool stop = false; !stop;) {
    if (survive("handling input", [&] { iteration(stop); })) {
      internal_errors = 0;
    } else {
      // The input that threw never reached journal->end().
      if (journal.running()) journal.end(false);
      if (++internal_errors >= kMaxInternalErrors) break;
    }
  }
  if (internal_errors >= kMaxInternalErrors) {
    std::cerr << "error: too many consecutive internal errors; ending the session\n";
  }

  finish(cpp, EXIT_SUCCESS);
}
