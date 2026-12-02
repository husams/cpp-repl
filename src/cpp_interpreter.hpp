#pragma once

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "block_add.hpp"
#include "cpp_inspect.hpp"
#include "editor_analysis.hpp"
#include "function_hooks.hpp"
#include "repl_options.hpp"

namespace clang {
class Interpreter;
class Value;
struct PartialTranslationUnit;
}  // namespace clang

namespace example {

class ProjectCompilationDatabase;
class NativeSymbolExports;
class SourceReload;
class EditorPchCache;
class AssemblyCatalog;
class ValueRuntime;
class SourceBatch;
struct PreparedDefinitions;
struct SourceCompileOptions;

// The clang-repl engine behind the REPL: clang::Interpreter parses each input
// as a partial translation unit on top of the earlier ones, and runs it
// in-process with the ORC JIT. Clang diagnostics go to stderr.
class CppInterpreter {
 public:
  // `args` are extra compiler flags (e.g. -std=c++20, -I<dir>). Returns
  // nullptr and sets `error` on failure.
  static std::unique_ptr<CppInterpreter> create(
      const std::vector<std::string>& args, std::string& error);

  ~CppInterpreter();
  CppInterpreter(const CppInterpreter&) = delete;
  CppInterpreter& operator=(const CppInterpreter&) = delete;

  // Parses and runs one input; value expressions print when options().
  // print_values is enabled. Returns false after reporting an error; the
  // session stays usable.
  bool execute(const std::string& code);

  ReplOptions& options() { return options_; }

  const ReplOptions& options() const { return options_; }

  // Empty body removes that hook. A failed update preserves existing hooks.
  bool set_hook(HookKind kind, const std::string& signature, const std::string& body,
                std::string& error, const std::string& caller = "");
  // Removes the mock and both hooks together; empty signature restores the
  // whole session. Repeated restores are harmless.
  bool restore(const std::string& signature, std::string& error, const std::string& caller = "");
  // Active signatures and original C++ bodies, sorted by signature and kind;
  // does not execute code.
  std::vector<ActiveHook> active_hooks() const;

  // Returns the value of a final C++ expression without ';' ("" when there is
  // none), or nullopt on error. Independent of the automatic display options.
  std::optional<std::string> evaluate(const std::string& code);

  struct Completions {
    std::vector<std::string> names;  // sorted insertion candidates
    std::string prefix;              // text before the cursor to replace
    std::vector<CompletionItem> items;
    std::vector<std::string> signatures;
    std::vector<CompletionItem> signature_items;
    unsigned active_parameter = 0;
  };

  // Clang completion at the end of `code` (the text before the cursor), with
  // structured overloads and signature help. Imports current session declarations
  // into a disposable compiler; edited input is never executed.
  Completions complete(const std::string& code);
  // Complete command operands through Clang, without enumerating session symbols.
  // Namespaces are offered with :: so callers can continue into their scope.
  // Inserts qualified declaration names, as required by inspection commands.
  Completions complete_symbol_name(const std::string& name, bool records_only = false);
  // Signature metadata without enumerating the entire external symbol table.
  Completions signatures(const std::string& code);
  std::vector<SemanticToken> semantic_tokens(const std::string& code);
  // The C++ standard of the session's compiler (11, 14, 17, 20, 23, 26), which
  // decides which words the editor colours as keywords.
  int language_standard() const;

  // Tokens plus the errors in `code` that are not just unfinished input.
  struct SemanticAnalysis {
    std::vector<SemanticToken> tokens;
    std::vector<EditorDiagnostic> diagnostics;
  };
  SemanticAnalysis semantic_analysis(const std::string& code);

  // Background analysis for the line editor. Between begin_background_editing()
  // and end_background_editing() a worker thread may read the session, so the
  // caller must not execute input in that window. The calls below never wait
  // for analysis: they return a finished result, or nullopt after queueing the
  // request, and `notify` runs on the worker once new results are ready. The
  // synchronous calls above and complete()/signatures() stop the worker first,
  // so they are safe to use in the same window.
  void set_background_notify(std::function<void()> notify);
  void begin_background_editing();
  void end_background_editing();
  // A key arrived: queued requests are dropped and the running one is abandoned.
  void cancel_background_editing();
  std::optional<SemanticAnalysis> background_semantic_analysis(const std::string& code);
  std::optional<Completions> background_signatures(const std::string& prefix);
  // Prepare the startup-header cache before accepting interactive input.
  void prepare_editor();
  // Cache diagnostics; the path is empty when the editor uses session imports.
  std::string editor_pch_path() const;
  std::string editor_pch_status() const;
  // Files read and hashed to validate the cached PCH at startup (for tests).
  std::size_t editor_pch_validation_reads() const;

