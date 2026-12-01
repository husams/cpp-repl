#pragma once

#include <cstddef>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cpp_inspect.hpp"
#include "library_manager.hpp"
#include "repl_options.hpp"

namespace example {

// Leading '%' or '!' selects a REPL command; '$' queries a session option.
// Everything else is C++. Command grammar (blanks separate words):
//
// clang-format off
//   command   := lib | libs | libinfo | paths | add-path | add | reload | class | methods | fields | info
//              | type | asm | ir | ast | shell | symbols | demangle | define | hook | hooks | restore | compile-opts
//              | add-compile-opt | set-compile-opts | use-compile-opts | edit | set | clear | help | quit
//              | history | save | restore-session | undo | reset | vars | time
//   set       := "%set" option "=" value
//   option    := "print_values" | "keep_hints" | "theme" | "hint_delay"
//              | "print_depth" | "print_elements" | "pager" | "history_size"
//   value     := "true" | "false" | "dark" | "light" | "none" | "auto" | "off" | number
//   query     := "$" option
//   lib       := "%lib" { path }                 zero or more paths
//   libs      := "%libs" [ "all" ] [ regex ]     loaded library names only
//   paths     := "%paths"                       current library search paths
//   libinfo   := "%libinfo" library              name, path or regex
//   add-path  := "%add-path" path { ":" path }   blanks around ':' allowed
//   add       := "%add" { path | option }        files, directories or globs
//   option    := "--recursive" | "--from-db" | "--dry-run" | "--keep-going"
//              | "--verbose" | "--with-main" | "--no-probe" | "--exclude" regex
//   source    := "%source" path
//   edit      := "%edit" [ path ]               edit C++ input with $EDITOR; a
//                                                path is kept, else a temporary file
//   reload    := "%reload" { path }              no argument: reload all
//   compile-opts := "%compile-opts" [ file ]
//   add-compile-opt := "%add-compile-opt" [ file ] flag { flag-or-value }
//   set-compile-opts := "%set-compile-opts" [ file ] { flag-or-value }
//   use-compile-opts := "%use-compile-opts" file
//   file      := first shell-quoted word not starting with '-'
//   flag-or-value := shell-quoted word, without expansion or execution
//   class     := "%class" [ name ]               name := ident { "::" ident }
//   members   := ("%methods" | "%fields") name [ "access" access ]
//                [ "include-parents" ("true" | "false") ]
//   access    := "public" | "private" | "protected" | "all"
//   info      := "%info" symbol                  qualified or mangled name
//   type      := "%type" symbol                  print the declared type
//   asm       := "%asm" symbol                   disassemble a function or method
//   ir        := "%ir" symbol                    LLVM IR of a function or method
//   ast       := "%ast" symbol                   Clang AST dump of a declaration
//   shell     := "!" shell-command               one physical line, /bin/sh -c
//   demangle  := "%demangle" symbol              mangled or plain name
//   define    := "%define" (symbol | signature) "cpp`" (initializer | body) "`"
//   generate  := "%generate-defines" path [ "--tu" path ] [ "--output" path ] [ "--update" ]
//   prepare   := "%prepare-defines" path [ "--tu" path ]
//   commit    := "%commit-defines"
//   cancel    := "%cancel-defines"
//   symbols   := "%symbols" [ "all" ] [ "undefined" ] [ "lib" regex ] [ "name" regex ]
//                [ "max" (count | "all") ]
//   hook      := ("%mock" | "%pre" | "%post") signature [ "in" signature ] "cpp`" body "`"
//   restore   := "%restore" [ signature [ "in" signature ] ]
//   hooks     := "%hooks"
//   help      := "%help" [ command ]            command := name with or without '%'
//   history   := "%history" [ number | "all" ]   accepted inputs of this session
//   save      := "%save" path [ "--force" ]      accepted inputs as a .repl script
//   restore-session := "%restore-session"        replay an interrupted session
//   undo      := "%undo" [ number ]              remove the last accepted input(s)
//   reset     := "%reset"                        restart with an empty session
//   vars      := "%vars"                         list session variables
//   time      := "%time" input                   run C++ and print the elapsed time
//   clear     := "%clear"
//   quit      := "%quit"
//   Most command arguments may contain ``shell script`` substitutions, including
//   newlines. They run only when submitted; %set and $option never expand them.
//   path      := '"' { any char but '"' } '"'    quoted, may contain blanks
//              | word                            no blanks (and no ':' in
//                                                %add-path)
// clang-format on
enum class CommandKind {
  Cpp,
  Lib,
  Libs,
  LibInfo,
  Paths,
  AddPath,
  Add,
  Edit,
  Source,
  Reload,
  CompileOpts,
  AddCompileOpt,
  SetCompileOpts,
  UseCompileOpts,
  Set,
  OptionValue,
  Class,
  Methods,
  Fields,
  Info,
  Type,
  Asm,
  Ir,
  Ast,
  Shell,
  Demangle,
  DefineVariable,
  GenerateDefines,
  PrepareDefines,
  CommitDefines,
  CancelDefines,
  Symbols,
  Mock,
  Pre,
  Post,
  Restore,
  Try,
  Hooks,
  History,
  Save,
  RestoreSession,
  Undo,
  Reset,
  Vars,
  Time,
  Clear,
  Help,
  Quit,
  Unknown
};

struct CommandInfo {
  const char* name;  // including the leading '%'
  CommandKind kind;
  const char* usage;  // argument synopsis with a leading space, or ""
  const char* description;
};

const std::vector<CommandInfo>& command_table();
const CommandInfo* find_command(std::string_view name);
std::vector<std::string> command_names();

// Byte range [begin, end) in the parsed text.
struct Span {
  std::size_t begin = 0;
  std::size_t end = 0;
};

// A path or class name operand.
struct Operand {
  std::string value;  // without the surrounding quotes
  Span span;          // including the quotes
};

struct ParsedCommand {
  CommandKind kind = CommandKind::Cpp;
  std::string name;  // "%lib", "%foo", ...; empty for Cpp
  // Byte offsets into the parsed text (valid for non-Cpp kinds).
  std::size_t name_begin = 0;
  std::size_t name_end = 0;
  std::size_t arg_begin = 0;  // text.size() when there is no argument
  std::vector<Operand> paths;         // %lib / %add-path / %add operands
  std::vector<Operand> add_flags;     // %add --recursive and the other plain options
  std::optional<Operand> add_exclude;  // %add --exclude regex
  std::vector<Operand> compile_flags;  // shell-quoted compiler flags and values
  std::vector<Span> separators;       // the ':' between %add-path operands
  std::optional<Operand> class_name;  // %class operand
  MemberOptions member_options;       // %methods / %fields defaults
  std::optional<Operand> access_filter;
  std::optional<Operand> parents_filter;
  std::optional<Operand> symbol;      // %info / %demangle / library inspection
  std::optional<Operand> library_regex;  // %symbols lib
  std::optional<Operand> name_regex;     // %symbols name
  std::optional<Span> all_symbols;       // %symbols all (include system libraries)
  std::optional<Span> undefined_symbols; // %symbols undefined (unresolved only)
  std::optional<Operand> symbol_limit;   // %symbols max <count|all>
  std::optional<Span> all_libraries;     // %libs all (include system libraries)
  std::optional<Operand> signature;   // %mock / %pre / %post / %restore target
  std::optional<Operand> caller;      // optional direct caller after "in"
  std::optional<Operand> code;        // contents of cpp`...`
  std::optional<Operand> definitions_output;
  std::optional<Operand> definitions_tu;
  bool update_definitions = false;
  std::string option_name;            // %set target or $query name
  std::optional<Operand> option_value;  // boolean value for %set
  std::optional<Span> option_equals;    // '=' in a %set assignment
  std::vector<Operand> shell_commands;  // deferred ``...`` blocks; spans include delimiters
  std::string original_text;           // retained for shell substitution; the expanded text after it
  bool incomplete = false;            // an open cpp` or `` block
  // First grammar violation; empty when the command is well formed.
  std::string error;
  Span error_span;  // the offending text (may be empty, e.g. a missing path)
};

ParsedCommand parse_command(std::string_view text, bool allow_shell = true);

// Run deferred shell blocks and parse their substituted stdout once. Parsing,
// highlighting and completion never launch a process. Failure carries an error.
ParsedCommand expand_shell_substitutions(const ParsedCommand& command);

// Execute one submitted shell line, streaming stdout/stderr to out. Child
// stdin is /dev/null so it cannot consume subsequent piped REPL input.
bool execute_shell(const std::string& script, std::ostream& out, std::string& error);

// True for '%'/'!' commands and '$' session-option queries.
bool is_command_line(std::string_view text);

// True if Enter should continue the input instead of submitting it. Commands
// with an open cpp` or `` block continue; C++ continues while is_incomplete().
bool wants_more_input(std::string_view text);

// Runs a parsed command, writing all output (errors prefixed "error: ") to
// `out`. A command with a grammar error only prints the error and its usage.
// Returns false when the REPL should exit (%quit); optional ok reports success.
// Cpp kind is a no-op, and so
// are interpreter commands (%add, %class and hooks): the REPL runs them.
bool dispatch(const ParsedCommand& cmd, LibraryManager& libs, std::ostream& out,
              bool* ok = nullptr);

// Filesystem completions for a partially typed path (keeps the typed
// directory prefix, appends '/' to directories).
std::vector<std::string> complete_path(std::string_view typed, bool dirs_only);

// Number of Unicode code points in a UTF-8 string.
std::size_t utf8_length(std::string_view s);

}  // namespace example
