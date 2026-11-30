#include "input_preparation.hpp"

#include <gtest/gtest.h>

#include <string>

namespace example {
namespace {

TEST(CompleteTrailingStatement, AddsSemicolonAfterControlStatementBody) {
  EXPECT_EQ(complete_trailing_statement("if (value) value"), "if (value) value;");
  EXPECT_EQ(complete_trailing_statement("while (value) value"), "while (value) value;");
  EXPECT_EQ(complete_trailing_statement("for (int i = 0; i < 1; ++i) (void)value"),
            "for (int i = 0; i < 1; ++i) (void)value;");
  EXPECT_EQ(complete_trailing_statement("for (auto x : xs) x"), "for (auto x : xs) x;");
  EXPECT_EQ(complete_trailing_statement("if constexpr (true) value"),
            "if constexpr (true) value;");
  EXPECT_EQ(complete_trailing_statement("switch (value) value"), "switch (value) value;");
}

TEST(CompleteTrailingStatement, FollowsNestedBodiesAndElse) {
  EXPECT_EQ(complete_trailing_statement("if (a) if (b) c"), "if (a) if (b) c;");
  EXPECT_EQ(complete_trailing_statement("if (a) b; else c"), "if (a) b; else c;");
  EXPECT_EQ(complete_trailing_statement("if (a) b; else if (c) d"), "if (a) b; else if (c) d;");
  EXPECT_EQ(complete_trailing_statement("if (a) { b; } else c"), "if (a) { b; } else c;");
  EXPECT_EQ(complete_trailing_statement("while (a) for (;;) b"), "while (a) for (;;) b;");
  EXPECT_EQ(complete_trailing_statement("do value; while (value)"), "do value; while (value);");
  EXPECT_EQ(complete_trailing_statement("do { value; } while (value)"),
            "do { value; } while (value);");
}

TEST(CompleteTrailingStatement, OnlyTheLastStatementMatters) {
  EXPECT_EQ(complete_trailing_statement("int a = 1; if (a) a"), "int a = 1; if (a) a;");
  EXPECT_EQ(complete_trailing_statement("if (a) { b; } c"), "if (a) { b; } c");
  EXPECT_EQ(complete_trailing_statement("int f() { return 1; } if (x) y"),
            "int f() { return 1; } if (x) y;");
}

TEST(CompleteTrailingStatement, KeepsTrailingCommentsAndWhitespaceAfterTheSemicolon) {
  EXPECT_EQ(complete_trailing_statement("if (a) b // note"), "if (a) b; // note");
  EXPECT_EQ(complete_trailing_statement("if (a) b  \n"), "if (a) b;  \n");
  EXPECT_EQ(complete_trailing_statement("if (a) b /* x */ "), "if (a) b; /* x */ ");
}

TEST(CompleteTrailingStatement, BracedInitializerBodyNeedsASemicolon) {
  EXPECT_EQ(complete_trailing_statement("if (a) v = T{1}"), "if (a) v = T{1};");
}

TEST(CompleteTrailingStatement, LeavesCompleteAndUnrelatedInputAlone) {
  for (const char* input : {
           "if (a) b;", "if (a) { b; }", "while (a) {}", "for (;;) { break; }",
           "if (a) b; else c;", "if (a) { b; } else { c; }", "do { a; } while (b);",
           "x", "x + 1", "int x = 1", "std::vector<int> v{1, 2}", "int f() { return 1; }",
           "struct S { int a; }", "#include <vector>", "", "   ", "// only a comment",
           "auto l = [] { if (a) b; }", "switch (a) { case 1: break; }",
           "try { f(); } catch (...) { }", "class C { void f() { if (a) b; } }",
       }) {
    EXPECT_EQ(complete_trailing_statement(input), input) << input;
  }
}

TEST(CompleteTrailingStatement, LeavesHeadersWithoutABodyAlone) {
  // Appending ';' would turn these into silent empty loops or branches.
  for (const char* input : {"if (a)", "while (a)", "for (;;)", "switch (a)", "else", "do",
                            "if (a) b; else", "if constexpr (a)"}) {
    EXPECT_EQ(complete_trailing_statement(input), input) << input;
  }
}

TEST(CompleteTrailingStatement, LeavesUnbalancedInputAlone) {
  for (const char* input : {"if (a", "if (a) {", "if (a) b)", "if (a) \"unterminated"}) {
    EXPECT_EQ(complete_trailing_statement(input), input) << input;
  }
}

TEST(StatementBlockReturn, FindsReturnInBlocksOfTopLevelStatements) {
  for (const char* input : {
           "for (;;) { return; }", "{ return; }", "if (keep) { keep = 7; return; } keep = 8;",
           "while (a) { if (b) return; }", "while (a) { if (b) { return; } }",
           "do { return; } while (0);", "try { return; } catch (...) {}",
           "try { f(); } catch (...) { return; }", "switch (a) { case 1: return; default: break; }",
           "if (a) { b; } else { return; }", "for (auto x : xs) { return; }",
           "if constexpr (true) { return; }", "{ { return; } }",
           "for (auto f : {1, 2}) { return; }", "int a = 1; { return; }",
       }) {
    EXPECT_TRUE(has_statement_block_return(input)) << input;
  }
}

TEST(StatementBlockReturn, IgnoresReturnInsideFunctionLambdaAndClassBodies) {
  for (const char* input : {
           "int f() { return 1; }", "[] { return 2; }()", "[&](int x) mutable { return x; }",
           "auto g = [](int x) -> int { return x; };", "struct S { int m() { return 1; } };",
           "for (;;) { auto l = [] { return 1; }; }", "{ auto l = [] { return 3; }; }",
           "if (a) { struct L { int g() { return 3; } }; }",
           "void h() { for (;;) { return; } }", "class C { C() : a(1) { return; } int a; };",
           "namespace N { int f() { return 0; } }", "auto v = std::vector<int>{1, 2};",
           "int returned = 1; // return", "const char* s = \"return\";", "x",
           "std::function<int()> k = [] { for (;;) { return 1; } };",
       }) {
    EXPECT_FALSE(has_statement_block_return(input)) << input;
  }
}

TEST(StatementBlockReturn, LeavesThePlainTopLevelReturnToTheLexer) {
  EXPECT_FALSE(has_statement_block_return("return 1;"));
  EXPECT_FALSE(has_statement_block_return("if (x) return;"));
}

TEST(NestingDepthError, AcceptsRealisticInput) {
  EXPECT_EQ(nesting_depth_error(""), "");
  EXPECT_EQ(nesting_depth_error("f(g(h(1)))"), "");
  EXPECT_EQ(nesting_depth_error(std::string(100, '(') + std::string(100, ')')), "");
}

TEST(NestingDepthError, RejectsInputTheParserStackCannotTake) {
  std::string nested;
  for (int i = 0; i < 3000; ++i) nested += "f(";
  EXPECT_NE(nesting_depth_error(nested), "");
  EXPECT_NE(nesting_depth_error(std::string(3000, '{')), "");
  EXPECT_NE(nesting_depth_error(std::string(3000, '[')), "");
}

}  // namespace
}  // namespace example