  // Parses and runs a C++ source file in the session as if it were
  // #included, so diagnostics point into the file and its own #include "..."
  // lines resolve next to it. Compile options come from the startup database,
  // using an exact entry or a C++ entry in the same directory. A file can be
  // added once; edits are reloaded before the next C++ input. Existing objects
  // and compiled callers retain their original definitions.
  struct AddResult {
    bool ok;
    std::string message;
  };
  AddResult add_source(const std::string& path);
  AddResult reload_source(const std::string& path);
  // Block add: expands directories, globs and --from-db into C++ files, parses
  // all of them before running any, resolves symbols across the batch, then
  // adds them together. A failure rolls the whole batch back unless
  // options.keep_going is set. See block_add.hpp and README (%add).
  BlockAddReport add_source_block(const std::vector<std::string>& operands,
                                  const BlockAddOptions& options);
  const std::vector<std::string>& sources() const { return sources_; }
  const std::string& compilation_database_path() const;
  // Empty file selects global flags. File append inherits database/global
  // flags; file replacement discards its database flags and retains globals.
  // Updates affect future compilation, preserve live state, and are atomic on
  // validation errors. Manual include paths are anchored to the current cwd.
  bool add_compile_options(const std::vector<std::string>& flags,
                           std::string& error, const std::string& file = "");
  bool set_compile_options(const std::vector<std::string>& flags,
                           std::string& error, const std::string& file = "");
  bool use_compile_options(const std::string& file, std::string& error);
  std::optional<std::string> describe_compile_options(
      std::string& error, const std::string& file = "") const;

  // Classes defined by user code (inputs, added sources and their non-system
  // headers; qualified names), and a synopsis of one:
  // bases, members, size and field offsets. describe_class() returns nullopt
  // and sets `error` if `name` is not a class.
  std::vector<std::string> class_names();
  std::optional<std::string> describe_class(const std::string& name, std::string& error);
  std::optional<std::string> describe_members(const std::string& name, MemberKind kind,
                                              MemberOptions options, std::string& error);
  // Symbol metadata (all overloads for a name) and available JIT addresses.
  // Does not parse/evaluate user expressions or call the inspected symbol.
  std::optional<std::string> symbol_info(const std::string& name, std::string& error);
  // Declared symbol types or resolved C++ type-ids (including metafunctions).
  // No expression evaluation or JIT/native lookup.
  std::optional<std::string> symbol_type(const std::string& name, std::string& error);
  // Disassemble emitted function bodies without calling them; names may select
  // multiple overloads, while typed signatures and mangled names select one.
  std::optional<std::string> symbol_assembly(const std::string& name, std::string& error);
  // LLVM IR of a function definition as Clang generates it, and the AST dump
  // of a declaration. Names select as for symbol_assembly; neither calls or
  // changes anything. The AST dump uses ANSI colours only if `colors`.
  std::optional<std::string> symbol_ir(const std::string& name, std::string& error);
  std::optional<std::string> symbol_ast(const std::string& name, std::string& error,
                                        bool colors = false);
  std::vector<std::string> symbol_names();
  // Define missing storage and publish it to the native loader before %lib.
  // Existing session/library definitions are never replaced.
  bool define_variable(const std::string& name, const std::string& initializer,
                        std::string& error);
  bool define_callable(const std::string& signature, const std::string& body, std::string& error);
  // Analyze without executing or changing the live compiler/JIT.
  std::optional<std::string> generate_defines(const std::string& path, std::string& error,
                                              const std::string& translation_unit = "");
  AddResult prepare_defines(const std::string& path, const std::string& translation_unit = "");
  bool commit_defines(std::string& error);
  bool cancel_defines(std::string& error);

  bool definitions_pending() const { return prepared_definitions_ != nullptr; }
  // Defined native exports and emitted session functions/globals. Regex filters
  // search full library paths (or <session>) and demangled qualified names.
  // System libraries are hidden unless include_system is true. A nonzero limit
  // lists only that many names and says how many were left out.
  std::optional<std::string> symbol_list(const std::string& library_regex,
                                       const std::string& name_regex, std::string& error,
                                       bool include_system = false,
                                       bool undefined_only = false,
                                       std::size_t limit = 0);

  // Makes the symbols of a shared library (already dlopen-ed or not) visible
  // to JIT-ed code. Returns an error message, or "" on success.
  std::string load_library(const std::string& path);

  // "LLVM <version>" of the linked Clang.
  static std::string version();

