#include <cerrno>
#include <cstdio>
#include <string>

#include <gtest/gtest.h>
#include <unistd.h>

#include "cpp_interpreter.hpp"

namespace example {
namespace {

class StdoutCapture {
public:
  StdoutCapture() {
    int descriptors[2];
    if (pipe(descriptors) != 0) {
      return;
    }
    read_fd_ = descriptors[0];
    saved_stdout_ = dup(STDOUT_FILENO);
    if (saved_stdout_ < 0 || dup2(descriptors[1], STDOUT_FILENO) < 0) {
      close(descriptors[0]);
      close(descriptors[1]);
      read_fd_ = -1;
      return;
    }
    close(descriptors[1]);
  }

  ~StdoutCapture() { (void)finish(); }

  std::string finish() {
    if (read_fd_ < 0) {
      return {};
    }
    std::fflush(stdout);
    (void)dup2(saved_stdout_, STDOUT_FILENO);
    close(saved_stdout_);
    saved_stdout_ = -1;
    std::string output;
    char buffer[256];
    ssize_t count;
    while ((count = read(read_fd_, buffer, sizeof(buffer))) > 0) {
      output.append(buffer, static_cast<std::size_t>(count));
    }
    close(read_fd_);
    read_fd_ = -1;
    return output;
  }

private:
  int read_fd_ = -1;
  int saved_stdout_ = -1;
};

TEST(ExpressionValuesTest, PrintsTopLevelSemicolonExpressionsOnce) {
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  EXPECT_TRUE(cpp->options().print_values);

  StdoutCapture captured;
  ASSERT_TRUE(cpp->execute("int add(int a, int b) { return a + b; }"));
  ASSERT_TRUE(cpp->execute("add(10, 20);"));
  ASSERT_TRUE(cpp->execute("1 + 2;"));
  ASSERT_TRUE(cpp->execute("1 + 4"));
  ASSERT_TRUE(cpp->execute("#define VALUE_FROM_MACRO 42\nVALUE_FROM_MACRO;"));
  ASSERT_TRUE(cpp->execute("int expression_effects = 0;"));
  ASSERT_TRUE(cpp->execute("++expression_effects;"));
  ASSERT_TRUE(cpp->execute("++expression_effects; ++expression_effects;"));
  const std::string output = captured.finish();
  EXPECT_EQ(output, "(int) 30\n(int) 3\n(int) 5\n(int) 42\n(int) 1\n(int) 3\n");
  EXPECT_EQ(cpp->evaluate("expression_effects"), "(int) 3\n");
}

TEST(ExpressionValuesTest, OmitsValuesForVoidDeclarationsAndControlFlow) {
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->execute("int control_effects = 0; void notify() { ++control_effects; }"));

  StdoutCapture captured;
  ASSERT_TRUE(cpp->execute("notify();"));
  ASSERT_TRUE(cpp->execute("int declared_value = 8;"));
  ASSERT_TRUE(cpp->execute("if (true) { ++control_effects; }"));
  EXPECT_TRUE(captured.finish().empty());
  EXPECT_EQ(cpp->evaluate("control_effects"), "(int) 2\n");
}

TEST(ExpressionValuesTest, SemicolonStreamExpressionsPrintOnlyTheirOwnOutput) {
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->execute("#include <iostream>\n#include <sstream>"));
  ASSERT_TRUE(cpp->execute("std::istringstream stream_input(\"7 8\"); int stream_value = 0;"));
  ASSERT_TRUE(cpp->execute("std::ostringstream stream_output;"));

  StdoutCapture captured;
  ASSERT_TRUE(cpp->execute("std::cout << \"hello\" << std::endl;"));
  ASSERT_TRUE(cpp->execute("stream_input >> stream_value;"));
  ASSERT_TRUE(cpp->execute("stream_output << stream_value;"));
  ASSERT_TRUE(cpp->execute("std::cout.flush();"));
  // The value of the last expression still prints when it is not a stream.
  ASSERT_TRUE(cpp->execute("std::cout << \"sum \" << std::flush; stream_value + 1;"));
  const std::string output = captured.finish();
  EXPECT_EQ(output, "hello\nsum (int) 8\n");
  EXPECT_EQ(cpp->evaluate("stream_output.str() == \"7\""), "(bool) true\n");
}

