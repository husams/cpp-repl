#include "session_control.hpp"

#include <stdlib.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <system_error>

#include "commands.hpp"
#include "cpp_interpreter.hpp"
#include "library_manager.hpp"
#include "pager.hpp"
#include "session_commands.hpp"
#include "session_journal.hpp"

namespace example {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kDefaultHistoryLines = 20;

// The interpreter's input count right after the last recorded input. %undo
// only trusts the session when nothing has added an input since.
const void*& last_input_mark() {
  static const void* mark = nullptr;
  return mark;
}

std::string first_line(const std::string& text) {
  const std::size_t newline = text.find('\n');
  return newline == std::string::npos ? text : text.substr(0, newline) + " ...";
}

// Commands that change what the session contains. Queries, %help, the session
// commands themselves and commands that did nothing are not recorded.
bool recordable(const ParsedCommand& cmd) {
  switch (cmd.kind) {
    case CommandKind::Lib:
    case CommandKind::Add:
      return !cmd.paths.empty();
    case CommandKind::AddPath:
    case CommandKind::Source:
    case CommandKind::Reload:
    case CommandKind::AddCompileOpt:
    case CommandKind::SetCompileOpts:
    case CommandKind::UseCompileOpts:
    case CommandKind::Set:
    case CommandKind::DefineVariable:
    case CommandKind::PrepareDefines:
    case CommandKind::CommitDefines:
    case CommandKind::CancelDefines:
    case CommandKind::Mock:
    case CommandKind::Pre:
    case CommandKind::Post:
    case CommandKind::Restore:
    case CommandKind::Shell:
    case CommandKind::Time:
      return true;
    default:
      return false;
  }
}

std::vector<FileStamp> stamps_for(const ParsedCommand& cmd) {
  std::vector<FileStamp> stamps;
  if (cmd.kind == CommandKind::Add || cmd.kind == CommandKind::Source ||
      cmd.kind == CommandKind::Reload || cmd.kind == CommandKind::Lib) {
    for (const Operand& path : cmd.paths) stamps.push_back(stamp_file(path.value));
  }
  return stamps;
}

// True when a line of the input starts with '#': an #include or #define stays
// in effect after its declarations are gone.
bool has_directive(const std::string& text) {
  std::istringstream lines(text);
  std::string line;
  while (std::getline(lines, line)) {
    const std::size_t first = line.find_first_not_of(" \t");
    if (first != std::string::npos && line[first] == '#') return true;
  }
  return false;
}

std::string format_duration(std::chrono::nanoseconds elapsed) {
  std::ostringstream text;
  text << std::fixed;
  const double microseconds = static_cast<double>(elapsed.count()) / 1e3;
  if (microseconds < 1000.0)
    text << std::setprecision(0) << microseconds << " us";
  else if (microseconds < 1e6)
    text << std::setprecision(2) << microseconds / 1e3 << " ms";
  else
    text << std::setprecision(3) << microseconds / 1e6 << " s";
  return text.str();
}

// Runs C++ and prints how long it took, compilation included.
CommandResult run_timed(CppInterpreter& cpp, const std::string& code, std::ostream& out) {
  if (is_command_line(code)) {
    out << "error: %time takes C++ input, not a command\n";
    return {true, false};
  }
  const auto start = std::chrono::steady_clock::now();
  const bool ok = cpp.execute(code);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  out << "time: " << format_duration(elapsed) << (ok ? "" : " (the input failed)") << '\n';
  return {true, ok};
}

// Runs a command, writing to stdout. At the prompt, a listing's output is held
// back and shown through the pager when it does not fit the screen; a command
// that failed prints what it printed, as an error must not be paged away.
CommandResult run_command(LibraryManager& libs, CppInterpreter& cpp, const ParsedCommand& cmd) {
  if (!session_context().paging || !cpp.options().pager || !cmd.error.empty() ||
      !is_pageable(cmd.kind))
    return execute_command(libs, cpp, cmd, std::cout);
  std::ostringstream held;
  const CommandResult result = execute_command(libs, cpp, cmd, held);
  const std::string text = held.str();
  if (!result.ok || !page_if_long(text)) std::cout << text;
  return result;
}

}  // namespace

bool run_cpp_input(CppInterpreter& cpp, const std::string& code) {
  SessionJournal* journal = session_context().journal;
  if (journal == nullptr) return cpp.execute(code);
  JournalInput input;
  input.text = code;
  input.kind = InputKind::Cpp;
  journal->begin(std::move(input));
  const std::size_t before = cpp.input_count();
  const bool ok = cpp.execute(code);
  const std::size_t after = cpp.input_count();
  journal->end(ok, ok && after >= before ? static_cast<unsigned>(after - before) : 0,
               cpp.latest_input());
  last_input_mark() = cpp.latest_input();
  return ok;
}

