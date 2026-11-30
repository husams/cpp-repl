#include <gtest/gtest.h>

#include <set>
#include <sstream>
#include <string>

#include "commands.hpp"
#include "help.hpp"
#include "repl_options.hpp"

namespace example {
namespace {

std::string help_text(const std::string& topic, bool* ok = nullptr) {
  std::ostringstream out;
  const bool shown = write_help(out, topic);
  if (ok) *ok = shown;
  return out.str();
}

// Wrapped text compared as words: runs of blanks and newlines become one blank.
std::string flatten(const std::string& text) {
  std::string out;
  for (const char c : text) {
    if (c == '\n' || c == ' ') {
      if (!out.empty() && out.back() != ' ') out += ' ';
    } else {
      out += c;
    }
  }
  return out;
}

std::size_t longest_line(const std::string& text) {
  std::istringstream lines(text);
  std::string line;
  std::size_t longest = 0;
  while (std::getline(lines, line)) longest = std::max(longest, line.size());
  return longest;
}

TEST(Help, OverviewFitsEightyColumnsAndListsEveryCommandOnce) {
  const std::string text = help_text("");
  EXPECT_LE(longest_line(text), 80u);
  for (const CommandInfo& command : command_table()) {
    const std::string row = "  " + std::string(command.name) + " ";
    std::size_t rows = 0;
    for (std::size_t at = text.find(row); at != std::string::npos; at = text.find(row, at + 1))
      ++rows;
    // %info and %syminfo share nothing; each command has exactly one row.
    EXPECT_EQ(rows, 1u) << command.name;
  }
  EXPECT_NE(text.find("\nLibraries\n"), std::string::npos);
  EXPECT_NE(text.find("\nSession\n"), std::string::npos);
  EXPECT_EQ(text.find("\nOther\n"), std::string::npos)
      << "a command without a help group landed in Other; add it to kEntries in help.cpp";
}

TEST(Help, EveryCommandHasGrammarDescriptionAndExample) {
  for (const CommandInfo& command : command_table()) {
    bool ok = false;
    const std::string text = help_text(command.name, &ok);
    EXPECT_TRUE(ok) << command.name;
    const std::string flat = flatten(text);
    EXPECT_EQ(flat.find("usage: " + std::string(command.name) + command.usage), 0u) << command.name;
    EXPECT_NE(flat.find(command.description), std::string::npos) << command.name;
    EXPECT_NE(text.find("example:\n  "), std::string::npos)
        << command.name << " has no example; add it to kEntries in help.cpp";
    EXPECT_LE(longest_line(text), 80u) << command.name;
  }
}

TEST(Help, TheExampleOfACommandParsesWithoutError) {
  // An example that the parser rejects would teach the wrong thing.
  for (const CommandInfo& command : command_table()) {
    const std::string text = help_text(command.name);
    const std::size_t at = text.find("example:\n  ");
    ASSERT_NE(at, std::string::npos) << command.name;
    std::string example = text.substr(at + 11);
    example = example.substr(0, example.find('\n'));
    const ParsedCommand parsed = parse_command(example);
    EXPECT_TRUE(parsed.error.empty()) << example << ": " << parsed.error;
    EXPECT_EQ(parsed.kind, command.kind) << example;
  }
}

TEST(Help, TopicsAcceptTheNameWithOrWithoutPercent) {
  EXPECT_EQ(help_text("lib"), help_text("%lib"));
  EXPECT_EQ(help_text("!").find("usage: ! <shell-command>"), 0u);
}

TEST(Help, SetPageListsTheOptionKeys) {
  const std::string text = help_text("set");
  for (const std::string_view option : repl_option_names)
    EXPECT_NE(text.find(std::string(option)), std::string::npos) << option;
}

TEST(Help, UnknownTopicIsAnErrorWithASuggestion) {
  bool ok = true;
  const std::string text = help_text("hlep", &ok);
  EXPECT_FALSE(ok);
  EXPECT_EQ(text, "error: no help for 'hlep' (did you mean '%help'?)\n");
  EXPECT_EQ(help_text("zzzzzz", &ok), "error: no help for 'zzzzzz' (try %help)\n");
}

TEST(Suggestions, TypoedCommandsGetTheNearestName) {
  EXPECT_EQ(suggest_command("%hlep"), "%help");
  EXPECT_EQ(suggest_command("%libinf"), "%libinfo");
  EXPECT_EQ(suggest_command("%sybmols"), "%symbols");
  EXPECT_EQ(suggest_command("%histroy"), "%history");
  EXPECT_EQ(suggest_command("%quit"), "") << "an exact match needs no suggestion";
  EXPECT_EQ(suggest_command("%exit"), "%quit");
  EXPECT_EQ(suggest_command("%zzzzzz"), "");
  EXPECT_EQ(suggest_command("%"), "");
}

TEST(Suggestions, UnknownCommandMessageKeepsTheOldTextWhenNothingIsClose) {
  EXPECT_EQ(unknown_command_message("%foo"), "unknown command '%foo' (try %help)");
  EXPECT_EQ(unknown_command_message("%hlep"),
            "unknown command '%hlep' (did you mean '%help'? try %help)");
  const ParsedCommand parsed = parse_command("%hlep");
  EXPECT_EQ(parsed.error, "unknown command '%hlep' (did you mean '%help'? try %help)");
}

TEST(Suggestions, UnknownOptionKeysGetTheNearestKey) {
  EXPECT_EQ(unknown_option_message("print_value"),
            "unknown option 'print_value' (did you mean 'print_values'?)");
  EXPECT_EQ(unknown_option_message("keep_hint"),
            "unknown option 'keep_hint' (did you mean 'keep_hints'?)");
  EXPECT_EQ(unknown_option_message("zzz"), "unknown option 'zzz'");
  EXPECT_EQ(parse_command("%set print_value = true").error,
            "unknown option 'print_value' (did you mean 'print_values'?)");
}

TEST(Suggestions, SuggestNameUsesTranspositionsAndUniquePrefixes) {
  const std::vector<std::string> names = {"alpha", "alpine", "beta"};
  EXPECT_EQ(suggest_name("bate", names), "beta");
  EXPECT_EQ(suggest_name("bet", names), "beta");   // unique prefix and one edit
  EXPECT_EQ(suggest_name("alp", names), "") << "ambiguous prefix";
  EXPECT_EQ(suggest_name("alpha", names), "");
}

TEST(Wrap, BreaksAtWordsAndIndentsContinuations) {
  const auto lines = wrap_text("one two three four", 9, 2);
  ASSERT_EQ(lines.size(), 3u);
  EXPECT_EQ(lines[0], "one two");
  EXPECT_EQ(lines[1], "  three");
  EXPECT_EQ(lines[2], "  four");
  const auto long_word = wrap_text("supercalifragilistic x", 5, 0);
  ASSERT_EQ(long_word.size(), 2u);
  EXPECT_EQ(long_word[0], "supercalifragilistic");
}

TEST(Grammar, HistoryUndoSaveAndTimeParse) {
  EXPECT_TRUE(parse_command("%history").error.empty());
  EXPECT_TRUE(parse_command("%history 5").error.empty());
  EXPECT_TRUE(parse_command("%history all").error.empty());
  EXPECT_FALSE(parse_command("%history soon").error.empty());
  EXPECT_FALSE(parse_command("%history 1 2").error.empty());
  EXPECT_TRUE(parse_command("%undo").error.empty());
  EXPECT_TRUE(parse_command("%undo 3").error.empty());
  EXPECT_FALSE(parse_command("%undo all").error.empty());
  EXPECT_TRUE(parse_command("%save out.repl").error.empty());
  EXPECT_TRUE(parse_command("%save out.repl --force").error.empty());
  EXPECT_FALSE(parse_command("%save").error.empty());
  EXPECT_FALSE(parse_command("%save a.repl b.repl").error.empty());
  for (const char* name : {"%reset", "%vars", "%restore-session"}) {
    EXPECT_TRUE(parse_command(name).error.empty()) << name;
    EXPECT_FALSE(parse_command(std::string(name) + " extra").error.empty()) << name;
  }
  const ParsedCommand timed = parse_command("%time int x = f(2);  ");
  EXPECT_TRUE(timed.error.empty());
  ASSERT_TRUE(timed.code);
  EXPECT_EQ(timed.code->value, "int x = f(2);");
  EXPECT_FALSE(parse_command("%time").error.empty());
  EXPECT_TRUE(wants_more_input("%time for (;;) {"));
  EXPECT_FALSE(wants_more_input("%time f();"));
}

}  // namespace
}  // namespace example
