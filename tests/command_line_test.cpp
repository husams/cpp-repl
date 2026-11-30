#include <gtest/gtest.h>

#include <string>
#include <vector>

#include <sstream>

#include "command_line.hpp"
#include "json_batch.hpp"

namespace example {
namespace {

using Words = std::vector<std::string>;

CommandLine parse(const Words& words) { return parse_command_line(words); }

TEST(CommandLine, NoArgumentsStartsTheInteractiveRepl) {
  const CommandLine line = parse({});
  EXPECT_TRUE(line.error.empty());
  EXPECT_FALSE(line.batch());
  EXPECT_TRUE(line.compiler_flags.empty());
  EXPECT_TRUE(line.script.empty());
}

TEST(CommandLine, ExistingInvocationsWithoutASeparatorStillReachTheCompiler) {
  const Words flags = {"-I", "include", "-std=c++20", "-DX=1", "-isystem", "/opt/inc",
                       "-include", "prelude.h", "-x", "c++", "-Wall", "-Ifoo"};
  const CommandLine line = parse(flags);
  EXPECT_TRUE(line.error.empty()) << line.error;
  EXPECT_EQ(line.compiler_flags, flags);
  EXPECT_TRUE(line.script.empty());
  EXPECT_FALSE(line.batch());
}

TEST(CommandLine, TheValueOfAFlagIsNeverTakenForAScript) {
  // A value that ends in .repl is still the flag's value.
  const CommandLine line = parse({"-include", "prelude.repl", "-I", "dir.repl", "run.repl"});
  EXPECT_TRUE(line.error.empty()) << line.error;
  EXPECT_EQ(line.script, "run.repl");
  EXPECT_EQ(line.compiler_flags, (Words{"-include", "prelude.repl", "-I", "dir.repl"}));
  EXPECT_TRUE(line.batch());
}

TEST(CommandLine, OtherSeparateValueFlags) {
  const Words flags = {"-Xclang", "-fno-foo", "-isysroot", "/sdk", "-iquote", "q", "-idirafter", "d",
                       "-imacros", "m.h", "-U", "NAME", "-D", "NAME=2", "-target", "x86_64-linux-gnu"};
  const CommandLine line = parse(flags);
  EXPECT_TRUE(line.error.empty()) << line.error;
  EXPECT_EQ(line.compiler_flags, flags);
}

TEST(CommandLine, ScriptMayComeBeforeOrAfterFlags) {
  for (const Words& words : {Words{"a.repl", "-std=c++20"}, Words{"-std=c++20", "a.repl"}}) {
    const CommandLine line = parse(words);
    EXPECT_EQ(line.script, "a.repl");
    EXPECT_EQ(line.compiler_flags, (Words{"-std=c++20"}));
  }
}

TEST(CommandLine, DoubleDashEndsOptionParsing) {
  const CommandLine line = parse({"a.repl", "--", "-e", "--help", "b.repl"});
  EXPECT_TRUE(line.error.empty());
  EXPECT_EQ(line.script, "a.repl");
  EXPECT_FALSE(line.help);
  EXPECT_TRUE(line.inputs.empty());
  EXPECT_EQ(line.compiler_flags, (Words{"-e", "--help", "b.repl"}));
}

TEST(CommandLine, OwnOptions) {
  EXPECT_TRUE(parse({"--help"}).help);
  EXPECT_TRUE(parse({"-h"}).help);
  EXPECT_TRUE(parse({"--version"}).version);
  EXPECT_TRUE(parse({"--no-startup"}).no_startup);
  EXPECT_TRUE(parse({"--restore"}).restore);
  const CommandLine line = parse({"-e", "int a = 1;", "--eval", "a + 1", "--eval=a + 2", "--interactive"});
  EXPECT_EQ(line.inputs, (Words{"int a = 1;", "a + 1", "a + 2"}));
  EXPECT_TRUE(line.interactive);
  EXPECT_FALSE(line.batch());
  EXPECT_TRUE(parse({"-e", "1"}).batch());
}

TEST(CommandLine, HistorySize) {
  EXPECT_EQ(parse({"--history-size", "50"}).history_size, std::optional<std::size_t>(50));
  EXPECT_EQ(parse({"--history-size=0"}).history_size, std::optional<std::size_t>(0));
  EXPECT_FALSE(parse({"--history-size", "lots"}).error.empty());
  EXPECT_FALSE(parse({"--history-size"}).error.empty());
}

TEST(CommandLine, UsageErrors) {
  EXPECT_EQ(parse({"main.cpp"}).error,
            "unexpected argument: main.cpp (compiler flags start with '-'; a script ends in .repl)");
  EXPECT_NE(parse({"a.repl", "b.repl"}).error.find("only one script"), std::string::npos);
  EXPECT_EQ(parse({"-e"}).error, "missing value for -e");
  EXPECT_EQ(parse({"-I"}).error, "missing value for compiler option: -I");
}

TEST(CommandLine, UnknownCompilerOptionsAreLeftForTheCompilerToReject) {
  const CommandLine line = parse({"--no-such-clang-flag"});
  EXPECT_TRUE(line.error.empty());
  EXPECT_EQ(line.compiler_flags, (Words{"--no-such-clang-flag"}));
}

TEST(CommandLine, TheLongestAmbiguityIsAnUnknownFlagWithASeparateValue) {
  // Clang's table knows the flag, so `-MF out.d` consumes its value. A flag the
  // table does not know cannot be told apart from a switch: `--frob x.repl`
  // makes x.repl a script. Writing it as `--frob=x.repl` or after `--` avoids that.
  const CommandLine line = parse({"--frob", "x.repl"});
  EXPECT_EQ(line.script, "x.repl");
  EXPECT_EQ(line.compiler_flags, (Words{"--frob"}));
  EXPECT_EQ(parse({"-MF", "out.repl"}).compiler_flags, (Words{"-MF", "out.repl"}));
}

TEST(CommandLine, UsageNamesTheDocumentedForm) {
  const std::string usage = command_line_usage();
  EXPECT_EQ(usage.find("Usage: cpp-repl [options] [script.repl] [-- compiler flags]\n"), 0u);
  for (const char* option : {"--help", "--version", "-e", "--no-startup", "--restore",
                             "--history-size", "--interactive"})
    EXPECT_NE(usage.find(option), std::string::npos) << option;
}

TEST(CommandLine, JsonModeIsBatchAndExcludesInteractiveOptions) {
  EXPECT_TRUE(parse({"--json"}).batch());
  EXPECT_TRUE(parse({"--json", "-e", "1"}).json);
  EXPECT_FALSE(parse({"--json", "--interactive"}).error.empty());
  EXPECT_FALSE(parse({"--json", "--restore"}).error.empty());
}

TEST(JsonBatch, EscapesControlCharactersQuotesAndBadUtf8) {
  EXPECT_EQ(json_escape("plain"), "plain");
  EXPECT_EQ(json_escape("a\"b\\c\n\t\r"), "a\\\"b\\\\c\\n\\t\\r");
  EXPECT_EQ(json_escape(std::string("\x01\x1f", 2)), "\\u0001\\u001f");
  EXPECT_EQ(json_escape("caf\xC3\xA9"), "caf\xC3\xA9");        // valid UTF-8 is kept
  EXPECT_EQ(json_escape("a\xFFz"), "a\xEF\xBF\xBDz");           // a stray byte
  EXPECT_EQ(json_escape("\xE2\x82"), "\xEF\xBF\xBD\xEF\xBF\xBD");  // truncated sequence
  EXPECT_EQ(json_escape("\xC0\x80"), "\xEF\xBF\xBD\xEF\xBF\xBD");  // overlong
  EXPECT_EQ(json_escape("\xED\xA0\x80"), "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD");  // surrogate
}

TEST(JsonBatch, SplitsInputsLikeSource) {
  std::istringstream stream("int a = 1;\n\n  \nstruct S {\n  int x;\n};\n%lib\n%mock f() cpp`\nreturn 1;`\n");
  bool incomplete = true;
  const auto inputs = split_inputs(stream, incomplete);
  EXPECT_FALSE(incomplete);
  ASSERT_EQ(inputs.size(), 4u);
  EXPECT_EQ(inputs[0], "int a = 1;");
  EXPECT_EQ(inputs[1], "struct S {\n  int x;\n};");
  EXPECT_EQ(inputs[2], "%lib");
  EXPECT_EQ(inputs[3], "%mock f() cpp`\nreturn 1;`");
  std::istringstream open("int f() {\n");
  EXPECT_EQ(split_inputs(open, incomplete).size(), 1u);
  EXPECT_TRUE(incomplete);
}

}  // namespace
}  // namespace example