TEST(ExpressionValuesTest, StreamExpressionWithoutSemicolonStillPrintsTheStream) {
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->execute("#include <iostream>"));

  StdoutCapture captured;
  ASSERT_TRUE(cpp->execute("std::cout << \"hello\" << std::endl"));
  const std::string output = captured.finish();
  EXPECT_EQ(output.rfind("hello\n(std::", 0), 0u) << output;
}

TEST(ExpressionValuesTest, OptionCanSuppressAndRestoreSemicolonValues) {
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;

  StdoutCapture captured;
  cpp->options().print_values = false;
  ASSERT_TRUE(cpp->execute("int suppressed_effects = 0;"));
  ASSERT_TRUE(cpp->execute("++suppressed_effects;"));
  ASSERT_TRUE(cpp->execute("4 * 5;"));
  ASSERT_TRUE(cpp->execute("++suppressed_effects"));
  cpp->options().print_values = true;
  ASSERT_TRUE(cpp->execute("6 * 7;"));
  EXPECT_EQ(captured.finish(), "(int) 42\n");
  EXPECT_EQ(cpp->evaluate("suppressed_effects"), "(int) 2\n");
}

TEST(ExpressionValuesTest, SemicolonClassPrvaluesRunTheirDestructorOnce) {
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->execute("int n = 0; struct P { P() = default; "
                           "P(const P&) = delete; ~P() { ++n; } };"));

  StdoutCapture captured;
  ASSERT_TRUE(cpp->execute("P{};"));
  EXPECT_TRUE(captured.finish().empty());
  EXPECT_EQ(cpp->evaluate("n"), "(int) 1\n");

  ASSERT_TRUE(
      cpp->execute("struct Counted { Counted() = default; Counted(const Counted&) = delete; "
                   "~Counted() { ++n; } }; "
                   "Counted make_counted() { return Counted{}; } "
                   "struct Nested { Counted value; }; "
                   "Nested make_nested() { return Nested{}; }"));
  ASSERT_TRUE(cpp->execute("make_counted();"));
  EXPECT_EQ(cpp->evaluate("n"), "(int) 2\n");
  ASSERT_TRUE(cpp->execute("make_nested();"));
  EXPECT_EQ(cpp->evaluate("n"), "(int) 3\n");
}

TEST(ExpressionValuesTest, ScalarResultsPreserveTemporaryCleanups) {
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->execute("int scalar_cleanup_count = 0; "
                           "struct ScalarCleanup { "
                           "  ScalarCleanup() = default; "
                           "  ScalarCleanup(const ScalarCleanup&) = delete; "
                           "  ~ScalarCleanup() { ++scalar_cleanup_count; } "
                           "  int value() const { return 42; } "
                           "}; "
                           "int consume(const ScalarCleanup& value) { return value.value(); }"));

  StdoutCapture captured;
  ASSERT_TRUE(cpp->execute("ScalarCleanup{}.value();"));
  EXPECT_EQ(cpp->evaluate("scalar_cleanup_count"), "(int) 1\n");
  ASSERT_TRUE(cpp->execute("consume(ScalarCleanup{});"));
  EXPECT_EQ(cpp->evaluate("scalar_cleanup_count"), "(int) 2\n");
  EXPECT_TRUE(captured.finish().empty());
}

TEST(ExpressionValuesTest, ParseRecoveryDoesNotAttemptValueCapture) {
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->execute("int identity(int value) { return value; }"));

  EXPECT_FALSE(cpp->execute("unknown_value;"));
  EXPECT_FALSE(cpp->execute("identity(\"wrong type\");"));

  StdoutCapture captured;
  ASSERT_TRUE(cpp->execute("identity(4);"));
  EXPECT_EQ(captured.finish(), "(int) 4\n");
}

