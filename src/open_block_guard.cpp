#include "open_block_guard.hpp"

#include <map>
#include <memory>
#include <mutex>

#include "clang/AST/DeclBase.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Interpreter/Interpreter.h"
#include "clang/Lex/PPCallbacks.h"
#include "clang/Lex/Preprocessor.h"
#include "clang/Lex/Token.h"
#include "clang/Sema/Scope.h"
#include "clang/Sema/Sema.h"

namespace example {
namespace {

// The innermost guard of this thread. The watcher and the callbacks of a
// preprocessor look their guard up here, so nested guards need no second set.
thread_local OpenBlockGuard* t_active = nullptr;

// Preprocessors that already own the callbacks. Never destroyed: sessions can
// end during static destruction.
std::mutex& registry_mutex() {
  static std::mutex& mutex = *new std::mutex;
  return mutex;
}
std::map<const clang::Preprocessor*, OpenBlockCallbacks*>& registry() {
  static auto& callbacks = *new std::map<const clang::Preprocessor*, OpenBlockCallbacks*>;
  return callbacks;
}

// What Clang's lexer returns at the end of an incremental input
// (PPLexerChange.cpp, HandleEndOfFile), built without lexing.
void make_end_token(clang::Token& token, clang::Preprocessor& preprocessor) {
  const clang::SourceManager& manager = preprocessor.getSourceManager();
  const clang::SourceLocation where = manager.getLocForEndOfFile(manager.getMainFileID());
  token.startToken();
  token.setKind(clang::tok::annot_repl_input_end);
  token.setLocation(where);
  token.setAnnotationEndLoc(where);
  token.setAnnotationValue(nullptr);
}

}  // namespace

// Added once per preprocessor, which owns and destroys it; the registry entry
// goes with it, so a later preprocessor at the same address is registered
// again.
class OpenBlockCallbacks final : public clang::PPCallbacks {
 public:
  explicit OpenBlockCallbacks(clang::Preprocessor& preprocessor) : preprocessor_(preprocessor) {
    std::lock_guard<std::mutex> lock(registry_mutex());
    registry()[&preprocessor_] = this;
  }
  ~OpenBlockCallbacks() override {
    std::lock_guard<std::mutex> lock(registry_mutex());
    registry().erase(&preprocessor_);
  }

  // Not FileChanged: after that call HandleEndOfFile still reads CurPPLexer,
  // which entering a token stream clears. This one is the last thing it does
  // with the lexer, and its arguments are already evaluated.
  void LexedFileChanged(clang::FileID file, LexedFileChangeReason reason,
                        clang::SrcMgr::CharacteristicKind, clang::FileID exited,
                        clang::SourceLocation) override {
    // Each incremental input is a buffer entered on top of the main file.
    if (reason != LexedFileChangeReason::ExitFile ||
        file != preprocessor_.getSourceManager().getMainFileID())
      return;
    if (OpenBlockGuard* guard = OpenBlockGuard::active_for(preprocessor_))
      guard->end_of_input(exited);
  }

  // The parser's current token as of the last guard, to find a parser that was
  // left holding eof.
  clang::Token* last_parser_token = nullptr;

