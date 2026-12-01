#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "editor_call.hpp"

namespace example {
namespace {

EditorCall at(std::string_view text, std::string_view needle) {
  const std::size_t cursor = text.find(needle);
  EXPECT_NE(cursor, std::string_view::npos) << needle;
  const auto call = editor_call_at_cursor(text, cursor);
  EXPECT_TRUE(call.has_value()) << text;
  return call.value_or(EditorCall{});
}

TEST(EditorCall, FindsInnermostCallAndActiveArgument) {
  constexpr std::string_view text = "prefix + outer(first, inner(1, 2), last) + suffix";
  const EditorCall inner = at(text, "2");
  EXPECT_EQ(text.substr(inner.open, 1), "(");
  EXPECT_EQ(inner.arguments.size(), 2u);
  EXPECT_EQ(inner.active_argument, 1u);

  const EditorCall outer = at(text, "last");
  EXPECT_EQ(outer.arguments.size(), 3u);
  EXPECT_EQ(outer.active_argument, 2u);
}

TEST(EditorCall, IgnoresCommasAndParenthesesInLiteralsAndComments) {
  constexpr std::string_view text =
      R"call(call("comma, )", 'x', /* , ( */ value // , )
  , other))call";
  const EditorCall call = at(text, "other");
  ASSERT_EQ(call.arguments.size(), 4u);
  EXPECT_EQ(call.active_argument, 3u);
  EXPECT_FALSE(editor_call_at_cursor(text, text.find("comma") + 1).has_value());
  EXPECT_FALSE(editor_call_at_cursor(text, text.find("/*") + 2).has_value());
}

TEST(EditorCall, KeepsTemplateArgumentCommasInsideOneCallArgument) {
  constexpr std::string_view text = "invoke(snippet_template<int, int>(first), "
                                    "std::vector<std::pair<long, short>>{}, last)";
  const EditorCall call = at(text, "last");
  ASSERT_EQ(call.arguments.size(), 3u);
  EXPECT_EQ(call.active_argument, 2u);
  EXPECT_EQ(text.substr(call.arguments[1].begin, call.arguments[1].end - call.arguments[1].begin),
            "std::vector<std::pair<long, short>>{}");
}

TEST(EditorCall, ComparisonCommasStillSplitArguments) {
  constexpr std::string_view text = "call(a < b, c, d)";
  const EditorCall call = at(text, "d");
  ASSERT_EQ(call.arguments.size(), 3u);
  EXPECT_EQ(call.active_argument, 2u);
}

TEST(EditorCall, IgnoresRawStringContents) {
  constexpr std::string_view text = R"(call(R"tag(, ) ignored)tag", value))";
  const EditorCall call = at(text, "value");
  ASSERT_EQ(call.arguments.size(), 2u);
  EXPECT_FALSE(editor_call_at_cursor(text, text.find("ignored")).has_value());
}

TEST(EditorCall, UsesByteOffsetsAndHandlesMidLineCalls) {
  constexpr std::string_view text = "const char* s = \"λ\"; use(α, β); trailing";
  const std::size_t beta = text.find("β");
  const auto call = editor_call_at_cursor(text, beta);
  ASSERT_TRUE(call.has_value());
  ASSERT_EQ(call->arguments.size(), 2u);
  EXPECT_EQ(call->active_argument, 1u);
  EXPECT_EQ(
      text.substr(call->arguments[0].begin, call->arguments[0].end - call->arguments[0].begin),
      "α");
}

