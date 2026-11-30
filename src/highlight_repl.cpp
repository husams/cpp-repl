#include "highlight_repl.hpp"

#include <algorithm>
#include <string_view>

#include "commands.hpp"
#include "editor_input.hpp"
#include "editor_theme.hpp"
#include "highlight_cpp.hpp"

namespace example {

using replxx::Replxx;

namespace {

// Colors a byte range of `input` (replxx indexes by code point).
void paint(const std::string& input, Span span, Replxx::Color color,
           Replxx::colors_t& colors) {
  const std::string_view text(input);
  const std::size_t first = utf8_length(text.substr(0, span.begin));
  const std::size_t last =
      first + utf8_length(text.substr(span.begin, span.end - span.begin));
  for (std::size_t i = first; i < std::min(last, colors.size()); ++i) {
    colors[i] = color;
  }
}

}  // namespace

void highlight_input(const std::string& input, Replxx::colors_t& colors) {
  if (!is_command_line(input)) {
    highlight_cpp(input, colors);
    return;
  }
  const ParsedCommand cmd = parse_command(input);
  const Palette& colors_in_use = palette();
  const Replxx::Color kCommandColor = colors_in_use.command;
  const Replxx::Color kCommandErrorColor = colors_in_use.command_error;
  const Replxx::Color kPathColor = colors_in_use.path;
  const Replxx::Color kSeparatorColor = colors_in_use.separator;
  const Replxx::Color kClassNameColor = colors_in_use.class_name;
  paint(input, {cmd.name_begin, cmd.name_end}, kCommandColor, colors);
  if (cmd.kind == CommandKind::Set && !cmd.option_name.empty()) {
    paint(input, {cmd.arg_begin, cmd.arg_begin + cmd.option_name.size()}, kClassNameColor, colors);
  }
  if (cmd.option_equals) {
    paint(input, *cmd.option_equals, kSeparatorColor, colors);
  }
  if (cmd.option_value) {
    paint(input, cmd.option_value->span, kClassNameColor, colors);
  }
  for (const Operand& shell : cmd.shell_commands)
    paint(input, shell.span, kPathColor, colors);
  for (const Operand& p : cmd.paths) paint(input, p.span, kPathColor, colors);
  for (const Operand& flag : cmd.compile_flags)
    paint(input, flag.span, kClassNameColor, colors);
  for (const Span& s : cmd.separators) paint(input, s, kSeparatorColor, colors);
  if (cmd.class_name) paint(input, cmd.class_name->span, kClassNameColor, colors);
  if (cmd.access_filter) {
    paint(input, cmd.access_filter->span, kClassNameColor, colors);
  }
  if (cmd.parents_filter) {
    paint(input, cmd.parents_filter->span, kClassNameColor, colors);
  }
  if (cmd.symbol) paint(input, cmd.symbol->span, kClassNameColor, colors);
  if (cmd.kind == CommandKind::Shell && cmd.code)
    paint(input, cmd.code->span, kPathColor, colors);
  if (cmd.undefined_symbols) paint(input, *cmd.undefined_symbols, kCommandColor, colors);
  if (cmd.library_regex) paint(input, cmd.library_regex->span, kPathColor, colors);
  if (cmd.name_regex) paint(input, cmd.name_regex->span, kClassNameColor, colors);
  for (const auto* operand : {&cmd.signature, &cmd.caller, &cmd.code}) {
    if (cmd.kind == CommandKind::Shell) break;
    if (!*operand) continue;
    Replxx::colors_t part(utf8_length((*operand)->value), Replxx::Color::DEFAULT);
    highlight_cpp((*operand)->value, part);
    const auto offset = utf8_length(std::string_view(input).substr(0, (*operand)->span.begin));
    for (std::size_t i = 0; i < part.size() && offset + i < colors.size(); ++i)
      colors[offset + i] = part[i];
  }
  if (!cmd.error.empty() && !cmd.incomplete) paint(input, cmd.error_span, kCommandErrorColor, colors);
}

void highlight_matching_brackets(const std::string& input, std::size_t cursor,
                                 Replxx::colors_t& colors) {
  std::string_view code = input;
  std::size_t base = 0;
  if (is_command_line(input)) {
    const ParsedCommand cmd = parse_command(input);
    if (!cmd.code || cmd.kind == CommandKind::Shell) return;
    code = std::string_view(input).substr(cmd.code->span.begin,
                                          cmd.code->span.end - cmd.code->span.begin);
    base = cmd.code->span.begin;
  }
  const std::size_t cursor_byte = utf8_byte_offset(input, cursor);
  if (cursor_byte < base || cursor_byte > base + code.size()) return;
  const auto pair = bracket_partner(code, cursor_byte - base);
  if (!pair) return;
  const Replxx::Color color = palette().matching_bracket;
  for (const std::size_t offset : {pair->first, pair->second}) {
    const std::size_t at = utf8_length(std::string_view(input).substr(0, base + offset));
    if (at < colors.size()) colors[at] = color;
  }
}

}  // namespace example