 private:
  clang::Preprocessor& preprocessor_;
};

OpenBlockGuard::OpenBlockGuard(clang::Interpreter& interpreter)
    : preprocessor_(interpreter.getCompilerInstance()->getPreprocessor()),
      sema_(interpreter.getCompilerInstance()->getSema()),
      previous_(t_active) {
  {
    std::lock_guard<std::mutex> lock(registry_mutex());
    const auto found = registry().find(&preprocessor_);
    callbacks_ = found == registry().end() ? nullptr : found->second;
  }
  if (!callbacks_) {
    auto added = std::make_unique<OpenBlockCallbacks>(preprocessor_);
    callbacks_ = added.get();
    preprocessor_.addPPCallbacks(std::move(added));
  }
  // An earlier parse left the parser holding eof (no guard was there to
  // repair it): every input would be ignored.
  if (callbacks_->last_parser_token && callbacks_->last_parser_token->is(clang::tok::eof))
    make_end_token(*callbacks_->last_parser_token, preprocessor_);
  owns_watcher_ = active_for(preprocessor_) == nullptr;
  t_active = this;
  if (!owns_watcher_) return;
  clang::Preprocessor* const preprocessor = &preprocessor_;
  preprocessor_.setTokenWatcher([preprocessor](const clang::Token& token) {
    OpenBlockGuard* guard = active_for(*preprocessor);
    if (!guard) return;
    // The first token of a parse is lexed into the parser's own current token.
    if (!guard->parser_token_) guard->parser_token_ = const_cast<clang::Token*>(&token);
    const clang::tok::TokenKind kind = token.getKind();
    if (kind == clang::tok::l_brace)
      ++guard->open_;
    else if (kind == clang::tok::r_brace && guard->open_ != 0)
      --guard->open_;
  });
}

OpenBlockGuard::~OpenBlockGuard() {
  restore_error_limit();
  if (parser_token_) callbacks_->last_parser_token = parser_token_;
  t_active = previous_;
  if (owns_watcher_) preprocessor_.setTokenWatcher(nullptr);
}

OpenBlockGuard* OpenBlockGuard::active_for(const clang::Preprocessor& preprocessor) {
  for (OpenBlockGuard* guard = t_active; guard; guard = guard->previous_)
    if (&guard->preprocessor_ == &preprocessor) return guard;
  return nullptr;
}

bool OpenBlockGuard::parser_inside_block() const {
  // Only after an error: recovery may have consumed a `}`, so the braces
  // balance while the parser is still in the block.
  if (!preprocessor_.getDiagnostics().hasErrorOccurred()) return false;
  // The bodies of a brace-less `if` or `for` are scopes too, but not blocks.
  for (const clang::Scope* scope = sema_.getCurScope(); scope && scope->getParent();
       scope = scope->getParent()) {
    const clang::DeclContext* entity = scope->getEntity();
    // A top-level statement has a scope of its own without any braces.
    if (!scope->getParent()->getParent() && entity &&
        entity->getDeclKind() == clang::Decl::TopLevelStmt)
      continue;
    if (scope->getFlags() & (clang::Scope::CompoundStmtScope | clang::Scope::ClassScope))
      return true;
    if (entity && (entity->isNamespace() || entity->getDeclKind() == clang::Decl::LinkageSpec))
      return true;
  }
  return false;
}

void OpenBlockGuard::raise_error_limit() {
  clang::DiagnosticsEngine& diagnostics = preprocessor_.getDiagnostics();
  const unsigned limit = diagnostics.getDiagnosticOptions().ErrorLimit;
  if (limit == 0 || limit_raised_) return;
  limit_raised_ = true;
  diagnostics.setErrorLimit(diagnostics.getNumErrors() + limit);
}

void OpenBlockGuard::restore_error_limit() {
  if (!limit_raised_) return;
  limit_raised_ = false;
  clang::DiagnosticsEngine& diagnostics = preprocessor_.getDiagnostics();
  diagnostics.setErrorLimit(diagnostics.getDiagnosticOptions().ErrorLimit);
}

void OpenBlockGuard::end_of_input(clang::FileID input) {
  input_ended_ = true;
  if (needs_finish_) return;
  if (open_ == 0 && !parser_inside_block()) {
    // Nothing to do yet; an error reported from here on may still need
    // error_reported(), and Clang drops errors past its limit.
    raise_error_limit();
    return;
  }
  needs_finish_ = true;
  entered_stream_ = true;
  auto end = std::make_unique<clang::Token[]>(1);
  end[0].startToken();
  end[0].setKind(clang::tok::eof);
  end[0].setLocation(preprocessor_.getSourceManager().getLocForEndOfFile(input));
  preprocessor_.EnterTokenStream(std::move(end), 1, /*DisableMacroExpansion=*/true,
                                 /*IsReinject=*/false);
}

void OpenBlockGuard::error_reported(clang::Preprocessor& preprocessor) {
  OpenBlockGuard* guard = active_for(preprocessor);
  // A cached end token that is replayed is converted again.
  if (!guard || !guard->input_ended_ || !guard->parser_token_ ||
      guard->parser_token_->isNot(clang::tok::annot_repl_input_end) ||
      !guard->parser_inside_block())
    return;
  guard->needs_finish_ = true;
  clang::Token& token = *guard->parser_token_;
  const clang::SourceLocation where = token.getLocation();
  token.startToken();
  token.setKind(clang::tok::eof);
  token.setLocation(where);
}

void OpenBlockGuard::finish() {
  restore_error_limit();
  if (!needs_finish_) return;
  needs_finish_ = false;
  entered_stream_ = false;
  // The first Lex pops the exhausted token stream, which would otherwise hide
  // the next input's ExitFile from the callbacks.
  clang::Token end;
  end.startToken();
  for (int attempt = 0; attempt != 4 && end.isNot(clang::tok::annot_repl_input_end); ++attempt)
    preprocessor_.Lex(end);
  if (end.is(clang::tok::annot_repl_input_end) && parser_token_ &&
      parser_token_->is(clang::tok::eof))
    *parser_token_ = end;
}

void OpenBlockGuard::repair_after_fault() {
  restore_error_limit();
  // A token stream left on the stack would end the next input in a token
  // lexer, where the callbacks are not called.
  if (entered_stream_)
    for (int attempt = 0;
         attempt != 4 && !preprocessor_.getCurrentLexer() && preprocessor_.getCurrentFileLexer();
         ++attempt)
      preprocessor_.RemoveTopOfLexerStack();
  entered_stream_ = false;
  needs_finish_ = false;
  if (parser_token_ && parser_token_->is(clang::tok::eof))
    make_end_token(*parser_token_, preprocessor_);
}

}  // namespace example
