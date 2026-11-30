#include "highlight_cpp.hpp"

#include <algorithm>
#include <cstddef>
#include <string_view>
#include <vector>

#include "editor_theme.hpp"

namespace example {

using replxx::Replxx;

namespace {

bool is_blank(char c) { return c == ' ' || c == '\t'; }

bool is_word_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

// Colors byte ranges of one buffer; replxx indexes colors by code point.
class Painter {
 public:
  Painter(const std::string& input, Replxx::colors_t& colors)
      : colors_(colors), cp_of_byte_(input.size()) {
    std::size_t cp = 0;
    for (std::size_t i = 0; i < input.size(); ++i) {
      if ((static_cast<unsigned char>(input[i]) & 0xC0) != 0x80 && i > 0) ++cp;
      cp_of_byte_[i] = cp;
    }
  }

  void paint(std::size_t begin, std::size_t end, Replxx::Color color) {
    for (std::size_t i = begin; i < end && i < cp_of_byte_.size(); ++i) {
      if (cp_of_byte_[i] < colors_.size()) colors_[cp_of_byte_[i]] = color;
    }
  }

 private:
  Replxx::colors_t& colors_;
  std::vector<std::size_t> cp_of_byte_;
};

// Colors lexed tokens of `text`, which sits at byte `base` of the whole buffer.
// Unmatched brackets are ordinary brackets here: the line is a fragment.
void paint_fragment(Painter& painter, std::string_view text, std::size_t base,
                    const Palette& palette, bool conditional) {
  const auto lexed = lex_cpp(text);
  bool after_defined = false;
  for (const Token& token : lexed.tokens) {
    const std::string_view word = text.substr(token.begin, token.end - token.begin);
    Replxx::Color color = token.kind == TokenKind::UnmatchedBracket
                              ? token_color(TokenKind::Bracket, 0, palette)
                          : token.kind == TokenKind::Preprocessor
                              ? Replxx::Color::DEFAULT
                              : token_color(token.kind, token.depth, palette);
    if (conditional && token.kind == TokenKind::Identifier) {
      if (word == "defined") {
        color = palette.keyword;
        after_defined = true;
      } else if (after_defined) {
        color = palette.preprocessor_name;
        after_defined = false;
      }
    } else if (!(token.kind == TokenKind::Bracket && word == "(")) {
      after_defined = false;
    }
    painter.paint(base + token.begin, base + token.end, color);
  }
}

// One logical preprocessor line: the directive, the include path or the macro
// name, and the rest as ordinary code (macro bodies, #if expressions).
void paint_preprocessor(Painter& painter, std::string_view src, const Token& token,
                        const Palette& palette) {
  const std::string_view line = src.substr(token.begin, token.end - token.begin);
  std::size_t pos = 1;  // after '#'
  while (pos < line.size() && is_blank(line[pos])) ++pos;
  const std::size_t word_begin = pos;
  while (pos < line.size() && is_word_char(line[pos])) ++pos;
  const std::string_view directive = line.substr(word_begin, pos - word_begin);
  painter.paint(token.begin, token.begin + pos, palette.preprocessor);

  std::size_t rest = pos;
  while (rest < line.size() && is_blank(line[rest])) ++rest;

  if (directive == "include" || directive == "include_next" || directive == "import" ||
      directive == "embed") {
    if (rest < line.size() && (line[rest] == '<' || line[rest] == '"')) {
      const char close = line[rest] == '<' ? '>' : '"';
      std::size_t end = line.find(close, rest + 1);
      end = end == std::string_view::npos ? line.size() : end + 1;
      painter.paint(token.begin + rest, token.begin + end, palette.preprocessor_path);
      rest = end;
    }
  } else if (directive == "define" || directive == "undef" || directive == "ifdef" ||
             directive == "ifndef" || directive == "elifdef" || directive == "elifndef") {
    std::size_t end = rest;
    while (end < line.size() && is_word_char(line[end])) ++end;
    painter.paint(token.begin + rest, token.begin + end, palette.preprocessor_name);
    rest = end;
  } else if (directive == "pragma" || directive == "error" || directive == "warning" ||
             directive == "line" || directive == "ident") {
    return;  // free-form text keeps the default color
  }
  paint_fragment(painter, line.substr(rest), token.begin + rest, palette,
                 directive == "if" || directive == "elif");
}

}  // namespace

Replxx::Color token_color(TokenKind kind, int depth, const Palette& palette) {
  switch (kind) {
    case TokenKind::Keyword:
      return palette.keyword;
    case TokenKind::Type:
      return palette.type;
    case TokenKind::String:
    case TokenKind::Char:
      return palette.string;
    case TokenKind::Escape:
      return palette.escape;
    case TokenKind::Number:
      return palette.number;
    case TokenKind::Comment:
      return palette.comment;
    case TokenKind::Preprocessor:
      return palette.preprocessor;
    case TokenKind::Operator:
      return palette.op;
    case TokenKind::Attribute:
      return palette.attribute;
    case TokenKind::Bracket:
      return palette.bracket[static_cast<std::size_t>(depth) % 3];
    case TokenKind::UnmatchedBracket:
      return palette.unmatched_bracket;
    case TokenKind::Identifier:
    case TokenKind::Other:
      break;
  }
  return Replxx::Color::DEFAULT;
}

Replxx::Color token_color(TokenKind kind, int depth) {
  return token_color(kind, depth, palette());
}

void highlight_cpp(const std::string& input, Replxx::colors_t& colors) {
  const Palette& active = palette();
  Painter painter(input, colors);
  for (const Token& t : lex_cpp(input).tokens) {
    if (t.kind == TokenKind::Preprocessor) {
      paint_preprocessor(painter, input, t, active);
    } else {
      painter.paint(t.begin, t.end, token_color(t.kind, t.depth, active));
    }
  }
}

std::optional<BracketPair> bracket_partner(std::string_view src, std::size_t cursor_byte) {
  struct Bracket {
    std::size_t begin;
    std::size_t partner;  // index into `brackets`, or npos
  };
  const auto none = static_cast<std::size_t>(-1);
  std::vector<Bracket> brackets;
  std::vector<std::size_t> open;
  for (const Token& token : lex_cpp(src).tokens) {
    if (token.kind != TokenKind::Bracket) continue;
    const char c = src[token.begin];
    brackets.push_back({token.begin, none});
    if (c == '(' || c == '[' || c == '{') {
      open.push_back(brackets.size() - 1);
    } else if (!open.empty()) {  // the lexer only emits a Bracket closer that matches
      brackets[open.back()].partner = brackets.size() - 1;
      brackets.back().partner = open.back();
      open.pop_back();
    }
  }
  // The bracket under the cursor wins; otherwise the one just before it.
  for (const std::size_t at : {cursor_byte, cursor_byte == 0 ? none : cursor_byte - 1}) {
    if (at == none) continue;
    const auto found = std::find_if(brackets.begin(), brackets.end(),
                                    [at](const Bracket& b) { return b.begin == at; });
    if (found == brackets.end()) continue;
    if (found->partner == none) return std::nullopt;
    return BracketPair{found->begin, brackets[found->partner].begin};
  }
  return std::nullopt;
}

}  // namespace example
