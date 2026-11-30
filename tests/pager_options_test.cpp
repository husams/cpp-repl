#include <cstdlib>
#include <sstream>
#include <string>

#include <gtest/gtest.h>

#include "commands.hpp"
#include "cpp_interpreter.hpp"
#include "editor_options.hpp"
#include "help.hpp"
#include "library_manager.hpp"
#include "pager.hpp"
#include "session_control.hpp"
#include "session_state.hpp"

namespace example {
namespace {

// Sets an environment variable for one test and puts the old value back.
class EnvironmentScope {
 public:
  EnvironmentScope(const char* name, const char* value) : name_(name) {
    if (const char* old = std::getenv(name)) previous_ = old;
    had_ = std::getenv(name) != nullptr;
    if (value != nullptr) ::setenv(name, value, 1);
    else ::unsetenv(name);
  }
  ~EnvironmentScope() {
    if (had_) ::setenv(name_, previous_.c_str(), 1);
    else ::unsetenv(name_);
  }

 private:
  const char* name_;
  std::string previous_;
  bool had_ = false;
};

TEST(PagerOptions, DefaultsAndTextForms) {
  ReplOptions options;
  EXPECT_EQ(get_option_text(options, "pager"), std::optional<std::string>("auto"));
  EXPECT_EQ(get_option_text(options, "history_size"), std::optional<std::string>("1000"));
  EXPECT_TRUE(set_option_text(options, "pager", "off"));
  EXPECT_FALSE(options.pager);
  EXPECT_EQ(get_option_text(options, "pager"), std::optional<std::string>("off"));
  EXPECT_TRUE(set_option_text(options, "pager", "auto"));
  EXPECT_TRUE(options.pager);
  for (const char* value : {"on", "true", "", "Auto"}) {
    EXPECT_FALSE(set_option_text(options, "pager", value)) << value;
    EXPECT_EQ(option_value_error("pager", value), "expected auto or off") << value;
  }
  EXPECT_EQ(option_value_candidates("pager"), (std::vector<std::string>{"auto", "off"}));
  EXPECT_TRUE(option_value_candidates("history_size").empty());
}

TEST(PagerOptions, HistorySizeAcceptsExactlyWhatTheFlagAccepts) {
  ReplOptions options;
  for (const char* value : {"0", "1", "50", "1000", "999999999", "007"}) {
    EXPECT_TRUE(parse_history_size(value).has_value()) << value;
    EXPECT_EQ(option_value_error("history_size", value), "") << value;
  }
  for (const char* value : {"", "-1", "+5", "lots", "1.5", "5 ", "1000000000", "0x10"}) {
    EXPECT_FALSE(parse_history_size(value).has_value()) << value;
    EXPECT_FALSE(option_value_error("history_size", value).empty()) << value;
    EXPECT_FALSE(set_option_text(options, "history_size", value)) << value;
  }
  EXPECT_EQ(options.history_size, 1000u);
  EXPECT_TRUE(set_option_text(options, "history_size", "0"));
  EXPECT_EQ(options.history_size, 0u);
  EXPECT_TRUE(set_option_text(options, "history_size", "250"));
  EXPECT_EQ(get_option_text(options, "history_size"), std::optional<std::string>("250"));
}

TEST(PagerOptions, SetCommandStoresTheOptionsAndAppliesTheHistorySize) {
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  LibraryManager libraries;
  std::size_t applied = 12345;
  session_context().set_history_size = [&applied](std::size_t size) { applied = size; };
  std::ostringstream output;
  EXPECT_TRUE(execute_command(libraries, *cpp, parse_command("%set history_size = 20"), output).ok);
  EXPECT_EQ(output.str(), "history_size = 20\n");
  EXPECT_EQ(cpp->options().history_size, 20u);
  EXPECT_EQ(applied, 20u);
  output.str("");
  EXPECT_TRUE(execute_command(libraries, *cpp, parse_command("$history_size"), output).ok);
  EXPECT_EQ(output.str(), "history_size = 20\n");
  applied = 12345;
  EXPECT_FALSE(parse_command("%set history_size = many").error.empty());
  EXPECT_FALSE(parse_command("%set history_size = -3").error.empty());
  EXPECT_EQ(applied, 12345u) << "a rejected value reaches nothing";
  output.str("");
  EXPECT_TRUE(execute_command(libraries, *cpp, parse_command("%set pager = off"), output).ok);
  EXPECT_FALSE(cpp->options().pager);
  EXPECT_EQ(applied, 12345u) << "other options do not touch the history";
  EXPECT_FALSE(parse_command("%set pager = on").error.empty());
  EXPECT_TRUE(parse_command("%set pager = auto").error.empty());
  session_context().set_history_size = nullptr;
}

TEST(PagerOptions, HelpListsTheOptionsWithin80Columns) {
  std::ostringstream out;
  ASSERT_TRUE(write_help(out, "set"));
  EXPECT_NE(out.str().find("pager"), std::string::npos);
  EXPECT_NE(out.str().find("history_size"), std::string::npos);
  std::istringstream lines(out.str());
  for (std::string line; std::getline(lines, line);) EXPECT_LE(line.size(), 80u) << line;
}

TEST(PagerLayout, ScreenRowsCountWrappedLinesNotEscapes) {
  EXPECT_EQ(screen_rows("", 80), 0u);
  EXPECT_EQ(screen_rows("one\ntwo\n", 80), 2u);
  EXPECT_EQ(screen_rows("no newline", 80), 1u);
  EXPECT_EQ(screen_rows("\n\n", 80), 2u) << "blank lines take a row each";
  EXPECT_EQ(screen_rows(std::string(80, 'x') + "\n", 80), 1u);
  EXPECT_EQ(screen_rows(std::string(81, 'x') + "\n", 80), 2u);
  EXPECT_EQ(screen_rows(std::string(200, 'x') + "\n", 80), 3u);
  EXPECT_EQ(screen_rows("\x1b[0;1;32m" + std::string(80, 'x') + "\x1b[0m\n", 80), 1u);
  EXPECT_EQ(screen_rows("\xc3\xa9\xc3\xa9\xc3\xa9\n", 3), 1u) << "a UTF-8 character is one column";
  EXPECT_EQ(screen_rows("a\tb\n", 8), 2u) << "a tab moves to the next multiple of 8";
}

TEST(PagerLayout, OnlyListingsArePageable) {
  for (const char* line : {"%help", "%class", "%methods S", "%fields S", "%info f", "%syminfo f", "%type f",
                           "%asm f", "%ir f", "%ast f", "%symbols", "%hooks", "%history", "%vars",
                           "%libs", "%libinfo z", "%compile-opts"}) {
    EXPECT_TRUE(is_pageable(parse_command(line).kind)) << line;
  }
  for (const char* line : {"int x = 1;", "%set pager = off", "%add a.cpp", "%lib libz.so", "%source s.repl",
                           "%reload", "%mock int f() cpp`return 1;`", "%time 1", "%edit", "!ls",
                           "%undo", "%reset", "%save s.repl", "%restore-session", "%try 1", "%quit",
                           "%demangle _Z1fv", "%paths", "%clear"}) {
    EXPECT_FALSE(is_pageable(parse_command(line).kind)) << line;
  }
}

TEST(PagerCommand, FollowsPagerAndFallsBackToPlainOutput) {
  {
    EnvironmentScope unset("PAGER", nullptr);
    const auto command = pager_command();
    EXPECT_TRUE(command.empty() || command == "less -FRX") << "less when it is installed";
  }
  {
    EnvironmentScope scope("PAGER", "");
    EXPECT_EQ(pager_command(), "") << "an empty PAGER means no paging";
  }
  {
    EnvironmentScope scope("PAGER", "  ");
    EXPECT_EQ(pager_command(), "");
  }
  {
    EnvironmentScope scope("PAGER", "/nonexistent/dir/pager -x");
    EXPECT_EQ(pager_command(), "") << "a missing program means no paging";
  }
  {
    EnvironmentScope scope("PAGER", "cat -n");
    EXPECT_EQ(pager_command(), "cat -n");
  }
  {
    EnvironmentScope scope("PAGER", "/bin/sh");
    EXPECT_EQ(pager_command(), "/bin/sh");
  }
  {
    EnvironmentScope scope("PAGER", "no-such-program-on-path-xyz");
    EXPECT_EQ(pager_command(), "");
  }
}

TEST(PagerCommand, NothingIsPagedWithoutATerminal) {
  // The test process has no terminal on stdin and stdout.
  EXPECT_FALSE(terminal_size().has_value());
  EXPECT_FALSE(page_if_long(std::string(100000, '\n')));
}

}  // namespace
}  // namespace example
