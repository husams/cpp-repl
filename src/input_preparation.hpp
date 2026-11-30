#pragma once

#include <string>
#include <string_view>

namespace example {

// Clang's incremental parser crashes (or never returns) on a trailing control
// statement whose last simple statement has no ';': `if (x) y`, `while (x) y`,
// `for (...) y`. Returns `code` with the missing ';' inserted right after the
// last token (a trailing comment stays in place); anything else is returned
// unchanged. Bodies that are blocks, headers without a body yet, and plain
// expressions (whose value the REPL prints) are never touched.
std::string complete_trailing_statement(std::string_view code);

// True if `return` appears in a block that belongs to a top-level statement
// (`{ ... }`, or the body of an if, for, while, switch, do or try). The
// interpreter runs such a statement outside any function: the `return` is
// silently ignored, so `for (;;) { return; }` never ends. A `return` inside a
// lambda, function or class body within the statement is fine. The plain
// top-level `return` that has_top_level_return() finds is not reported here.
bool has_statement_block_return(std::string_view code);

// Empty when the input is acceptable. Otherwise a message for input whose
// brackets nest deeper than the parser's stack can survive.
std::string nesting_depth_error(std::string_view code);

}  // namespace example