CommandResult run_input(LibraryManager& libs, CppInterpreter& cpp, const std::string& line) {
  SessionJournal* journal = session_context().journal;
  ParsedCommand cmd = parse_command(line);
  if (cmd.kind == CommandKind::Cpp) return {true, run_cpp_input(cpp, line)};
  // Expand shell substitutions once, here, so the journal holds the text that
  // ran and a replay never repeats the shell commands.
  if (!cmd.shell_commands.empty() && cmd.error.empty()) cmd = expand_shell_substitutions(cmd);
  if (journal == nullptr || !cmd.error.empty() || !recordable(cmd))
    return run_command(libs, cpp, cmd);

  JournalInput input;
  if (cmd.kind == CommandKind::Time) {
    input.text = cmd.code->value;  // replays as the plain input, without the timing
    input.kind = InputKind::Cpp;
  } else {
    input.text = cmd.original_text.empty() ? line : cmd.original_text;
    input.kind = cmd.kind == CommandKind::Shell ? InputKind::Shell : InputKind::Command;
    input.files = stamps_for(cmd);
  }
  const bool cpp_input = input.kind == InputKind::Cpp;
  journal->begin(std::move(input));
  const std::size_t before = cpp.input_count();
  const CommandResult result = run_command(libs, cpp, cmd);
  const std::size_t after = cpp.input_count();
  journal->end(result.ok,
               cpp_input && result.ok && after >= before ? static_cast<unsigned>(after - before) : 0,
               cpp_input ? cpp.latest_input() : nullptr);
  last_input_mark() = cpp.latest_input();
  return result;
}

namespace {

void list_history(const SessionJournal& journal, const ParsedCommand& cmd, std::ostream& out) {
  const auto& inputs = journal.accepted();
  if (inputs.empty()) {
    out << "no accepted inputs\n";
    return;
  }
  std::size_t shown = kDefaultHistoryLines;
  if (cmd.symbol) shown = cmd.symbol->value == "all" ? inputs.size() : std::stoul(cmd.symbol->value);
  if (shown > inputs.size()) shown = inputs.size();
  const std::size_t first = inputs.size() - shown;
  if (first > 0)
    out << "(" << first << " earlier inputs not shown; %history all lists every input)\n";
  for (std::size_t i = first; i < inputs.size(); ++i) {
    std::istringstream lines(inputs[i].text);
    std::string text;
    bool head = true;
    out << std::setw(4) << i + 1 << "  ";
    while (std::getline(lines, text)) {
      out << (head ? "" : "      ") << text << '\n';
      head = false;
    }
  }
}

CommandResult save_session(const SessionJournal& journal, const ParsedCommand& cmd, std::ostream& out) {
  const std::string name = cmd.paths.front().value;
  const bool force = cmd.paths.size() == 2;
  const fs::path path = expand_home(name);
  std::error_code ec;
  if (fs::exists(path, ec) && !force) {
    out << "error: " << name << " exists; use %save " << name << " --force to overwrite it\n";
    return {true, false};
  }
  std::size_t omitted = 0;
  const std::string script = session_script(journal.accepted(), &omitted);
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  file << script;
  file.close();
  if (!file) {
    out << "error: cannot write " << name << '\n';
    return {true, false};
  }
  out << "saved " << journal.accepted().size() - omitted << " inputs to " << name;
  if (omitted != 0) out << " (" << omitted << " shell lines omitted)";
  out << '\n';
  return {true, true};
}

}  // namespace

SessionContext& session_context() {
  static SessionContext context;
  return context;
}

