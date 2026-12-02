#pragma once

#include "clang/Basic/SourceLocation.h"

namespace clang {
class Interpreter;
class Preprocessor;
class Sema;
class Token;
}  // namespace clang

namespace example {

class OpenBlockCallbacks;

// Turns an input that ends inside an open `{` into an error instead of a
// hang. The parser's block loops run `while (Tok.isNot(tok::r_brace) &&
// Tok.isNot(tok::eof))`, but an incremental input ends with
// tok::annot_repl_input_end, so at the end of such an input they report
// "expected expression" for ever. A text check cannot decide this: macros,
// #if alternatives and included files change which braces the parser sees.
// The guard counts the `{` and `}` tokens the preprocessor really delivers.
//
// When the input buffer ends inside a block, the parser receives tok::eof
// instead of the end token: every parser loop and Parser::SkipUntil stops at
// eof, and Clang reports its own `expected '}'`. Entering `}` tokens is not
// enough, because SkipUntil consumes its first token even when it is a `}`,
// and so is rewriting the delivered end token, because the token cache
// replays the original while the parser backtracks. The token is entered as
// the buffer is left, below the cache. The same is done when an error has
// already been reported and the parser is still inside a block although the
// braces balance (`void f() { g( }`: recovery ate the `}`).
//
// A tentative parse can use up the input before any error exists, so nothing
// is entered then (`void f() { int (*fp)( }`); the error that comes later
// makes recovery eat the `}` and the block loop spins on the end token, which
// is already in the cache. So when an error is reported after the input has
// ended and the parser is inside a block, the parser's current token (the end
// token) is turned into eof in place (error_reported()).
//
// The parser must not keep holding eof, or it would ignore every later input.
// finish() lexes the real end token and stores it where the parser keeps its
// current token, whose address is that of the first token delivered during
// the parse (IncrementalParser reads it with ConsumeAnyToken). Its normal
// "skip the previous end token" step then runs for the next input. After a
// fault nothing may be lexed, so repair_after_fault() pops the token stream
// this parse entered (left on the stack, the next input would end in a token
// lexer and skip the callbacks) and builds the end token by hand. A guard that
// finds the parser still holding eof at its start does the same repair; the
// callbacks remember the token's address between parses.
//
// An error reported after the input ended must still reach error_reported(),
// so the engine's error limit is raised until the parse is over.
//
// Known limit: a function-like macro call left open at the end of an input is
// not seen when no brace is open and no error was reported (`#define OPEN M(`
// then `OPEN`, or a file ending in `M(`); the preprocessor itself then loops.
// Callers keep such text away from the parser where they can (a piped or
// --json input that is text-incomplete is not run).
//
// Create one around each clang::Interpreter::Parse call and call finish()
// after it returned, or repair_after_fault() after a fault. Guards may nest;
// the innermost one counts, and the token watcher is removed when the
// outermost guard for a preprocessor ends. The preprocessor callbacks that
// enter the token cannot be removed; they are added once and do nothing while
// no guard is active.
class OpenBlockGuard {
 public:
  explicit OpenBlockGuard(clang::Interpreter& interpreter);
  ~OpenBlockGuard();
  OpenBlockGuard(const OpenBlockGuard&) = delete;
  OpenBlockGuard& operator=(const OpenBlockGuard&) = delete;

  // Restores the parser after an input that ended in eof. Not for a parse
  // that faulted: Clang's state is undefined then and nothing may be lexed.
  void finish();
  // The same for a parse that faulted, without lexing.
  void repair_after_fault();

  // Called when the diagnostics engine reports an error (see ParseDiagnostics).
  static void error_reported(clang::Preprocessor& preprocessor);

 private:
  friend class OpenBlockCallbacks;

  static OpenBlockGuard* active_for(const clang::Preprocessor& preprocessor);
  void end_of_input(clang::FileID input);
  bool parser_inside_block() const;

  clang::Preprocessor& preprocessor_;
  clang::Sema& sema_;
  OpenBlockGuard* previous_;
  bool owns_watcher_;
  void raise_error_limit();
  void restore_error_limit();

  OpenBlockCallbacks* callbacks_;
  bool input_ended_ = false;
  bool needs_finish_ = false;    // the parser was given eof
  bool entered_stream_ = false;  // ... by a token stream of this parse
  bool limit_raised_ = false;
  unsigned open_ = 0;
  clang::Token* parser_token_ = nullptr;
};

}  // namespace example