TEST(EditorCall, MissingCloserAndWhitespaceProduceUsableSlots) {
  constexpr std::string_view incomplete = "before(); call(  first ,   ";
  const EditorCall call = at(incomplete, "first");
  EXPECT_FALSE(call.has_close);
  EXPECT_EQ(call.close, incomplete.size());
  ASSERT_EQ(call.arguments.size(), 2u);
  EXPECT_EQ(
      incomplete.substr(call.arguments[0].begin, call.arguments[0].end - call.arguments[0].begin),
      "first");
  EXPECT_EQ(call.arguments[1].begin, call.arguments[1].end);

  constexpr std::string_view empty = "call(   )";
  const EditorCall empty_call = at(empty, ")");
  ASSERT_EQ(empty_call.arguments.size(), 1u);
  EXPECT_EQ(empty_call.arguments[0].begin, empty_call.arguments[0].end);
  EXPECT_EQ(empty_call.active_argument, 0u);

  constexpr std::string_view comments_only = "call(/* comment, ( ) */)";
  const auto comment_call = editor_call_at_cursor(comments_only, comments_only.rfind(')'));
  ASSERT_TRUE(comment_call.has_value());
  ASSERT_EQ(comment_call->arguments.size(), 1u);
  EXPECT_EQ(comment_call->arguments[0].begin, comment_call->arguments[0].end);
}

TEST(EditorCall, CursorAfterCommaSelectsNextEmptyArgument) {
  constexpr std::string_view text = "call(first, )";
  const std::size_t cursor = text.find(")");
  const auto call = editor_call_at_cursor(text, cursor);
  ASSERT_TRUE(call.has_value());
  ASSERT_EQ(call->arguments.size(), 2u);
  EXPECT_EQ(call->active_argument, 1u);
}

// The call whose '(' follows `callee`, which the cursor at `needle` must select.
void expect_call_at(std::string_view text, std::string_view callee, std::string_view needle,
                    std::size_t arguments, unsigned active) {
  const std::size_t open = text.find(callee) + callee.size();
  ASSERT_EQ(text[open], '(') << text;
  const std::size_t cursor = text.find(needle);
  ASSERT_NE(cursor, std::string_view::npos) << needle;
  const auto call = editor_call_at_cursor(text, cursor);
  ASSERT_TRUE(call.has_value()) << text;
  EXPECT_EQ(call->open, open) << text << " at " << needle;
  EXPECT_EQ(call->arguments.size(), arguments) << text;
  EXPECT_EQ(call->active_argument, active) << text;
}

TEST(EditorCall, LambdaParameterListIsNotACall) {
  expect_call_at("apply(5, [](int x) { return x; })", "apply", "int x", 2, 1);
  expect_call_at("apply(5, [](int x) { return x; })", "apply", "x)", 2, 1);
  expect_call_at("apply(5, [&](int x) { return x; })", "apply", "int x", 2, 1);
  expect_call_at("apply(5, [=, &y](int x) { return x; })", "apply", "int x", 2, 1);
  expect_call_at("apply(5, [x = 1, &y](int a, int b) { return a; })", "apply", "int b", 2, 1);
  expect_call_at("apply(5, [](int x) mutable -> int { return x; })", "apply", "int x", 2, 1);
  expect_call_at("apply(5, []<typename T>(T x) { return x; })", "apply", "T x", 2, 1);
  expect_call_at("apply(5, []<typename T, typename U>(T x, U y) { return x; })", "apply", "U y",
                 2, 1);
  expect_call_at("int r = apply(5, [](int x) { return x; });", "apply", "int x", 2, 1);
}

TEST(EditorCall, LambdaParameterListWithMissingClosersKeepsTheEnclosingCall) {
  constexpr std::string_view text = "apply(5, [](int x";
  const auto call = editor_call_at_cursor(text, text.size());
  ASSERT_TRUE(call.has_value());
  EXPECT_EQ(call->open, 5u);
  EXPECT_FALSE(call->has_close);
  EXPECT_EQ(call->arguments.size(), 2u);
  EXPECT_EQ(call->active_argument, 1u);

  constexpr std::string_view just_opened = "apply(5, [](";
  const auto opened = editor_call_at_cursor(just_opened, just_opened.size());
  ASSERT_TRUE(opened.has_value());
  EXPECT_EQ(opened->open, 5u);
  EXPECT_EQ(opened->active_argument, 1u);
}

