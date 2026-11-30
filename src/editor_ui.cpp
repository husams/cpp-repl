#include "editor_ui.hpp"

#include <algorithm>
#include <string_view>

#include "commands.hpp"
#include "cpp_interpreter.hpp"
#include "cpp_lexer.hpp"
#include "editor_theme.hpp"
#include "editor_diagnostic.hpp"
#include "highlight_repl.hpp"

namespace example {
using replxx::Replxx;

Replxx::Color semantic_color(SemanticKind kind) {
  const Palette& colors = palette();
  switch (kind) {
  case SemanticKind::Type:
    return colors.sem_type;
  case SemanticKind::Namespace:
    return colors.sem_namespace;
  case SemanticKind::Function:
    return colors.sem_function;
  case SemanticKind::Method:
    return colors.sem_method;
  case SemanticKind::Field:
    return colors.sem_field;
  case SemanticKind::Parameter:
    return colors.sem_parameter;
  case SemanticKind::EnumConstant:
    return colors.sem_enum_constant;
  case SemanticKind::Macro:
    return colors.sem_macro;
  case SemanticKind::Keyword:
    return colors.sem_keyword;
  case SemanticKind::Variable:
    return colors.sem_variable;
  }
  return Replxx::Color::DEFAULT;
}

void highlight_editor_input(CppInterpreter& cpp, const std::string& input,
                            Replxx::colors_t& colors) {
  highlight_input(input, colors);
  std::string code = input;
  std::size_t offset = 0;
  if (is_command_line(input)) {
    const auto command = parse_command(input);
    if (!command.code || command.kind == CommandKind::Shell) {
      return; // Shell, paths, regex and commands keep their grammar colors.
    }
    code = command.code->value;
    offset = command.code->span.begin;
  }
  const auto lexical = lex_cpp(code);
  if (std::none_of(lexical.tokens.begin(), lexical.tokens.end(), [](const auto& token) {
        return token.kind == TokenKind::Identifier || token.kind == TokenKind::Type;
      })) {
    return;
  }
  // The worker analyses the text; until it has, only the lexical colors show.
  const auto analysis = cpp.background_semantic_analysis(code);
  if (!analysis) {
    return;
  }
  auto diagnostics = analysis->diagnostics;
  for (auto& diagnostic : diagnostics) {
    diagnostic.begin += offset;
    diagnostic.end += offset;
  }
  note_editor_diagnostics(input, std::move(diagnostics));
  for (const auto& token : analysis->tokens) {
    // Semantic recovery must never paint comments, strings, escapes or brackets.
    const auto found =
        std::lower_bound(lexical.tokens.begin(), lexical.tokens.end(), token.begin,
                         [](const Token& item, std::size_t begin) { return item.begin < begin; });
    if (found == lexical.tokens.end() || found->begin != token.begin || found->end != token.end ||
        (found->kind != TokenKind::Identifier && found->kind != TokenKind::Type)) {
      continue;
    }
    const auto first = utf8_length(std::string_view(input).substr(0, offset + token.begin));
    const auto last = utf8_length(std::string_view(input).substr(0, offset + token.end));
    for (auto i = first; i < std::min(last, colors.size()); ++i) {
      colors[i] = semantic_color(token.kind);
    }
  }
  apply_editor_diagnostic_style(input, colors);
}
} // namespace example