bool restore_interrupted_session(LibraryManager& libs, CppInterpreter& cpp, std::ostream& out) {
  SessionJournal* journal = session_context().journal;
  if (journal == nullptr || !journal->interrupted()) {
    out << "no interrupted session to restore in this directory\n";
    return false;
  }
  // Copy: replaying journals each input again and the file is removed after.
  const InterruptedSession previous = *journal->interrupted();
  std::size_t shell_lines = 0;
  std::size_t changed = 0;
  std::size_t position = 0;
  out << "restoring " << previous.inputs.size() << " inputs\n";
  // Values of replayed expressions are not shown again; a replayed
  // %set print_values keeps whatever it set.
  const bool printed = cpp.options().print_values;
  cpp.options().print_values = false;
  bool set_by_replay = false;
  const auto finish = [&] {
    if (!set_by_replay) cpp.options().print_values = printed;
  };
  for (const JournalInput& input : previous.inputs) {
    ++position;
    if (input.kind == InputKind::Shell) {
      ++shell_lines;
      continue;
    }
    for (const FileStamp& stamp : input.files) {
      if (same_file_state(stamp, stamp_file(stamp.path))) continue;
      ++changed;
      out << "warning: " << stamp.path << " has changed since it was recorded\n";
    }
    if (input.kind == InputKind::Command)
      out << "[" << position << "/" << previous.inputs.size() << "] " << first_line(input.text) << '\n';
    if (input.kind == InputKind::Command && input.text.rfind("%set", 0) == 0 &&
        input.text.find("print_values") != std::string::npos)
      set_by_replay = true;
    const CommandResult result = run_input(libs, cpp, input.text);
    if (!result.ok) {
      finish();
      out << "error: restore stopped at input " << position << " ("
          << first_line(input.text) << "); " << previous.inputs.size() - position
          << " later inputs were not replayed. The interrupted session is kept; "
             "%restore-session starts it over.\n";
      return false;
    }
    if (!result.keep_running) break;
  }
  finish();
  out << "restored " << previous.inputs.size() - shell_lines << " inputs";
  if (shell_lines != 0) out << "; " << shell_lines << " shell lines skipped";
  if (previous.failed != 0) out << "; " << previous.failed << " inputs that had failed were not replayed";
  if (changed != 0) out << "; " << changed << " files differ from the recorded session";
  out << '\n';
  if (previous.running)
    out << "skipped the input that was running when the session ended: "
        << first_line(previous.running->text) << '\n';
  journal->discard_interrupted();
  return true;
}

CommandResult execute_session_command(LibraryManager& libs, CppInterpreter& cpp,
                                      const ParsedCommand& cmd, std::ostream& out, bool& handled) {
  handled = true;
  SessionJournal* journal = session_context().journal;
  switch (cmd.kind) {
    case CommandKind::Time:
      return run_timed(cpp, cmd.code->value, out);
    case CommandKind::Vars: {
      const auto variables = cpp.variable_list();
      if (variables.empty()) out << "no variables defined\n";
      for (const auto& variable : variables) out << variable.first << ' ' << variable.second << '\n';
      return {true, true};
    }
    case CommandKind::History:
      if (journal == nullptr) break;
      list_history(*journal, cmd, out);
      return {true, true};
    case CommandKind::Save:
      if (journal == nullptr) break;
      return save_session(*journal, cmd, out);
    case CommandKind::RestoreSession: {
      const bool ok = restore_interrupted_session(libs, cpp, out);
      return {true, ok};
    }
    case CommandKind::Reset: {
      const auto& reset = session_context().reset;
      if (!reset) {
        out << "error: %reset needs a terminal; start cpp-repl again instead\n";
        return {true, false};
      }
      // reset() restarts the process and returns only when it failed; call it
      // before printing, or the prefix appears in front of the restarted session.
      const auto failure = reset();
      out << "error: " << failure << '\n';
      return {true, false};
    }
    case CommandKind::Undo: {
      if (journal == nullptr) break;
      const std::size_t count = cmd.symbol ? std::stoul(cmd.symbol->value) : 1;
      const auto& inputs = journal->accepted();
      if (count == 0) return {true, true};
      if (count > inputs.size()) {
        out << "error: only " << inputs.size() << " accepted inputs to undo\n";
        return {true, false};
      }
      if (cpp.latest_input() != last_input_mark()) {
        out << "error: the session changed since the last input; %undo cannot tell what to remove\n";
        return {true, false};
      }
      for (std::size_t i = inputs.size() - count; i < inputs.size(); ++i) {
        const JournalInput& input = inputs[i];
        const char* reason = nullptr;
        if (input.kind != InputKind::Cpp)
          reason = "commands cannot be undone";
        else if (input.units != 1)
          reason = "it ran statements or an expression, or reloaded sources, and their effects "
                   "cannot be taken back";
        else if (has_directive(input.text))
          reason = "preprocessor directives stay in effect";
        if (reason != nullptr) {
          out << "error: cannot undo '" << first_line(input.text) << "': " << reason << '\n';
          return {true, false};
        }
      }
      std::vector<const void*> units;
      for (std::size_t i = inputs.size() - count; i < inputs.size(); ++i) units.push_back(inputs[i].unit);
      std::string error;
      if (!cpp.undo_inputs(units, error)) {
        out << "error: " << error << '\n';
        return {true, false};
      }
      std::vector<std::string> removed;
      for (std::size_t i = inputs.size() - count; i < inputs.size(); ++i)
        removed.push_back(first_line(inputs[i].text));
      journal->undo(count);
      for (const std::string& text : removed) out << "undone: " << text << '\n';
      return {true, true};
    }
    default:
      handled = false;
      return {};
  }
  out << "error: " << cmd.name << " is not available here\n";
  return {true, false};
}

}  // namespace example
