#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace example {

inline constexpr std::size_t kIndentWidth = 2;

// What Enter does to the buffer when it continues unfinished C++ at `cursor`
// (a byte offset into `code`): text to insert, how many bytes before the end of
// that text the cursor should land, and how many blanks after the cursor to
// drop first.
//
//  - The new line is indented by the number of brackets open at the cursor.
//  - A line that starts with a closing bracket is indented one level less.
//  - Enter between an editor-inserted pair, `{|}`, opens it: the cursor lands on
//    an indented empty line and the `}` moves to a line of its own.
//
// nullopt means "insert a bare newline": the cursor is inside a string, raw
// string, block comment or continued preprocessor line, where whitespace is
// part of the text.
struct NewlineEdit {
  std::string text;
  std::size_t cursor_back = 0;
  std::size_t erase_after = 0;
};
std::optional<NewlineEdit> newline_edit(std::string_view code, std::size_t cursor);

// Typing `}` on an empty indented line that sits above the `}` the editor
// inserted for the block: the keystroke closes that block. The blank line (if
// the cursor is on one) is removed and the cursor moves past the existing `}`.
struct ClosingSkip {
  std::size_t erase_begin = 0;
  std::size_t erase_end = 0;  // erase_begin == erase_end when nothing is removed
  std::size_t cursor = 0;     // offset in the buffer after the erasure
};
std::optional<ClosingSkip> closing_brace_skip(std::string_view code, std::size_t cursor);

// Blanks directly left of the cursor to remove when `}` is typed as the first
// thing on a line, so the brace lines up with its block. Zero otherwise.
std::size_t dedent_before_closing_brace(std::string_view code, std::size_t cursor);

}  // namespace example
