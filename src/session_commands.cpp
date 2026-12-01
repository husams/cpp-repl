#include "session_commands.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <ostream>
#include <string>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include "commands.hpp"
#include "cpp_interpreter.hpp"
#include "cpp_lexer.hpp"
#include "definition_generation.hpp"
#include "editor_options.hpp"
#include "execution_guard.hpp"
#include "help.hpp"
#include "inspection_output.hpp"
#include "isolated_run.hpp"
#include "runtime_inspection.hpp"
#include "session_control.hpp"
#include "startup_files.hpp"

namespace example {
namespace {

// %edit [file]: edits C++ input with $EDITOR, then runs it in the session.
// Without a file the text lives in a temporary file that is deleted afterwards;
// a named file is created or edited in place and kept. Run outside replxx's
// input loop so terminal editors inherit cooked input.
bool edit_source(CppInterpreter& cpp, const ParsedCommand& cmd, std::ostream& out) {
  if (!session_context().external_editor) {
    out << "error: %edit is not available with --json\n";
    return false;
  }
  const char* editor = std::getenv("EDITOR");
  if (!editor || std::string(editor).find_first_not_of(" \t\r\n") == std::string::npos) {
    out << "error: EDITOR is not set; set it to an editor command (for example, vi or code --wait)\n";
    return false;
  }
  const bool named = !cmd.paths.empty();
  const char* const what = named ? "file" : "editor temporary file";
  std::error_code ec;
  std::string path;
  if (named) {
    path = expand_home(cmd.paths.front().value);
    if (std::filesystem::is_directory(path, ec)) {
      out << "error: '" << path << "' is a directory\n";
      return false;
    }
  } else {
    const char* tmp = std::getenv("TMP");
    const auto directory = tmp && *tmp ? std::filesystem::path(tmp)
                                       : std::filesystem::temp_directory_path(ec);
    if (ec) {
      out << "error: cannot find temporary directory: " << ec.message() << '\n';
      return false;
    }
    path = (directory / "cpp-repl-edit-XXXXXX.cpp").string();
    const int fd = mkstemps(path.data(), 4);
    if (fd == -1) {
      out << "error: cannot create editor temporary file: " << std::strerror(errno) << '\n';
      return false;
    }
    close(fd);
  }
  // Only the temporary file is removed; a named file is the user's to keep.
  struct Cleanup {
    const std::string& path;
    std::ostream& out;
    bool enabled;
    ~Cleanup() {
      if (!enabled) return;
      std::error_code error;
      std::filesystem::remove(path, error);
      if (error) out << "error: cannot remove editor temporary file '" << path
                     << "': " << error.message() << '\n';
    }
  } cleanup{path, out, !named};

  // EDITOR is a shell command (and can contain flags). Quote only the path;
  // "./" keeps a name that starts with '-' from being read as an editor option.
  const std::string argument = named && path.front() == '-' ? "./" + path : path;
  std::string quoted = "'";
  for (char c : argument) quoted += c == '\'' ? "'\\''" : std::string(1, c);
  quoted += '\'';
  out.flush();
  const int status = std::system((std::string(editor) + " " + quoted).c_str());
  if (status == -1) {
    out << "error: cannot start editor: " << std::strerror(errno) << '\n';
    return false;
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    out << "error: editor ";
    if (WIFEXITED(status)) out << "failed with exit status " << WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) out << "terminated by signal " << WTERMSIG(status);
    else out << "did not exit normally";
    out << "; input was not added\n";
    return false;
  }
  // Leaving the editor without saving a new named file is not an error: there
  // is nothing to run.
  if (named && !std::filesystem::exists(path, ec)) return true;
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    out << "error: cannot read " << what << " '" << path << "'\n";
    return false;
  }
  const std::string code{std::istreambuf_iterator<char>(file),
                         std::istreambuf_iterator<char>()};
  if (file.bad()) {
    out << "error: failed reading " << what << " '" << path << "'\n";
    return false;
  }
  if (code.find_first_not_of(" \t\r\n") == std::string::npos) return true;
  // Clang's incremental parser does not stop at the end of input inside an
  // open block, so incomplete text would hang the session.
  if (is_incomplete(code)) {
    out << "error: incomplete C++ input; input was not added\n";
    return false;
  }
  // Recorded in the session like typed input (%history, %save, %undo and a
  // restore see it), without the editor's trailing newline.
  return run_cpp_input(cpp, code.substr(0, code.find_last_not_of(" \t\r\n") + 1));
}

