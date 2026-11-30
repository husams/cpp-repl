#include "input_preparation.hpp"

#include <cstddef>
#include <vector>

#include "cpp_lexer.hpp"

namespace example {
namespace {

constexpr std::size_t kNoMatch = static_cast<std::size_t>(-1);
constexpr int kMaxStatementDepth = 256;

// The input's tokens without comments, with bracket partners resolved.
struct Source {
  std::string_view code;
  std::vector<Token> tokens;
  std::vector<std::size_t> partner;
  bool balanced = true;

  explicit Source(std::string_view text) : code(text) {
    const LexResult lexed = lex_cpp(text);
    balanced = !lexed.unterminated && lexed.open_brackets.empty();
    for (const Token& token : lexed.tokens) {
      if (token.kind == TokenKind::Comment) continue;
      if (token.kind == TokenKind::UnmatchedBracket) balanced = false;
      tokens.push_back(token);
    }
    partner.assign(tokens.size(), kNoMatch);
    std::vector<std::size_t> open;
    for (std::size_t i = 0; i < tokens.size() && balanced; ++i) {
      if (tokens[i].kind != TokenKind::Bracket) continue;
      const char c = code[tokens[i].begin];
      if (c == '(' || c == '[' || c == '{') {
        open.push_back(i);
      } else if (!open.empty()) {
        partner[i] = open.back();
        partner[open.back()] = i;
        open.pop_back();
      } else {
        balanced = false;
      }
    }
    if (!open.empty()) balanced = false;
  }

  std::size_t size() const { return tokens.size(); }
  std::string_view text(std::size_t i) const {
    return code.substr(tokens[i].begin, tokens[i].end - tokens[i].begin);
  }
  bool is(std::size_t i, std::string_view word) const { return i < size() && text(i) == word; }
};

// Where a statement ends. `missing` is set when the statement's last simple
// statement runs to the end of the input without ';'; `control` when that
// statement is the body of an if, while, for, switch, do or else.
struct Extent {
  std::size_t end;
  bool missing = false;
  bool control = false;
};

class StatementScanner {
 public:
  explicit StatementScanner(const Source& source) : source_(source) {}

  Extent statement(std::size_t i, bool in_control, int depth) const {
    const std::size_t n = source_.size();
    if (i >= n) return {n};
    if (depth > kMaxStatementDepth) return {n};
    if (source_.tokens[i].kind == TokenKind::Preprocessor) return {i + 1};
    const std::string_view word = source_.text(i);
    if (source_.tokens[i].kind == TokenKind::Keyword) {
      if (word == "if" || word == "while" || word == "for" || word == "switch")
        return conditional(i, word == "if", depth);
      if (word == "else") return control(statement(i + 1, true, depth + 1));
      if (word == "do") return do_while(i, depth);
    }
    if (word == "{" && source_.tokens[i].kind == TokenKind::Bracket)
      return {source_.partner[i] + 1};
    // A simple statement: up to a ';' outside brackets. Top-level declarations
    // such as a function definition end at their closing brace instead.
    std::size_t j = i;
    while (j < n) {
      if (source_.tokens[j].kind == TokenKind::Bracket) {
        const char c = source_.code[source_.tokens[j].begin];
        if (c == '(' || c == '[' || c == '{') {
          j = source_.partner[j] + 1;
          if (c == '{' && !in_control) return {source_.is(j, ";") ? j + 1 : j};
          continue;
        }
      }
      if (source_.text(j) == ";") return {j + 1};
      ++j;
    }
    return {n, true};
  }

 private:
  static Extent control(Extent extent) {
    extent.control = true;
    return extent;
  }

  // if / while / for / switch: header, body and, for if, an else branch.
  Extent conditional(std::size_t i, bool is_if, int depth) const {
    const std::size_t n = source_.size();
    std::size_t j = i + 1;
    while (j < n && (source_.text(j) == "constexpr" || source_.text(j) == "consteval" ||
                     source_.text(j) == "!"))
      ++j;
    if (source_.is(j, "(") && source_.partner[j] != kNoMatch) {
      j = source_.partner[j] + 1;
    } else if (!(is_if && source_.is(j, "{"))) {
      return {n};  // not a header the REPL can complete
    }
    if (j >= n) return {n};  // no body yet: leave the error to Clang
    Extent body = statement(j, true, depth + 1);
    if (is_if && source_.is(body.end, "else")) return control(statement(body.end + 1, true, depth + 1));
    return control(body);
  }

