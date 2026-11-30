#include "editor_diagnostic.hpp"

#include <algorithm>
#include <string_view>

#include "commands.hpp"
#include "cpp_lexer.hpp"
#include "editor_theme.hpp"

namespace example {

namespace {

struct Tracked {
  std::string text;
  std::vector<EditorDiagnostic> diagnostics;
  std::size_t cursor = std::string::npos;
};

Tracked& tracked() {
  static Tracked state;
  return state;
}

constexpr std::size_t kMaxMessageBytes = 120;

// Where an error recorded for the text before an edit lies in the text after
// it. An error survives an edit that lies entirely before it, or entirely after
// the statement it is in; an edit anywhere in that statement can fix it or change
// it, and the next analysis will say which.
std::optional<EditorDiagnostic> carry(const std::string& before, const std::string& after,
                                      const EditorDiagnostic& error) {
  if (before == after) {
    return error;
  }
  std::size_t prefix = 0;
  while (prefix < before.size() && prefix < after.size() && before[prefix] == after[prefix]) {
    ++prefix;
  }
  std::size_t suffix = 0;
  while (suffix < before.size() - prefix && suffix < after.size() - prefix &&
         before[before.size() - 1 - suffix] == after[after.size() - 1 - suffix]) {
    ++suffix;
  }
  const std::size_t edit_end = before.size() - suffix;
  std::size_t statement_end = before.size();
  for (const auto& token : lex_cpp(before).tokens) {
    if (token.begin >= error.end && before.compare(token.begin, token.end - token.begin, ";") == 0) {
      statement_end = token.end;
      break;
    }
  }
  if (prefix >= statement_end && error.end <= prefix) {
    return error;
  }
  if (error.begin > edit_end) {
    EditorDiagnostic moved = error;
    const auto delta =
        static_cast<std::ptrdiff_t>(after.size()) - static_cast<std::ptrdiff_t>(before.size());
    moved.begin = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(error.begin) + delta);
    moved.end = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(error.end) + delta);
    return moved;
  }
  return std::nullopt;
}

// Parentheses and brackets around the cursor, with the word before the opening
// one: `f(|)` is a call being written, `f` included. Errors starting inside such
// a region belong to something the user is still filling in.
std::vector<std::pair<std::size_t, std::size_t>> regions_being_typed(const std::string& text,
                                                                     std::size_t cursor) {
  const auto tokens = lex_cpp(text).tokens;
  const auto spelled = [&](std::size_t index) {
    return std::string_view(text).substr(tokens[index].begin,
                                         tokens[index].end - tokens[index].begin);
  };
  const auto is_name = [&](std::size_t index) {
    return tokens[index].kind == TokenKind::Identifier || tokens[index].kind == TokenKind::Type ||
           tokens[index].kind == TokenKind::Keyword || spelled(index) == ">";
  };
  // The call's head: `f`, `ns::f`, `obj.f`, `p->f`, `Box<int>::f`.
  const auto region_begin = [&](std::size_t open) {
    if (open == 0 || !is_name(open - 1)) {
      return tokens[open].begin;
    }
    // Steps back over a template argument list to the template's name.
    const auto template_name = [&](std::size_t close) {
      int depth = 0;
      for (std::size_t i = close + 1; i-- > 0;) {
        if (spelled(i) == ">") {
          ++depth;
        } else if (spelled(i) == "<" && --depth == 0) {
          return i > 0 && is_name(i - 1) ? i - 1 : i;
        }
      }
      return close;
    };
    std::size_t head = spelled(open - 1) == ">" ? template_name(open - 1) : open - 1;
    while (head >= 2 && (spelled(head - 1) == "::" || spelled(head - 1) == "." ||
                         spelled(head - 1) == "->") &&
           (is_name(head - 2) || spelled(head - 2) == ")" || spelled(head - 2) == "]")) {
      head = spelled(head - 2) == ">" ? template_name(head - 2) : head - 2;
    }
    return tokens[head].begin;
  };
  std::vector<std::pair<std::size_t, std::size_t>> regions;
  std::vector<std::size_t> open;
  for (std::size_t i = 0; i < tokens.size(); ++i) {
    if (tokens[i].kind != TokenKind::Bracket) {
      continue;
    }
    const char c = text[tokens[i].begin];
    if (c == '(' || c == '[') {
      open.push_back(i);
    } else if ((c == ')' || c == ']') && !open.empty()) {
      const auto opener = open.back();
      open.pop_back();
      if (tokens[opener].begin < cursor && cursor <= tokens[i].begin) {
        regions.emplace_back(region_begin(opener), tokens[i].end);
      }
    }
  }
  for (const auto opener : open) {
    if (tokens[opener].begin < cursor) {
      regions.emplace_back(region_begin(opener), text.size());
    }
  }
  return regions;
}

} // namespace

void note_editor_diagnostics(const std::string& text, std::vector<EditorDiagnostic> diagnostics) {
  auto& state = tracked();
  state.text = text;
  state.diagnostics = std::move(diagnostics);
}

void set_editor_cursor(std::size_t byte_offset) { tracked().cursor = byte_offset; }

std::optional<EditorDiagnostic> editor_diagnostic_for(const std::string& text) {
  const auto& state = tracked();
  if (state.diagnostics.empty()) {
    return std::nullopt;
  }
  const std::size_t cursor = std::min(state.cursor, text.size());
  const auto regions = regions_being_typed(text, cursor);
  for (const auto& recorded : state.diagnostics) {
    const auto error = carry(state.text, text, recorded);
    if (!error || error->end > text.size()) {
      continue;
    }
    if (cursor >= error->begin && cursor <= error->end) {
      continue;
    }
    if (std::any_of(regions.begin(), regions.end(), [&](const auto& region) {
          return error->begin >= region.first && error->begin < region.second;
        })) {
      continue;
    }
    return error;
  }
  return std::nullopt;
}

void apply_editor_diagnostic_style(const std::string& text, replxx::Replxx::colors_t& colors) {
  const auto error = editor_diagnostic_for(text);
  if (!error) {
    return;
  }
  const auto first = utf8_length(std::string_view(text).substr(0, error->begin));
  const auto last = utf8_length(std::string_view(text).substr(0, error->end));
  // The palette's error colour; in the `none` theme that is an underline alone.
  const auto style = replxx::color::underline(palette().command_error);
  for (auto i = first; i < std::min(last, colors.size()); ++i) {
    colors[i] = style;
  }
}

std::string editor_diagnostic_text(const EditorDiagnostic& diagnostic) {
  std::string message = diagnostic.message;
  std::replace(message.begin(), message.end(), '\n', ' ');
  if (message.size() > kMaxMessageBytes) {
    std::size_t cut = kMaxMessageBytes;
    while (cut > 0 && (static_cast<unsigned char>(message[cut]) & 0xC0) == 0x80) {
      --cut;
    }
    message.resize(cut);
    message += "...";
  }
  return "  error: " + message;
}

} // namespace example