// %add [path ...]: adds each source file, or lists the added ones.
bool add_sources(CppInterpreter& cpp, const ParsedCommand& cmd,
                 std::ostream& out) {
  if (cmd.paths.empty() && cmd.add_flags.empty() && !cmd.add_exclude) {
    if (cpp.sources().empty()) out << "no source files added\n";
    for (const std::string& file : cpp.sources()) out << file << '\n';
    return true;
  }
  BlockAddOptions options;
  for (const Operand& flag : cmd.add_flags) {
    options.recursive |= flag.value == "--recursive";
    options.from_db |= flag.value == "--from-db";
    options.dry_run |= flag.value == "--dry-run";
    options.keep_going |= flag.value == "--keep-going";
    options.verbose |= flag.value == "--verbose";
    options.with_main |= flag.value == "--with-main";
    options.no_probe |= flag.value == "--no-probe";
  }
  if (cmd.add_exclude) options.exclude = cmd.add_exclude->value;
  std::vector<std::string> operands;
  for (const Operand& p : cmd.paths) operands.push_back(p.value);
  if (is_block_add(operands, options)) {
    const BlockAddReport report = cpp.add_source_block(operands, options);
    for (const std::string& line : format_block_add_report(report, options)) out << line << '\n';
    return report.ok;
  }
  bool ok = true;
  for (const Operand& p : cmd.paths) {
    const CppInterpreter::AddResult r = cpp.add_source(p.value);
    ok = r.ok && ok;
    out << (r.ok ? "" : "error: ") << r.message << '\n';
  }
  return ok;
}

// %class [name]: lists the session's classes, or describes one.
bool show_class(CppInterpreter& cpp, const ParsedCommand& cmd,
                std::ostream& out) {
  if (!cmd.class_name) {
    const std::vector<std::string> names = cpp.class_names();
    if (names.empty()) out << "no classes defined\n";
    for (const std::string& name : names) out << name << '\n';
    return true;
  }
  std::string error;
  if (const auto synopsis = cpp.describe_class(cmd.class_name->value, error)) {
    out << *synopsis;
  } else {
    out << "error: " << error << '\n';
    return false;
  }
  return true;
}

}  // namespace

CommandResult execute_command_unguarded(LibraryManager& libs, CppInterpreter& cpp,
                                        const ParsedCommand& cmd, std::ostream& out,
                                        unsigned source_depth);

// A command can run user code outside the interpreter's own guards: %lib runs
// a library's static constructors, for example.
CommandResult execute_command(LibraryManager& libs, CppInterpreter& cpp,
                              const ParsedCommand& cmd, std::ostream& out,
                              unsigned source_depth) {
  CommandResult result{true, false};
  const GuardOutcome outcome = run_guarded(GuardScope::Execute, [&] {
    result = execute_command_unguarded(libs, cpp, cmd, out, source_depth);
  });
  if (outcome.faulted()) {
    out << "error: " << outcome.message() << '\n';
    return {true, false};
  }
  return result;
}