TEST(EditorCall, LambdaParameterListOutsideAnyCallHasNoFrame) {
  for (const std::string_view text :
       {std::string_view("[](int x) { return x; }"),
        std::string_view("auto f = [](int x) { return x; };"),
        std::string_view("auto f = [&](int x) { return x; };"),
        std::string_view("return [](int x) { return x; };"),
        std::string_view("auto f = []<typename T>(T x) { return x; };"),
        std::string_view("x = cond ? [](int x) { return x; } : nullptr;"),
        std::string_view("{ [](int x) { return x; }; }")}) {
    const std::size_t cursor = text.find("(") + 1;
    EXPECT_FALSE(editor_call_at_cursor(text, cursor).has_value()) << text;
  }
}

TEST(EditorCall, CastParenthesesAreNotCalls) {
  expect_call_at("add(1, static_cast<int>(2))", "add", "2", 2, 1);
  expect_call_at("add(1, dynamic_cast<int&>(y))", "add", "y))", 2, 1);
  expect_call_at("add(1, const_cast<int&>(y))", "add", "y", 2, 1);
  expect_call_at("add(1, reinterpret_cast<int>(y))", "add", "y", 2, 1);
  expect_call_at("add(static_cast<int>(2), 3)", "add", "2", 2, 0);
  EXPECT_FALSE(editor_call_at_cursor("static_cast<int>(2)", 17).has_value());
}

TEST(EditorCall, CallsAfterSubscriptsAndTemplateIdsStayCalls) {
  expect_call_at("f(1)", "f", "1", 1, 0);
  expect_call_at("v[0](1)", "v[0]", "1", 1, 0);
  expect_call_at("v[i][j](1, 2)", "v[i][j]", "2", 2, 1);
  expect_call_at("table[a[0]](3)", "table[a[0]]", "3", 1, 0);
  expect_call_at("obj.operator[](3)", "obj.operator[]", "3", 1, 0);
  expect_call_at("x = f(1)[0](2)", "f(1)[0]", "2", 1, 0);
  expect_call_at("f(1)(2)", "f(1)", "2", 1, 0);
  expect_call_at("make<int>(1)", "make<int>", "1", 1, 0);
  expect_call_at("make<int, long>(1, 2)", "make<int, long>", "2", 2, 1);
  expect_call_at("x = a < b > (c)", "a < b > ", "c", 1, 0);
  expect_call_at("[](int x){ return x; }(5)", "[](int x){ return x; }", "5", 1, 0);
  expect_call_at("[&]{ return 1; }()", "[&]{ return 1; }", ")", 1, 0);
}

TEST(EditorCall, LambdaIntroducerNeedsAnOperandFreePosition) {
  // After an operand the bracket is a subscript, so the next parenthesis calls.
  expect_call_at("a[0](1)", "a[0]", "1", 1, 0);
  expect_call_at("a.b[0](1)", "a.b[0]", "1", 1, 0);
  expect_call_at("p->q[2](1)", "p->q[2]", "1", 1, 0);
  expect_call_at("\"s\"[0](1)", "\"s\"[0]", "1", 1, 0);
  expect_call_at("3[a](1)", "3[a]", "1", 1, 0);
  expect_call_at("this[0](1)", "this[0]", "1", 1, 0);
  expect_call_at("f(1)[0](9)", "f(1)[0]", "9", 1, 0);
  expect_call_at("a /* note */ [0](1)", "a /* note */ [0]", "1", 1, 0);
  // After a keyword which takes an expression, or any operator, it is a lambda.
  expect_call_at("g(co_await [](int x) { return x; })", "g", "int x", 1, 0);
  expect_call_at("g(a, throw [](int x) { return x; })", "g", "int x", 2, 1);
  expect_call_at("g(a ? [](int x) { return x; } : b)", "g", "int x", 1, 0);
  expect_call_at("g(a << [](int x) { return x; })", "g", "int x", 1, 0);
}

} // namespace
} // namespace example
