#pragma once

#include <cstddef>
#include <functional>
#include <iosfwd>
#include <string>

#include "session_commands.hpp"

namespace example {

class CppInterpreter;
class LibraryManager;
class SessionJournal;
struct ParsedCommand;

// Process-wide session services, set up by main(). A REPL has one session, one
// terminal and one interpreter, so these are plain state rather than
// parameters of every command.
struct SessionContext {
  SessionJournal* journal = nullptr;  // accepted inputs; null: none are recorded
  // %reset: restarts the process; returns an error message when it cannot, and
  // otherwise does not return. Empty: %reset is not available.
  std::function<std::string()> reset;
  // True while an input typed at the prompt runs. Only then may a listing
  // command's output go through the pager; -e, scripts, --json and piped runs
  // never set it.
  bool paging = false;
  // False: %edit is refused (--json takes the terminal's place for an editor).
  bool external_editor = true;
  // Applies `%set history_size` to the line editor's history. Empty: no editor.
  std::function<void(std::size_t)> set_history_size;
};
SessionContext& session_context();

// Runs one input submitted at the prompt, recording it in the session journal
// first (as "running") and then how it ended. C++ and the %commands that
// change the session are recorded; queries and the session commands
// themselves are not. `ok` is false when the input failed; `keep_running` is
// false when the REPL should exit.
CommandResult run_input(LibraryManager& libs, CppInterpreter& cpp, const std::string& line);

// Runs `code` as one C++ input and records it like one typed at the prompt
// (the %edit command uses it). Returns whether it ran without error.
bool run_cpp_input(CppInterpreter& cpp, const std::string& code);

// %history, %save, %undo, %restore-session, %reset, %vars and %time. Sets
// `handled` to false for any other command.
CommandResult execute_session_command(LibraryManager& libs, CppInterpreter& cpp,
                                      const ParsedCommand& cmd, std::ostream& out, bool& handled);

// Replays the interrupted session of this directory, if any. Returns false
// when it stopped at an input that failed.
bool restore_interrupted_session(LibraryManager& libs, CppInterpreter& cpp, std::ostream& out);

}  // namespace example
