#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "editor_pch.hpp"

namespace clang {
class CompilerInstance;
}

namespace example {

enum class CompletionMode { Code, SymbolName, RecordName };

enum class SemanticKind {
  Variable,
  Parameter,
  Field,
  Function,
  Method,
  Type,
  Namespace,
  EnumConstant,
  Macro,
  Keyword
};

struct CompletionParameter {
  std::string name;
  std::string type;
  bool has_default = false;
  bool is_pack = false;
};

struct CompletionItem {
  std::string text;   // Only this text is inserted into the buffer.
  std::string label;  // Name and parameters, including overloads.
  std::string identity; // Stable qualified callable signature key.
  std::string detail; // Type or return type.
  std::string documentation;
  SemanticKind kind = SemanticKind::Variable;
  unsigned priority = 50; // Clang priority; smaller values rank first.
  bool is_header_path = false;
  bool insert_call = true;
  std::vector<CompletionParameter> parameters;
  bool variadic = false;
  // Signature help only: byte offset in the analysed text of the opening '('
  // (or '{') whose arguments the signature describes. Unset when Clang does not
  // place it in the edited text, for example inside a macro expansion.
  std::optional<std::size_t> call_open;
};

struct SemanticToken {
  std::size_t begin = 0; // Half-open UTF-8 byte offsets in the edited input.
  std::size_t end = 0;
  SemanticKind kind = SemanticKind::Variable;
};

// An error in the analysed text, in source order: byte offsets and Clang's
// message. Errors at the very end of the text are left out, since that is
// where the user is still typing.
struct EditorDiagnostic {
  std::size_t begin = 0;
  std::size_t end = 0;
  std::string message;
};

struct EditorAnalysis {
  bool pch_loaded = false;
  // Set when an EditorCancelScope flag fired; the other fields are incomplete.
  bool cancelled = false;
  // Set when a session declaration could not be imported into the analysis.
  bool imports_failed = false;
  std::string pch_error;
  std::vector<CompletionItem> items;
  std::vector<std::string> signatures;
  std::vector<CompletionItem> signature_items;
  unsigned active_parameter = 0;
  // Override the ordinary identifier prefix when completing a non-identifier
  // token such as an include path.
  std::optional<std::string> completion_prefix;
  std::vector<SemanticToken> tokens;
  // Only set by semantic (non-completion) analysis, and only when the session
  // declarations it depends on were all available. At most a few, first first.
  std::vector<EditorDiagnostic> diagnostics;
};

// While alive, analyses started on this thread stop early once `flag` is true.
// The editor's background worker uses it to drop work when a key arrives.
class EditorCancelScope {
public:
  explicit EditorCancelScope(const std::atomic<bool>& flag);
  ~EditorCancelScope();
  EditorCancelScope(const EditorCancelScope&) = delete;
  EditorCancelScope& operator=(const EditorCancelScope&) = delete;

private:
  const std::atomic<bool>* previous_;
};

// Uses a disposable syntax-only compiler; never executes edited input.
EditorAnalysis analyze_editor(std::unique_ptr<clang::CompilerInstance> compiler,
                              clang::CompilerInstance& session, const std::string& code,
                              bool completion, bool signatures_only = false,
                              const std::set<std::string>& pch_headers = {},
                              const EditorPchCache::MacroSnapshot* macro_snapshot = nullptr,
                              const EditorPchCache::DeclSnapshot* decl_snapshot = nullptr,
                              CompletionMode mode = CompletionMode::Code,
                              const std::vector<std::string>& identifier_names = {});
const char* semantic_kind_name(SemanticKind kind);

// Resolve a type-id against session declarations in a disposable syntax-only
// compiler. Template instantiation never changes the running interpreter.
std::optional<std::string> resolve_type_query(
    std::unique_ptr<clang::CompilerInstance> compiler,
    clang::CompilerInstance& session, const std::string& type, std::string& error);

} // namespace example
