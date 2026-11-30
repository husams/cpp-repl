// Lexer keywords and attributes, themes, preprocessor colours, bracket pairs,
// auto-indent and the %set options that configure the editor.
#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <string>
#include <vector>

#include "cpp_lexer.hpp"
#include "editor_indent.hpp"
#include "editor_input.hpp"
#include "editor_options.hpp"
#include "editor_theme.hpp"
#include "highlight_cpp.hpp"
#include "highlight_repl.hpp"

namespace example {
namespace {

using replxx::Replxx;

// Restores the process-wide editor settings a test changes.
class SettingsGuard {
 public:
  SettingsGuard()
      : theme_(current_theme()), standard_(lexer_standard()), hint_delay_(hint_delay_ms()) {
    set_theme(Theme::Dark);
    set_lexer_standard(23);
  }
  ~SettingsGuard() {
    set_theme(theme_);
    set_lexer_standard(standard_);
    set_hint_delay_ms(hint_delay_);
  }

 private:
  Theme theme_;
  int standard_;
  int hint_delay_;
};

std::vector<Token> tokens_of(const std::string& src) { return lex_cpp(src).tokens; }

TokenKind kind_of_word(const std::string& src, const std::string& word) {
  for (const Token& token : tokens_of(src)) {
    if (src.compare(token.begin, token.end - token.begin, word) == 0) return token.kind;
  }
  ADD_FAILURE() << word << " not found in " << src;
  return TokenKind::Other;
}

Replxx::colors_t colors_of(const std::string& src) {
  Replxx::colors_t colors(src.size(), Replxx::Color::DEFAULT);
  highlight_cpp(src, colors);
  return colors;
}

// ---------------------------------------------------------------- keywords

TEST(HighlightKeywords, Cxx20WordsFollowTheSessionStandard) {
  SettingsGuard guard;
  const std::string src = "concept requires consteval constinit co_await co_return co_yield";
  set_lexer_standard(20);
  for (const char* word :
       {"concept", "requires", "consteval", "constinit", "co_await", "co_return", "co_yield"}) {
    EXPECT_EQ(kind_of_word(src, word), TokenKind::Keyword) << word;
  }
  set_lexer_standard(17);
  for (const char* word :
       {"concept", "requires", "consteval", "constinit", "co_await", "co_return", "co_yield"}) {
    EXPECT_EQ(kind_of_word(src, word), TokenKind::Identifier) << word;
  }
}

TEST(HighlightKeywords, FinalAndOverrideAreKeywordsOnlyWhereTheyAreSpecifiers) {
  SettingsGuard guard;
  EXPECT_EQ(kind_of_word("struct S : B { void f() const override; };", "override"),
            TokenKind::Keyword);
  EXPECT_EQ(kind_of_word("struct S : B { void f() noexcept final; };", "final"), TokenKind::Keyword);
  EXPECT_EQ(kind_of_word("struct S : B { void f() & override; };", "override"), TokenKind::Keyword);
  EXPECT_EQ(kind_of_word("class T final {};", "final"), TokenKind::Keyword);
  EXPECT_EQ(kind_of_word("int final = 1;", "final"), TokenKind::Identifier);
  EXPECT_EQ(kind_of_word("auto override = 2;", "override"), TokenKind::Identifier);
  EXPECT_EQ(kind_of_word("x.final = 3;", "final"), TokenKind::Identifier);
  EXPECT_EQ(kind_of_word("final", "final"), TokenKind::Identifier);
}

TEST(HighlightKeywords, ModuleDeclarationsNeedCxx20AndStatementPosition) {
  SettingsGuard guard;
  set_lexer_standard(20);
  EXPECT_EQ(kind_of_word("import <vector>;", "import"), TokenKind::Keyword);
  EXPECT_EQ(kind_of_word("export module m;", "module"), TokenKind::Keyword);
  EXPECT_EQ(kind_of_word("int import = 1;", "import"), TokenKind::Identifier);
  set_lexer_standard(17);
  EXPECT_EQ(kind_of_word("import <vector>;", "import"), TokenKind::Identifier);
}

TEST(HighlightKeywords, CompilerExtensionsAndCharacterTypes) {
  SettingsGuard guard;
  EXPECT_EQ(kind_of_word("__attribute__((unused)) int x;", "__attribute__"), TokenKind::Keyword);
  EXPECT_EQ(kind_of_word("char8_t c;", "char8_t"), TokenKind::Type);
  EXPECT_EQ(kind_of_word("thread_local int t;", "thread_local"), TokenKind::Keyword);
  EXPECT_EQ(kind_of_word("alignas(8) int a;", "alignas"), TokenKind::Keyword);
}

// -------------------------------------------------------------- attributes

TEST(HighlightAttributes, NamesInsideDoubleBracketsAreAttributes) {
  SettingsGuard guard;
  const std::string src = "[[nodiscard]] int f();";
  EXPECT_EQ(kind_of_word(src, "nodiscard"), TokenKind::Attribute);
  const auto tokens = tokens_of(src);
  EXPECT_EQ(tokens[0].kind, TokenKind::Bracket);  // the brackets still pair up
  EXPECT_EQ(tokens[1].kind, TokenKind::Bracket);
  EXPECT_EQ(kind_of_word(src, "f"), TokenKind::Identifier);
  EXPECT_EQ(kind_of_word("[[gnu::always_inline]] void g();", "always_inline"), TokenKind::Attribute);
  EXPECT_EQ(kind_of_word("[[gnu::always_inline]] void g();", "gnu"), TokenKind::Attribute);
}

TEST(HighlightAttributes, ArgumentsAreOrdinaryCode) {
  SettingsGuard guard;
  const std::string src = "[[deprecated(\"old\")]] void f();";
  EXPECT_EQ(kind_of_word(src, "deprecated"), TokenKind::Attribute);
  EXPECT_EQ(kind_of_word(src, "\"old\""), TokenKind::String);
  EXPECT_EQ(kind_of_word("[[assume(x > 0)]];", "x"), TokenKind::Identifier);
}

TEST(HighlightAttributes, NestedSubscriptsAndLambdasAreNotAttributes) {
  SettingsGuard guard;
  for (const std::string src : {"int v = a[[]{ return 0; }()];", "int w = a[[x]{ return 1; }()];"}) {
    for (const Token& token : tokens_of(src)) {
      EXPECT_NE(token.kind, TokenKind::Attribute) << src;
    }
  }
}

TEST(HighlightAttributes, UnfinishedListIsColouredWhileTyping) {
  SettingsGuard guard;
  EXPECT_EQ(kind_of_word("[[nodisc", "nodisc"), TokenKind::Attribute);
  const auto lexed = lex_cpp("[[nodiscard]] int x");
  EXPECT_TRUE(lexed.open_brackets.empty());
}

TEST(HighlightAttributes, RunsOfBracketsDoNotGoQuadratic) {
  SettingsGuard guard;
  const auto start = std::chrono::steady_clock::now();
  const auto lexed = lex_cpp(std::string(200000, '['));
  const auto elapsed = std::chrono::steady_clock::now() - start;
  EXPECT_EQ(lexed.tokens.size(), 200000u);
  EXPECT_LT(std::chrono::duration_cast<std::chrono::seconds>(elapsed).count(), 5);
}

// ---------------------------------------------------------------- literals

TEST(HighlightLiterals, UserDefinedSuffixBelongsToTheLiteral) {
  SettingsGuard guard;
  const auto tokens = tokens_of("auto a = \"x\"s; auto b = 'c'_c; auto c = R\"(r)\"_r;");
  std::vector<std::string> strings;
  const std::string src = "auto a = \"x\"s; auto b = 'c'_c; auto c = R\"(r)\"_r;";
  for (const Token& token : tokens) {
    if (token.kind == TokenKind::String || token.kind == TokenKind::Char) {
      strings.push_back(src.substr(token.begin, token.end - token.begin));
    }
  }
  EXPECT_EQ(strings, (std::vector<std::string>{"\"x\"s", "'c'_c", "R\"(r)\"_r"}));
}

TEST(HighlightLiterals, DigitSeparatorsAndSuffixesAreOneNumber) {
  SettingsGuard guard;
  for (const std::string number : {"1'000'000", "0x1'F", "0b1'01", "5_km", "1.5e-3f"}) {
    const auto tokens = tokens_of("x = " + number + ";");
    ASSERT_EQ(tokens.size(), 4u) << number;
    EXPECT_EQ(tokens[2].kind, TokenKind::Number) << number;
    EXPECT_EQ(tokens[2].end - tokens[2].begin, number.size()) << number;
  }
}

// -------------------------------------------------------------- preprocessor

TEST(HighlightPreprocessor, IncludeDirectiveAndPathAreSeparate) {
  SettingsGuard guard;
  const auto& p = palette();
  const std::string src = "#include <vector>";
  const auto colors = colors_of(src);
  EXPECT_EQ(colors[0], p.preprocessor);
  EXPECT_EQ(colors[7], p.preprocessor);
  EXPECT_EQ(colors[8], Replxx::Color::DEFAULT);  // the blank
  EXPECT_EQ(colors[9], p.preprocessor_path);
  EXPECT_EQ(colors[16], p.preprocessor_path);
  EXPECT_NE(p.preprocessor, p.preprocessor_path);

  const std::string quoted = "#  include \"a b.h\" // note";
  const auto quoted_colors = colors_of(quoted);
  EXPECT_EQ(quoted_colors[0], p.preprocessor);
  EXPECT_EQ(quoted_colors[quoted.find('"')], p.preprocessor_path);
  EXPECT_EQ(quoted_colors[quoted.find("a b") + 1], p.preprocessor_path);
  EXPECT_EQ(quoted_colors[quoted.find("note")], p.comment);
}

TEST(HighlightPreprocessor, MacroNameAndBodyAreColouredApart) {
  SettingsGuard guard;
  const auto& p = palette();
  const std::string src = "#define SQ(x) ((x) * 2) // twice";
  const auto colors = colors_of(src);
  EXPECT_EQ(colors[0], p.preprocessor);
  EXPECT_EQ(colors[src.find("SQ")], p.preprocessor_name);
  EXPECT_EQ(colors[src.find("2")], p.number);
  EXPECT_EQ(colors[src.find("*")], p.op);
  EXPECT_EQ(colors[src.find("twice")], p.comment);
}

TEST(HighlightPreprocessor, ConditionalsColourDefinedAndItsOperand) {
  SettingsGuard guard;
  const auto& p = palette();
  const std::string src = "#if defined(FOO) && BAR > 1";
  const auto colors = colors_of(src);
  EXPECT_EQ(colors[src.find("defined")], p.keyword);
  EXPECT_EQ(colors[src.find("FOO")], p.preprocessor_name);
  EXPECT_EQ(colors[src.find("BAR")], Replxx::Color::DEFAULT);
  EXPECT_EQ(colors[src.find("1")], p.number);
  const std::string ifdef = "#ifdef MACRO_NAME";
  EXPECT_EQ(colors_of(ifdef)[ifdef.find("MACRO")], p.preprocessor_name);
}

TEST(HighlightPreprocessor, FreeFormDirectivesKeepTheDefaultColour) {
  SettingsGuard guard;
  const std::string src = "#pragma once";
  const auto colors = colors_of(src);
  EXPECT_EQ(colors[0], palette().preprocessor);
  EXPECT_EQ(colors[src.find("once")], Replxx::Color::DEFAULT);
}

TEST(HighlightPreprocessor, ContinuedDefinitionKeepsEveryLinePainted) {
  SettingsGuard guard;
  const std::string src = "#define ADD(a, b) \\\n  ((a) + (b))";
  const auto colors = colors_of(src);
  EXPECT_EQ(colors[src.find("ADD")], palette().preprocessor_name);
  EXPECT_EQ(colors[src.find("+")], palette().op);
}

// ------------------------------------------------------------------ themes

std::vector<Replxx::Color> text_colors(const Palette& p) {
  std::vector<Replxx::Color> all = {p.keyword, p.type, p.string, p.escape, p.number, p.comment,
                                    p.op, p.attribute, p.preprocessor, p.preprocessor_path,
                                    p.preprocessor_name, p.bracket[0], p.bracket[1], p.bracket[2],
                                    p.unmatched_bracket, p.matching_bracket, p.sem_type,
                                    p.sem_namespace, p.sem_function, p.sem_method, p.sem_field,
                                    p.sem_parameter, p.sem_enum_constant, p.sem_macro,
                                    p.sem_keyword, p.sem_variable, p.command, p.command_error,
                                    p.path, p.separator, p.class_name, p.hint, p.ghost, p.menu,
                                    p.menu_selected, p.completion_prefix};
  return all;
}

constexpr unsigned kDefaultBit = 1u << 16;
unsigned color_index(Replxx::Color color) { return static_cast<unsigned>(color) & 0xFFu; }
bool is_default(Replxx::Color color) {
  return (static_cast<unsigned>(color) & kDefaultBit) != 0;
}

// WCAG 2.x contrast ratio against white for an xterm 256-colour index.
double contrast_on_white(unsigned index) {
  static const int levels[] = {0, 95, 135, 175, 215, 255};
  int r, g, b;
  if (index >= 232) {
    r = g = b = 8 + 10 * (static_cast<int>(index) - 232);
  } else {
    const int cube = static_cast<int>(index) - 16;
    r = levels[cube / 36];
    g = levels[(cube / 6) % 6];
    b = levels[cube % 6];
  }
  auto linear = [](int channel) {
    const double c = channel / 255.0;
    return c <= 0.03928 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
  };
  const double luminance = 0.2126 * linear(r) + 0.7152 * linear(g) + 0.0722 * linear(b);
  return 1.05 / (luminance + 0.05);
}

TEST(HighlightTheme, LightPaletteUsesOnlyFixedColoursWithAaContrastOnWhite) {
  for (const Replxx::Color color : text_colors(palette_for(Theme::Light))) {
    if (is_default(color)) continue;  // the terminal's own foreground
    ASSERT_GE(color_index(color), 16u) << "16-colour entries depend on the terminal scheme";
    EXPECT_GE(contrast_on_white(color_index(color)), 4.5) << "xterm " << color_index(color);
  }
}

TEST(HighlightTheme, NonePaletteHasNoColourAtAll) {
  const Palette& none = palette_for(Theme::None);
  for (const Replxx::Color color : text_colors(none)) {
    EXPECT_TRUE(is_default(color)) << color_index(color);
  }
  for (const char* sequence : {none.prompt_begin, none.prompt_end, none.out_error, none.out_name,
                               none.out_heading, none.out_warn, none.out_ok, none.out_value,
                               none.out_reset}) {
    EXPECT_STREQ(sequence, "");
  }
}

TEST(HighlightTheme, DarkPaletteKeepsTheHistoricalColours) {
  const Palette& dark = palette_for(Theme::Dark);
  EXPECT_EQ(dark.keyword, Replxx::Color::MAGENTA);
  EXPECT_EQ(dark.type, Replxx::Color::BRIGHTCYAN);
  EXPECT_EQ(dark.string, Replxx::Color::GREEN);
  EXPECT_EQ(dark.number, Replxx::Color::CYAN);
  EXPECT_EQ(dark.comment, Replxx::Color::GRAY);
  EXPECT_EQ(dark.sem_field, Replxx::Color::CYAN);
  EXPECT_EQ(dark.command, Replxx::Color::BRIGHTGREEN);
  EXPECT_EQ(dark.hint, Replxx::Color::GRAY);
  EXPECT_STREQ(dark.prompt_begin, "\033[1;32m");
}

TEST(HighlightTheme, TokenColoursFollowTheActiveTheme) {
  SettingsGuard guard;
  set_theme(Theme::Light);
  EXPECT_EQ(token_color(TokenKind::Keyword), palette_for(Theme::Light).keyword);
  set_theme(Theme::None);
  EXPECT_TRUE(is_default(token_color(TokenKind::Keyword)));
  const auto colors = colors_of("if (x) return \"s\"; // c");
  for (const auto color : colors) EXPECT_TRUE(is_default(color));
  EXPECT_EQ(prompt_text(), "cpp-repl> ");
  set_theme(Theme::Dark);
  EXPECT_EQ(prompt_text(), "\033[1;32mcpp-repl\033[0m> ");
}

TEST(HighlightTheme, EveryThemeHasANameThatParsesBack) {
  for (const Theme theme : {Theme::Dark, Theme::Light, Theme::None}) {
    EXPECT_EQ(parse_theme(theme_name(theme)), theme);
  }
  EXPECT_FALSE(parse_theme("solarized"));
  EXPECT_FALSE(parse_theme(""));
}

TEST(HighlightTheme, ThemeChangesBumpTheGeneration) {
  SettingsGuard guard;
  const auto before = theme_generation();
  set_theme(Theme::Light);
  EXPECT_NE(theme_generation(), before);
}

// ----------------------------------------------------------------- options

TEST(EditorOptions, ThemeAndHintDelayAreSettableLikeTheBooleans) {
  SettingsGuard guard;
  ReplOptions options;
  EXPECT_EQ(option_value_error("theme", "light"), "");
  EXPECT_NE(option_value_error("theme", "blue"), "");
  EXPECT_EQ(option_value_error("hint_delay", "0"), "");
  EXPECT_EQ(option_value_error("hint_delay", "5000"), "");
  EXPECT_NE(option_value_error("hint_delay", "5001"), "");
  EXPECT_NE(option_value_error("hint_delay", "-1"), "");
  EXPECT_NE(option_value_error("hint_delay", "fast"), "");
  EXPECT_NE(option_value_error("hint_delay", ""), "");
  EXPECT_EQ(option_value_error("keep_hints", "false"), "");
  EXPECT_NE(option_value_error("keep_hints", "dark"), "");

  EXPECT_TRUE(set_option_text(options, "theme", "light"));
  EXPECT_EQ(get_option_text(options, "theme"), "light");
  EXPECT_EQ(current_theme(), Theme::Light);
  EXPECT_TRUE(set_option_text(options, "hint_delay", "250"));
  EXPECT_EQ(get_option_text(options, "hint_delay"), "250");
  EXPECT_EQ(hint_delay_ms(), 250);
  EXPECT_TRUE(set_option_text(options, "print_values", "false"));
  EXPECT_EQ(get_option_text(options, "print_values"), "false");
  EXPECT_FALSE(options.print_values);

  EXPECT_FALSE(set_option_text(options, "theme", "blue"));
  EXPECT_EQ(current_theme(), Theme::Light);
  EXPECT_FALSE(get_option_text(options, "no_such_option"));
}

TEST(EditorOptions, ValueCandidatesDependOnTheOption) {
  EXPECT_EQ(option_value_candidates("theme"), (std::vector<std::string>{"dark", "light", "none"}));
  EXPECT_EQ(option_value_candidates("keep_hints"), (std::vector<std::string>{"true", "false"}));
  EXPECT_TRUE(option_value_candidates("hint_delay").empty());
}

// ---------------------------------------------------------------- brackets

TEST(MatchingBracket, FindsThePartnerOfTheBracketUnderOrBeforeTheCursor) {
  const std::string src = "f(a[1], {2})";
  const auto under_open = bracket_partner(src, 1);
  ASSERT_TRUE(under_open);
  EXPECT_EQ(under_open->first, 1u);
  EXPECT_EQ(under_open->second, 11u);
  const auto after_close = bracket_partner(src, 12);  // just after the last ')'
  ASSERT_TRUE(after_close);
  EXPECT_EQ(after_close->first, 11u);
  EXPECT_EQ(after_close->second, 1u);
  const auto inner = bracket_partner(src, 3);
  ASSERT_TRUE(inner);
  EXPECT_EQ(inner->second, 5u);
  EXPECT_FALSE(bracket_partner(src, 0));  // before 'f': nothing there
  EXPECT_FALSE(bracket_partner(src, 7));  // between ',' and '{'
}

TEST(MatchingBracket, IgnoresBracketsInStringsAndComments) {
  const std::string src = "f(\"(\", 1) // )";
  const auto pair = bracket_partner(src, src.find(')') + 1);
  ASSERT_TRUE(pair);
  EXPECT_EQ(pair->second, 1u);
  EXPECT_FALSE(bracket_partner(src, src.find('"') + 1));  // the '(' inside the string
}

TEST(MatchingBracket, UnmatchedBracketsHaveNoPartner) {
  EXPECT_FALSE(bracket_partner("f(1", 1));
  EXPECT_FALSE(bracket_partner("1)", 2));
  EXPECT_FALSE(bracket_partner("(]", 1));
}

TEST(MatchingBracket, PaintsBothEndsAndFollowsTheCodeOfACommand) {
  SettingsGuard guard;
  const std::string src = "x = (1 + 2)";
  Replxx::colors_t colors(src.size(), Replxx::Color::DEFAULT);
  highlight_matching_brackets(src, src.size(), colors);  // after ')'
  EXPECT_EQ(colors[4], palette().matching_bracket);
  EXPECT_EQ(colors[10], palette().matching_bracket);
  EXPECT_EQ(colors[5], Replxx::Color::DEFAULT);

  const std::string command = "%define v cpp`(1)`";
  Replxx::colors_t command_colors(command.size(), Replxx::Color::DEFAULT);
  highlight_matching_brackets(command, command.find('(') + 1, command_colors);
  EXPECT_EQ(command_colors[command.find('(')], palette().matching_bracket);
  EXPECT_EQ(command_colors[command.find(')')], palette().matching_bracket);

  const std::string shell = "%lib ``echo (x)``";
  Replxx::colors_t shell_colors(shell.size(), Replxx::Color::DEFAULT);
  highlight_matching_brackets(shell, shell.find('(') + 1, shell_colors);
  for (const auto color : shell_colors) EXPECT_EQ(color, Replxx::Color::DEFAULT);
}

TEST(MatchingBracket, CursorIsACodePointIndex) {
  SettingsGuard guard;
  const std::string src = "(\"\xc3\xa9\")";  // ("é")
  Replxx::colors_t colors(5, Replxx::Color::DEFAULT);
  highlight_matching_brackets(src, 5, colors);  // after ')'
  EXPECT_EQ(colors[0], palette().matching_bracket);
  EXPECT_EQ(colors[4], palette().matching_bracket);
  EXPECT_EQ(colors[2], Replxx::Color::DEFAULT);
}

// ------------------------------------------------------------------ indent

std::string apply(const std::string& code, std::size_t cursor, const NewlineEdit& edit) {
  std::string updated = code;
  updated.erase(cursor, edit.erase_after);
  updated.insert(cursor, edit.text);
  return updated;
}

TEST(AutoIndent, NewLineInsideABlockIsIndentedByDepth) {
  const std::string code = "int f() {";
  const auto edit = newline_edit(code, code.size());
  ASSERT_TRUE(edit);
  EXPECT_EQ(edit->text, "\n  ");
  EXPECT_EQ(edit->cursor_back, 0u);

  const std::string nested = "int f() {\n  if (1) {";
  const auto inner = newline_edit(nested, nested.size());
  ASSERT_TRUE(inner);
  EXPECT_EQ(inner->text, "\n    ");

  const std::string call = "f(a,";
  EXPECT_EQ(newline_edit(call, call.size())->text, "\n  ");
}

TEST(AutoIndent, ClosingBracketAfterTheCursorDedentsItsLine) {
  const std::string code = "f(a,)";
  const auto edit = newline_edit(code, 4);
  ASSERT_TRUE(edit);
  EXPECT_EQ(edit->text, "\n");
  EXPECT_EQ(apply(code, 4, *edit), "f(a,\n)");
}

TEST(AutoIndent, EnterInsideAnInsertedPairOpensIt) {
  const std::string code = "int f() {}";
  const auto edit = newline_edit(code, 9);
  ASSERT_TRUE(edit);
  EXPECT_EQ(apply(code, 9, *edit), "int f() {\n  \n}");
  EXPECT_EQ(edit->cursor_back, 1u);  // cursor on the indented line, before "\n}"

  const std::string nested = "int f() {\n  if (1) {}\n}";
  const std::size_t at = nested.find("{}") + 1;
  const auto inner = newline_edit(nested, at);
  ASSERT_TRUE(inner);
  EXPECT_EQ(apply(nested, at, *inner), "int f() {\n  if (1) {\n    \n  }\n}");
  EXPECT_EQ(inner->cursor_back, 3u);

  const std::string spaced = "int f() { }";
  const auto blanks = newline_edit(spaced, 9);
  ASSERT_TRUE(blanks);
  EXPECT_EQ(apply(spaced, 9, *blanks), "int f() {\n  \n}");
}

TEST(AutoIndent, WhitespaceStaysUntouchedInsideLiteralsAndOutsideBrackets) {
  EXPECT_FALSE(newline_edit("int x = 1 +", 11));        // no bracket is open
  EXPECT_FALSE(newline_edit("f(\"abc", 6));             // inside a string
  EXPECT_FALSE(newline_edit("f(R\"(raw", 8));           // inside a raw string
  EXPECT_FALSE(newline_edit("f(/* note", 9));           // inside a block comment
  EXPECT_FALSE(newline_edit("#define X(a) \\", 14));    // continued preprocessor line
  EXPECT_TRUE(newline_edit("f(a, // note", 12));        // a line comment ends at the newline
}

TEST(AutoIndent, TypingTheClosingBraceClosesTheOpenedPair) {
  const std::string code = "int f() {\n  return 1;\n}";
  const auto on_code_line = closing_brace_skip(code, code.find("1;") + 2);
  ASSERT_TRUE(on_code_line);
  EXPECT_EQ(on_code_line->erase_begin, on_code_line->erase_end);
  EXPECT_EQ(on_code_line->cursor, code.size());

  const std::string blank = "int f() {\n  return 1;\n  \n}";
  const std::size_t cursor = blank.find("\n  \n") + 3;
  const auto on_blank_line = closing_brace_skip(blank, cursor);
  ASSERT_TRUE(on_blank_line);
  std::string updated = blank;
  updated.erase(on_blank_line->erase_begin, on_blank_line->erase_end - on_blank_line->erase_begin);
  EXPECT_EQ(updated, "int f() {\n  return 1;\n}");
  EXPECT_EQ(on_blank_line->cursor, updated.size());

  EXPECT_FALSE(closing_brace_skip("int f() {}", 9));            // adjacent: the ordinary skip
  EXPECT_FALSE(closing_brace_skip("int f() {\n  x;\n  y;\n}", 12));  // more code before the brace
}

TEST(AutoIndent, ClosingBraceDedentsABlankIndentedLine) {
  EXPECT_EQ(dedent_before_closing_brace("{\n    ", 6), kIndentWidth);
  EXPECT_EQ(dedent_before_closing_brace("{\n ", 3), 1u);
  EXPECT_EQ(dedent_before_closing_brace("{\n  x", 5), 0u);
  EXPECT_EQ(dedent_before_closing_brace("{\n", 2), 0u);
}

TEST(AutoIndent, EnterKeepsEditingWhileOnlyABlocksClosingBraceFollows) {
  const std::string opened = "int f() {\n  \n}";
  EXPECT_TRUE(editor_wants_more_input(opened, 12));
  const std::string body = "int f() {\n  return 1;\n}";
  EXPECT_TRUE(editor_wants_more_input(body, body.find("1;") + 2));
  EXPECT_FALSE(editor_wants_more_input(body, body.size()));
  // Code after the cursor, as in a recalled and edited function, still submits.
  const std::string recalled = "int f() {\n  int a = 1;\n  return a;\n}";
  EXPECT_FALSE(editor_wants_more_input(recalled, recalled.find("1;") + 2));
}

}  // namespace
}  // namespace example