  // Session control (cpp_interpreter_session.cpp). input_count() counts the
  // interpreter's inputs and latest_input() identifies the newest one. %undo
  // removes inputs, given by the latest_input() taken after each (oldest
  // first), only when they merely declared things: statements, redefinitions,
  // initializers that run code, destructors that run at exit and active hooks
  // are refused with `error`, because their effects cannot be taken back.
  // variable_list() gives (type, name) of the variables that user code
  // defined, sorted by name.
  std::size_t input_count();
  const void* latest_input();
  bool undo_inputs(const std::vector<const void*>& units, std::string& error);
  std::vector<std::pair<std::string, std::string>> variable_list();

 private:
  friend class SourceBatch;
  CppInterpreter(std::unique_ptr<clang::Interpreter> interp, llvm::orc::LLJIT& jit,
                 std::vector<std::string> args,
                 std::unique_ptr<ProjectCompilationDatabase> database);
  void install_value_runtime();
  bool run(const std::string& code, clang::Value& value, bool capture_semicolon_expression = false);
  bool run_raw(const std::string& code, clang::Value& value,
               std::vector<std::string>* abi_exports = nullptr,
               bool capture_semicolon_expression = false);
  bool stage_definition_input(const std::string& code);
  bool with_compile_options(const SourceCompileOptions& options,
                            const std::function<bool(const std::string&)>& action,
                            std::string& error);
  bool update_compile_options(const std::vector<std::string>& flags,
                              bool replace, const std::string& file,
                              std::string& error);
  Completions complete_editor(const std::string& code, bool signatures_only,
                             CompletionMode mode = CompletionMode::Code);
  EditorAnalysis analyze_editor_input(const std::string& code, bool completion,
                                      bool signatures_only = false,
                                      CompletionMode mode = CompletionMode::Code);
  // The synchronous editor requests without the worker handshake; the worker
  // itself uses these. nullopt: cancelled before the result was complete.
  std::optional<SemanticAnalysis> analyze_semantics(const std::string& code);
  std::optional<Completions> complete_editor_now(const std::string& code, bool signatures_only,
                                                 CompletionMode mode = CompletionMode::Code);

  struct FileCompileOptions {
    bool replace_database = false;
    std::vector<std::string> flags;
  };
  SourceCompileOptions source_compile_options(
      const std::string& file, const FileCompileOptions* candidate = nullptr,
      const std::vector<std::string>* globals = nullptr) const;

  // Keep absolute exports alive while the JIT destroys its global objects.
  AddResult load_source(const std::string& path, bool reload);
  void reload_changed_sources();
  std::unique_ptr<NativeSymbolExports> native_exports_;
  // The preprocessor callbacks refer to this state until interpreter shutdown.
  std::unique_ptr<SourceReload> source_reload_;
  std::unique_ptr<EditorPchCache> editor_pch_;
  std::unique_ptr<clang::Interpreter> interp_;
  std::unique_ptr<ValueRuntime> values_;
  std::unique_ptr<PreparedDefinitions> prepared_definitions_;
  bool preparing_definitions_ = false;
  std::function<bool(clang::PartialTranslationUnit&)> check_generated_default_;
  llvm::orc::LLJIT& jit_;  // Owned by interp_'s incremental executor.
  std::shared_ptr<AssemblyCatalog> assembly_;
  FunctionHooks hooks_;
  ReplOptions options_;
  std::vector<std::string> args_;  // the user's compiler flags, for completion
  std::vector<std::string> sources_;  // canonical paths of the %add-ed files
  std::map<std::string, std::string> source_contexts_; // explicit header --tu selections
  std::unique_ptr<ProjectCompilationDatabase> database_;
  std::map<std::string, FileCompileOptions> file_options_;
  std::string reference_file_;
  std::string reference_directory_;
  std::vector<std::string> reference_global_overrides_;
  bool global_options_changed_ = false;
  bool compile_scope_active_ = false;
  std::string source_input_;
  bool reloading_source_ = false;
  // Repaints can request the same buffer repeatedly. A new incremental TU or
  // changed compiler flags invalidates the analysis without retaining AST nodes.
  const void* semantic_context_ = nullptr;
  std::string semantic_code_;
  std::vector<std::string> semantic_args_;
  std::vector<SemanticToken> semantic_cache_;
  std::vector<EditorDiagnostic> semantic_diagnostics_;
  const void* completion_context_ = nullptr;
  std::string completion_code_;
  std::vector<std::string> completion_args_;
  Completions completion_cache_;
  bool completion_signatures_only_ = false;
  CompletionMode completion_mode_ = CompletionMode::Code;
  const void* editor_identifiers_context_ = nullptr;
  std::vector<std::string> editor_identifiers_;
  // Declared last: the worker must stop before anything it reads goes away.
  struct BackgroundState;
  std::unique_ptr<BackgroundState> background_;
};

}  // namespace example
