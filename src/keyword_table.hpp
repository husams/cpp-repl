#pragma once

namespace clang {
class IdentifierTable;
class LangOptions;
}  // namespace clang

namespace example {

// Move the keyword properties of an identifier table from one language mode to
// another without replacing its IdentifierInfo objects, which carry the
// session's macro chains and declaration bindings. Only names that are keywords
// in either mode can change, so the cost does not grow with the number of
// identifiers the session has seen. `from` must be the mode the table
// currently reflects.
void change_keywords(clang::IdentifierTable& table, const clang::LangOptions& from,
                     const clang::LangOptions& to);

}  // namespace example