  // do <statement> while (<condition>)
  Extent do_while(std::size_t i, int depth) const {
    const std::size_t n = source_.size();
    const Extent body = statement(i + 1, true, depth + 1);
    const std::size_t j = body.end;
    if (!source_.is(j, "while") || !source_.is(j + 1, "(") || source_.partner[j + 1] == kNoMatch)
      return {n};
    const std::size_t end = source_.partner[j + 1] + 1;
    if (source_.is(end, ";")) return {end + 1, false, true};
    return {end, end == n, true};
  }

  const Source& source_;
};

}  // namespace

std::string complete_trailing_statement(std::string_view code) {
  const Source source(code);
  if (!source.balanced || source.size() == 0) return std::string(code);
  const StatementScanner scanner(source);
  Extent last;
  for (std::size_t i = 0; i < source.size();) {
    last = scanner.statement(i, false, 0);
    if (last.end <= i) break;
    i = last.end;
  }
  if (!last.missing || !last.control) return std::string(code);
  std::string completed(code);
  completed.insert(source.tokens.back().end, ";");
  return completed;
}

bool has_statement_block_return(std::string_view code) {
  const Source source(code);
  if (!source.balanced) return false;
  enum class Group { Paren, Statement, Other };
  std::vector<Group> groups;
  // For each open parenthesis: does it follow if, for, while, switch or catch?
  std::vector<bool> control_header;
  bool last_close_was_control_header = false;
  for (std::size_t i = 0; i < source.size(); ++i) {
    const Token& token = source.tokens[i];
    const std::string_view word = source.text(i);
    if (token.kind == TokenKind::Keyword && word == "return") {
      if (!groups.empty() && groups.back() == Group::Statement) return true;
      continue;
    }
    if (token.kind != TokenKind::Bracket) continue;
    const bool at_statement_level = groups.empty() || groups.back() == Group::Statement;
    if (word == "(") {
      std::size_t before = i;
      while (before > 0 && (source.text(before - 1) == "constexpr" ||
                            source.text(before - 1) == "consteval" ||
                            source.text(before - 1) == "!"))
        --before;
      const bool control = before > 0 && source.tokens[before - 1].kind == TokenKind::Keyword &&
                           (source.text(before - 1) == "if" || source.text(before - 1) == "for" ||
                            source.text(before - 1) == "while" || source.text(before - 1) == "switch" ||
                            source.text(before - 1) == "catch");
      control_header.push_back(control);
      groups.push_back(Group::Paren);
    } else if (word == "[") {
      control_header.push_back(false);
      groups.push_back(Group::Paren);
    } else if (word == ")" || word == "]") {
      last_close_was_control_header = control_header.back();
      control_header.pop_back();
      groups.pop_back();
    } else if (word == "{") {
      bool statement = false;
      if (at_statement_level) {
        if (i == 0) {
          statement = true;
        } else {
          const Token& previous = source.tokens[i - 1];
          const std::string_view before = source.text(i - 1);
          statement = before == ";" || before == "{" || before == "}" || before == ":" ||
                      (previous.kind == TokenKind::Keyword &&
                       (before == "else" || before == "do" || before == "try")) ||
                      (before == ")" && last_close_was_control_header);
        }
      }
      groups.push_back(statement ? Group::Statement : Group::Other);
    } else {  // "}"
      groups.pop_back();
    }
  }
  return false;
}

std::string nesting_depth_error(std::string_view code) {
  constexpr int kMaxNesting = 512;
  int deepest = 0;
  for (const Token& token : lex_cpp(code).tokens) {
    if (token.kind == TokenKind::Bracket && token.depth + 1 > deepest) deepest = token.depth + 1;
  }
  if (deepest <= kMaxNesting) return "";
  return "input nests brackets " + std::to_string(deepest) +
         " levels deep; the parser's stack cannot take more than " +
         std::to_string(kMaxNesting);
}

}  // namespace example