CommandResult execute_command_unguarded(LibraryManager& libs, CppInterpreter& cpp,
                                        const ParsedCommand& cmd, std::ostream& out,
                                        unsigned source_depth) {
  if (!cmd.shell_commands.empty() && cmd.error.empty())
    return execute_command(libs, cpp, expand_shell_substitutions(cmd), out, source_depth);
  if (cmd.kind == CommandKind::Cpp) {
    return {true, false};  // C++ input is handled by the interactive REPL.
  }
  if (cpp.definitions_pending() && cmd.error.empty() && cmd.kind != CommandKind::DefineVariable &&
      cmd.kind != CommandKind::CommitDefines && cmd.kind != CommandKind::CancelDefines &&
      cmd.kind != CommandKind::Help && cmd.kind != CommandKind::Quit) {
    out << "error: definitions are pending; use %define, %commit-defines or %cancel-defines\n";
    return {true, false};
  }
  if (cmd.error.empty()) {
    bool handled = false;
    const CommandResult result = execute_session_command(libs, cpp, cmd, out, handled);
    if (handled) return result;
  }
  if (cmd.kind == CommandKind::GenerateDefines && cmd.error.empty()) {
    std::string error;
    const auto script = cpp.generate_defines(cmd.paths.front().value, error,
                                             cmd.definitions_tu ? cmd.definitions_tu->value : "");
    bool ok = script.has_value();
    if (script && cmd.definitions_output) {
      ok = write_definition_script(expand_home(cmd.definitions_output->value), *script,
                                   cmd.update_definitions, error);
      if (ok) {
        out << "generated definitions: " << cmd.definitions_output->value << '\n';
      }
    } else if (script) {
      out << *script;
    }
    if (!ok) {
      out << "error: " << error << '\n';
    }
    return {true, ok};
  }
  if (cmd.kind == CommandKind::PrepareDefines && cmd.error.empty()) {
    const auto result = cpp.prepare_defines(cmd.paths.front().value,
                                            cmd.definitions_tu ? cmd.definitions_tu->value : "");
    out << (result.ok ? "" : "error: ") << result.message << '\n';
    return {true, result.ok};
  }
  if ((cmd.kind == CommandKind::CommitDefines || cmd.kind == CommandKind::CancelDefines) &&
      cmd.error.empty()) {
    std::string error;
    const bool ok = cmd.kind == CommandKind::CommitDefines ? cpp.commit_defines(error)
                                                           : cpp.cancel_defines(error);
    out << (ok ? (cmd.kind == CommandKind::CommitDefines ? "committed definitions\n"
                                                         : "cancelled definitions\n")
               : "error: " + error + '\n');
    return {true, ok};
  }
  if ((cmd.kind == CommandKind::Set || cmd.kind == CommandKind::OptionValue) && cmd.error.empty()) {
    const auto value = get_option_text(cpp.options(), cmd.option_name);
    if (!value) {
      out << "error: " << unknown_option_message(cmd.option_name) << '\n';
      return {true, false};
    }
    if (cmd.kind == CommandKind::Set) {
      set_option_text(cpp.options(), cmd.option_name, cmd.option_value->value);
      if (cmd.option_name == "history_size" && session_context().set_history_size)
        session_context().set_history_size(cpp.options().history_size);
    }
    out << cmd.option_name << " = " << *get_option_text(cpp.options(), cmd.option_name) << '\n';
    return {true, true};
  }
  if (cmd.kind == CommandKind::DefineVariable && cmd.error.empty()) {
    std::string error;
    const auto& name = cmd.signature ? cmd.signature->value : cmd.symbol->value;
    const bool ok = cmd.signature ? cpp.define_callable(name, cmd.code->value, error)
                                  : cpp.define_variable(name, cmd.code->value, error);
    out << color_inspection(ok ? (cpp.definitions_pending() ? "staged: " : "defined: ") + name +
                                     '\n'
                               : "error: " + error + '\n',
                            inspection_colors_enabled());
    return {true, ok};
  }
  if ((cmd.kind == CommandKind::CompileOpts ||
       cmd.kind == CommandKind::AddCompileOpt ||
       cmd.kind == CommandKind::SetCompileOpts ||
       cmd.kind == CommandKind::UseCompileOpts) &&
      cmd.error.empty()) {
    const auto file = cmd.paths.empty() ? "" : cmd.paths.front().value;
    std::string error;
    if (cmd.kind == CommandKind::CompileOpts) {
      const auto result = cpp.describe_compile_options(error, file);
      out << color_inspection(result ? *result : "error: " + error + '\n',
                              inspection_colors_enabled());
      return {true, result.has_value()};
    } else if (cmd.kind == CommandKind::UseCompileOpts) {
      const bool updated = cpp.use_compile_options(file, error);
      out << color_inspection(
          updated ? "Session compile options updated:\n  Reference file : " +
                        file + "\n  Applies to     : future compilation\n"
                  : "error: " + error + '\n',
          inspection_colors_enabled());
      return {true, updated};
    } else {
      std::vector<std::string> flags;
      for (const auto& flag : cmd.compile_flags) flags.push_back(flag.value);
      const bool updated = cmd.kind == CommandKind::AddCompileOpt
                               ? cpp.add_compile_options(flags, error, file)
                               : cpp.set_compile_options(flags, error, file);
      const auto result =
          updated ? "Compile options updated:\n  Scope      : " +
                        (file.empty() ? std::string("global") : file) +
                        "\n  Action     : " +
                        (cmd.kind == CommandKind::AddCompileOpt ? "appended"
                                                                : "replaced") +
                        "\n  Applies to : future compilation\n"
                  : "error: " + error + '\n';
      out << color_inspection(result, inspection_colors_enabled());
      return {true, updated};
    }
  }
  if (cmd.kind == CommandKind::Edit && cmd.error.empty()) {
    return {true, edit_source(cpp, cmd, out)};
  }
  if (cmd.kind == CommandKind::Add && cmd.error.empty()) {
    return {true, add_sources(cpp, cmd, out)};
  }
  if (cmd.kind == CommandKind::Source && cmd.error.empty()) {
    return source_repl_file(libs, cpp, out, cmd.paths.front().value, source_depth);
  }
  if (cmd.kind == CommandKind::Reload && cmd.error.empty()) {
    std::vector<std::string> paths;
    for (const auto& path : cmd.paths) paths.push_back(path.value);
    if (paths.empty()) paths = cpp.sources();
    if (paths.empty()) out << "no source files added\n";
    bool ok = true;
    for (const auto& path : paths) {
      auto result = cpp.reload_source(path);
      out << (result.ok ? "" : "error: ") << result.message << '\n';
      ok = ok && result.ok;
    }
    return {true, ok};
  }
  if (cmd.kind == CommandKind::Class && cmd.error.empty()) {
    return {true, show_class(cpp, cmd, out)};
  }
  if ((cmd.kind == CommandKind::Methods || cmd.kind == CommandKind::Fields) && cmd.error.empty()) {
    std::string error;
    const auto result = cpp.describe_members(cmd.class_name->value,
                                             cmd.kind == CommandKind::Methods ? MemberKind::Methods
                                                                              : MemberKind::Fields,
                                             cmd.member_options, error);
    out << color_inspection(result ? *result : "error: " + error + '\n',
                            inspection_colors_enabled());
    return {true, result.has_value()};
  }
  if ((cmd.kind == CommandKind::Type || cmd.kind == CommandKind::Asm) && cmd.error.empty()) {
    std::string error;
    const auto type = cmd.kind == CommandKind::Asm
        ? cpp.symbol_assembly(cmd.symbol->value, error)
        : cpp.symbol_type(cmd.symbol->value, error);
    out << (type ? *type : "error: " + error + '\n');
    return {true, type.has_value()};
  }
  if ((cmd.kind == CommandKind::Ir || cmd.kind == CommandKind::Ast) && cmd.error.empty()) {
    std::string error;
    const auto text = cmd.kind == CommandKind::Ir
        ? cpp.symbol_ir(cmd.symbol->value, error)
        : cpp.symbol_ast(cmd.symbol->value, error, inspection_colors_enabled());
    out << (text ? *text : "error: " + error + '\n');
    return {true, text.has_value()};
  }
  if (cmd.kind == CommandKind::Info && cmd.error.empty()) {
    std::string error;
    if (const auto info = cpp.symbol_info(cmd.symbol->value, error))
      out << color_inspection(*info, inspection_colors_enabled());
    else
      out << color_inspection("error: " + error + '\n',
                              inspection_colors_enabled());
    return {true, error.empty()};
  }
  if ((cmd.kind == CommandKind::Libs || cmd.kind == CommandKind::LibInfo) &&
      cmd.error.empty()) {
    std::string error;
    const auto query = cmd.symbol ? cmd.symbol->value : "";
    const auto result =
        cmd.kind == CommandKind::Libs
            ? library_list(query, error, cmd.all_libraries.has_value())
            : library_info(query, error);
    out << color_inspection(error.empty() ? result : "error: " + error + '\n',
                            inspection_colors_enabled(),
                            cmd.kind == CommandKind::Libs);
    return {true, error.empty()};
  }
  if (cmd.kind == CommandKind::Symbols && cmd.error.empty()) {
    std::string error;
    // Long listings are cut by default; "max all" (or 0) prints everything.
    std::size_t limit = 1000;
    if (cmd.symbol_limit) {
      const auto& value = cmd.symbol_limit->value;
      limit = value == "all" ? 0 : std::strtoull(value.c_str(), nullptr, 10);
    }
    const auto result = cpp.symbol_list(
        cmd.library_regex ? cmd.library_regex->value : "",
        cmd.name_regex ? cmd.name_regex->value : "", error,
        cmd.all_symbols.has_value(), cmd.undefined_symbols.has_value(), limit);
    if (result)
      out << color_inspection(*result, inspection_colors_enabled(), true);
    else
      out << color_inspection("error: " + error + '\n',
                              inspection_colors_enabled());
    return {true, result.has_value()};
  }
  if (cmd.kind == CommandKind::Try && cmd.error.empty()) {
    // A crash, a hang or a change to the session in the child stays there.
    const IsolatedResult result = run_isolated([&] { return cpp.execute(cmd.code->value); }, 60);
    const std::string problem = describe_isolated(result);
    if (!problem.empty()) out << "error: " << problem << '\n';
    return {true, result.exited && result.status == 0};
  }
  if (cmd.kind == CommandKind::Restore && cmd.error.empty()) {
    std::string error;
    const std::string signature = cmd.signature ? cmd.signature->value : "";
    if (cpp.restore(signature, error, cmd.caller ? cmd.caller->value : "")) {
      if (cmd.signature)
        out << "restored: " << signature
            << (cmd.caller ? " in " + cmd.caller->value : "") << '\n';
      else
        out << "restored all mocks and hooks\n";
    } else {
      out << "error: " << error << '\n';
    }
    return {true, error.empty()};
  }
  if (cmd.kind == CommandKind::Hooks && cmd.error.empty()) {
    const auto hooks = cpp.active_hooks();
    if (hooks.empty()) out << "no active mocks or hooks\n";
    for (const auto& hook : hooks) {
      const char* name = hook.kind == HookKind::Mock  ? "%mock"
                         : hook.kind == HookKind::Pre ? "%pre"
                                                      : "%post";
      out << name << ' ' << hook.signature
          << (hook.caller.empty() ? "" : " in " + hook.caller) << " cpp`"
          << hook.body << "`\n";
    }
    return {};
  }
  if ((cmd.kind == CommandKind::Mock || cmd.kind == CommandKind::Pre ||
       cmd.kind == CommandKind::Post) &&
      cmd.error.empty()) {
    const HookKind kind = cmd.kind == CommandKind::Mock  ? HookKind::Mock
                          : cmd.kind == CommandKind::Pre ? HookKind::Pre
                                                         : HookKind::Post;
    std::string error;
    if (!cpp.set_hook(kind, cmd.signature->value, cmd.code->value, error,
                      cmd.caller ? cmd.caller->value : "")) {
      out << "error: " << error << '\n';
    } else {
      out << cmd.name << (cmd.code->value.empty() ? " cleared: " : " set: ")
          << cmd.signature->value
          << (cmd.caller ? " in " + cmd.caller->value : "") << '\n';
    }
    return {true, error.empty()};
  }
  bool ok = true;
  const bool keep_running = dispatch(cmd, libs, out, &ok);
  return {keep_running, ok};
}

}  // namespace example