// The closure type of a lambda written in a top-level statement is declared in
// a context Clang's mangler cannot name. Each input below crashed the compiler
// once that type reached a mangled name, here as a template argument.
TEST(ExpressionValuesTest, LambdaPassedToFunctionTemplatePrintsTheCallValue) {
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->execute(
      "template <typename T, typename F> T apply(T value, F func) { return func(value); }"));
  ASSERT_TRUE(cpp->execute("template <typename T, typename F> inline T apply_inline(T value, "
                           "F func) { return func(value); }"));

  StdoutCapture captured;
  ASSERT_TRUE(cpp->execute("apply(5, [](int x) { return x * 2; })"));
  ASSERT_TRUE(cpp->execute("apply(7, [](int x) { return x * 3; });"));
  ASSERT_TRUE(cpp->execute("apply_inline(5, [](int x) { return x + 1; })"));
  ASSERT_TRUE(cpp->execute("apply(1.5, [](double x) { return x * 2; })"));
  // The closure's conversion function is named through the closure type.
  ASSERT_TRUE(cpp->execute("apply(5, +[](int x) { return x - 1; })"));
  EXPECT_EQ(captured.finish(), "(int) 10\n(int) 21\n(int) 6\n(double) 3.0\n(int) 4\n");

  // The session is not degraded: later inputs still compile and run.
  EXPECT_EQ(cpp->evaluate("apply(2, [](int x) { return x * x; })"), "(int) 4\n");
  ASSERT_TRUE(cpp->execute("int after_lambda_calls = apply(3, [](int x) { return x + 4; });"));
  EXPECT_EQ(cpp->evaluate("after_lambda_calls"), "(int) 7\n");
}

TEST(ExpressionValuesTest, LambdasInStatementBlocksReachTemplatesAndCaptureLocals) {
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->execute("template <class F> int call(F f) { return f(3); }"));
  ASSERT_TRUE(cpp->execute("template <class F> constexpr int call_now(F f) { return f(3); }"));
  ASSERT_TRUE(cpp->execute("int out = 0;"));

  ASSERT_TRUE(cpp->execute("{ auto add_one = [](int x) { return x + 1; }; out = call(add_one); }"));
  EXPECT_EQ(cpp->evaluate("out"), "(int) 4\n");
  ASSERT_TRUE(cpp->execute("{ int base = 10; call([&](int x) { return base += x; }); out = base; }"));
  EXPECT_EQ(cpp->evaluate("out"), "(int) 13\n");
  ASSERT_TRUE(cpp->execute("{ int total = 0; auto add = [&](auto x) { total += x; return total; }; "
                           "call(add); call(add); out = total; }"));
  EXPECT_EQ(cpp->evaluate("out"), "(int) 6\n");
  ASSERT_TRUE(cpp->execute("for (int i = 0; i < 3; ++i) out = call([i](int x) { return x * i; });"));
  EXPECT_EQ(cpp->evaluate("out"), "(int) 6\n");

  // A constexpr template is instantiated, and handed to code generation, at
  // its first use: while the outer lambda is still being parsed. The outer
  // lambda captures a block variable after that instantiation.
  ASSERT_TRUE(cpp->execute("{ int base = 5; out = call([&](int x) { "
                           "int inner = call_now([x](int y) { return x + y; }); "
                           "return inner + base; }); }"));
  EXPECT_EQ(cpp->evaluate("out"), "(int) 11\n");
  EXPECT_EQ(cpp->evaluate("call([](int x) { return call_now([x](int y) { return x * y; }); })"),
            "(int) 9\n");
}

TEST(ExpressionValuesTest, LambdaAssignedToStdFunctionInAStatement) {
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->execute("#include <functional>"));
  ASSERT_TRUE(cpp->execute("std::function<int(int)> stored;"));

  cpp->options().print_values = false;
  ASSERT_TRUE(cpp->execute("stored = [](int x) { return x + 1; };"));
  cpp->options().print_values = true;
  EXPECT_EQ(cpp->evaluate("stored(1)"), "(int) 2\n");
}

} // namespace
} // namespace example
