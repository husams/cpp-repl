#include "editor_indent.hpp"

#include <algorithm>
#include <cctype>

#include "cpp_lexer.hpp"

namespace example {

namespace {

bool is_blank(char c) { return c == ' ' || c == '\t'; }

std::size_t line_start(std::string_view code, std::size_t pos) {
  const auto newline = pos == 0 ? std::string_view::npos : code.rfind('\n', pos - 1);
  return newline == std::string_view::npos ? 0 : newline + 1;
}

bool only_blanks(std::string_view text) {
  return std::all_of(text.begin(), text.end(), is_blank);
}

// Offset of the first non-whitespace character at or after `pos`.
std::size_t skip_whitespace(std::string_view code, std::size_t pos) {
  while (pos < code.size() && std::isspace(static_cast<unsigned char>(code[pos])) != 0) ++pos;
  return pos;
}

bool is_matched_closing_brace(std::string_view code, std::size_t pos) {
  if (pos >= code.size() || code[pos] != '}') return false;
  for (const Token& token : lex_cpp(code).tokens) {
    if (token.begin == pos) return token.kind == TokenKind::Bracket;
  }
  return false;
}

std::string indent_of(std::size_t levels) { return std::string(levels * kIndentWidth, ' '); }

}  // namespace

std::optional<NewlineEdit> newline_edit(std::string_view code, std::size_t cursor) {
  cursor = std::min(cursor, code.size());
  const LexResult lexed = lex_cpp(code.substr(0, cursor));
  if (lexed.unterminated) return std::nullopt;
  const std::size_t depth = lexed.open_brackets.size();
  if (depth == 0) return std::nullopt;  // top level: nothing to indent

  std::size_t blanks = 0;
  while (cursor + blanks < code.size() && is_blank(code[cursor + blanks])) ++blanks;
  const std::size_t next = cursor + blanks;
  const char following = next < code.size() ? code[next] : '\0';
  const bool closes_here = following == ')' || following == ']' || following == '}';

  NewlineEdit edit;
  edit.erase_after = closes_here ? blanks : 0;
  if (following == '}' && lexed.open_brackets.back() == '{') {
    // `{|}`: open the pair.
    const std::string inner = indent_of(depth);
    const std::string outer = indent_of(depth - 1);
    edit.text = "\n" + inner + "\n" + outer;
    edit.cursor_back = 1 + outer.size();
    return edit;
  }
  edit.text = "\n" + indent_of(closes_here ? depth - 1 : depth);
  return edit;
}

std::optional<ClosingSkip> closing_brace_skip(std::string_view code, std::size_t cursor) {
  cursor = std::min(cursor, code.size());
  const std::size_t target = skip_whitespace(code, cursor);
  if (!is_matched_closing_brace(code, target)) return std::nullopt;
  const std::size_t gap_newline = code.substr(cursor, target - cursor).find('\n');
  if (gap_newline == std::string_view::npos) return std::nullopt;  // adjacent: ordinary skip

  ClosingSkip skip;
  skip.cursor = target + 1;
  const std::size_t begin = line_start(code, cursor);
  if (only_blanks(code.substr(begin, cursor - begin)) && begin > 0) {
    skip.erase_begin = begin;
    skip.erase_end = cursor + gap_newline + 1;
    skip.cursor = target + 1 - (skip.erase_end - skip.erase_begin);
  }
  return skip;
}

std::size_t dedent_before_closing_brace(std::string_view code, std::size_t cursor) {
  cursor = std::min(cursor, code.size());
  const std::size_t begin = line_start(code, cursor);
  const std::string_view before = code.substr(begin, cursor - begin);
  if (before.empty() || !only_blanks(before)) return 0;
  return std::min(before.size(), kIndentWidth);
}

}  // namespace example
