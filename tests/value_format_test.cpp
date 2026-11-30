#include <cerrno>
#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "commands.hpp"
#include "cpp_interpreter.hpp"
#include "editor_options.hpp"
#include "repl_options.hpp"
#include "session_commands.hpp"

namespace example {
namespace {

class StdoutCapture {
public:
  StdoutCapture() {
    int descriptors[2];
    if (pipe(descriptors) != 0) return;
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
    if (read_fd_ < 0) return {};
    std::fflush(stdout);
    (void)dup2(saved_stdout_, STDOUT_FILENO);
    close(saved_stdout_);
    saved_stdout_ = -1;
    std::string output;
    char buffer[256];
    ssize_t count;
    while ((count = read(read_fd_, buffer, sizeof(buffer))) > 0)
      output.append(buffer, static_cast<std::size_t>(count));
    close(read_fd_);
    read_fd_ = -1;
    return output;
  }

private:
  int read_fd_ = -1;
  int saved_stdout_ = -1;
};

class ValueFormatTest : public ::testing::Test {
protected:
  void SetUp() override {
    std::string error;
    cpp_ = CppInterpreter::create({}, error);
    ASSERT_NE(cpp_, nullptr) << error;
  }

  void run(const std::string& code) { ASSERT_TRUE(cpp_->execute(code)) << code; }

  // The printed value of `expression`, without the leading "(type) ".
  std::string value(const std::string& expression) {
    const auto text = cpp_->evaluate(expression);
    EXPECT_TRUE(text.has_value()) << expression;
    if (!text || text->empty() || (*text)[0] != '(') return text.value_or("<error>");
    int nesting = 0;
    for (std::size_t index = 0; index < text->size(); ++index) {
      nesting += (*text)[index] == '(' ? 1 : (*text)[index] == ')' ? -1 : 0;
      if (nesting == 0) return text->substr(index + 2, text->size() - index - 3);
    }
    return *text;
  }

  // The session still works after the expression above.
  void expect_usable() { EXPECT_EQ(cpp_->evaluate("1 + 1"), "(int) 2\n"); }

  std::unique_ptr<CppInterpreter> cpp_;
};

TEST_F(ValueFormatTest, TypesClangCannotCaptureDoNotCrash) {
  run("wchar_t w = L'a'; char16_t c16 = u'b'; char32_t c32 = U'c'; "
      "__int128 big = 1; unsigned __int128 ubig = 2; _Float16 half = 1.5;");
  EXPECT_EQ(value("w"), "97 L'a'");
  EXPECT_EQ(value("c16"), "98 u'b'");
  EXPECT_EQ(value("c32"), "99 U'c'");
  EXPECT_EQ(value("big"), "1");
  EXPECT_EQ(value("ubig"), "2");
  EXPECT_EQ(value("half"), "1.5");
  expect_usable();
  EXPECT_EQ(cpp_->evaluate("w")->substr(0, 9), "(wchar_t)");
}

TEST_F(ValueFormatTest, LargeIntegersAndFloats) {
  run("__int128 neg = (__int128)1 << 127; "
      "unsigned __int128 top = ~(unsigned __int128)0; __float128 quad = 1.5; "
      "_BitInt(24) bits = -5; unsigned _BitInt(100) wide = 7; long double ld = 3.5L;");
  EXPECT_EQ(value("neg"), "-170141183460469231731687303715884105728");
  EXPECT_EQ(value("top"), "340282366920938463463374607431768211455");
  EXPECT_EQ(value("quad"), "1.5");
  EXPECT_EQ(value("bits"), "-5");
  EXPECT_EQ(value("wide"), "7");
  EXPECT_EQ(value("ld"), "3.5");
  expect_usable();
}

TEST_F(ValueFormatTest, PrvaluesOfUncapturableTypes) {
  EXPECT_EQ(value("L'x'"), "120 L'x'");
  EXPECT_EQ(value("(__int128)12"), "12");
  EXPECT_EQ(value("nullptr"), "nullptr");
  expect_usable();
}

TEST_F(ValueFormatTest, SemicolonValuesPrintWithoutCrashing) {
  run("wchar_t wsemi = L'z';");
  StdoutCapture captured;
  ASSERT_TRUE(cpp_->execute("wsemi;"));
  ASSERT_TRUE(cpp_->execute("wsemi"));
  EXPECT_EQ(captured.finish(), "(wchar_t) 122 L'z'\n(wchar_t) 122 L'z'\n");
  cpp_->options().print_values = false;
  StdoutCapture muted;
  ASSERT_TRUE(cpp_->execute("wsemi"));
  EXPECT_TRUE(muted.finish().empty());
  expect_usable();
}

TEST_F(ValueFormatTest, EnumsPrintTheirEnumerators) {
  run("enum Color { Red, Green } col = Green; enum class Mode : short { Off = 1, On = 2 } "
      "mode = Mode::On; enum class Wide : wchar_t { A = 1 } wide = Wide::A;");
  EXPECT_EQ(value("col"), "Green");
  EXPECT_EQ(value("mode"), "Mode::On");
  EXPECT_EQ(value("wide"), "Wide::A");
  EXPECT_EQ(value("(Color)7"), "(Color)7");
  run("#include <cstddef>\nstd::byte b{5};");
  EXPECT_EQ(value("b"), "0x05");
  expect_usable();
}

TEST_F(ValueFormatTest, PointersAndMembers) {
  run("struct S { int a; int b; }; int S::* mp = &S::b; int n = 1; int* p = &n; int* np = nullptr;"
      " const char* text = \"hi\"; const char* bad = (const char*)8;");
  EXPECT_EQ(value("mp"), "&S::b");
  EXPECT_EQ(value("np"), "nullptr");
  EXPECT_EQ(value("text"), "\"hi\"");
  EXPECT_EQ(value("bad"), "0x8");
  EXPECT_EQ(value("p").substr(0, 2), "0x");
  expect_usable();
}

TEST_F(ValueFormatTest, ArraysPrintTheirElements) {
  run("int arr[3] = {1, 2, 3}; int grid[2][2] = {{1, 2}, {3, 4}}; char word[6] = \"hello\";"
      " int none[0]; struct P { int x; int y; }; P pts[2] = {{1, 2}, {3, 4}}; wchar_t wide[4] = L\"abc\";");
  EXPECT_EQ(value("arr"), "{1, 2, 3}");
  EXPECT_EQ(value("grid"), "{{1, 2}, {3, 4}}");
  EXPECT_EQ(value("word"), "\"hello\"");
  EXPECT_EQ(value("none"), "{}");
  EXPECT_EQ(value("pts"), "{{x = 1, y = 2}, {x = 3, y = 4}}");
  EXPECT_EQ(value("wide"), "L\"abc\"");
  EXPECT_EQ(value("\"lit\""), "\"lit\"");
  EXPECT_EQ(cpp_->evaluate("arr"), "(int[3]) {1, 2, 3}\n");
  expect_usable();
}

TEST_F(ValueFormatTest, ArraysAreBounded) {
  run("int big[100000] = {1, 2, 3}; char text[100000];");
  const auto printed = value("big");
  EXPECT_NE(printed.find("{1, 2, 3, 0, "), std::string::npos) << printed;
  EXPECT_NE(printed.find(", … +99900 more}"), std::string::npos) << printed;
  EXPECT_LT(printed.size(), 1000u);
  EXPECT_EQ(value("text"), "\"\"");
  expect_usable();
}

TEST_F(ValueFormatTest, StructsPrintFieldByField) {
  run("struct B { int b = 1; }; struct D : B { int d = 2; double f = 2.5; };"
      " struct In { int q; }; struct Out { In i; int z; const char* s; };"
      " union U { int i; float f; }; class Hidden { int secret = 7; public: int open = 1; };"
      " struct Bits { int lo : 3; unsigned hi : 5; };"
      " D dd; Out out{{1}, 2, \"s\"}; U u{1}; Hidden hid; Bits bits{-2, 17};");
  EXPECT_EQ(value("dd"), "{<B> = {b = 1}, d = 2, f = 2.5}");
  EXPECT_EQ(value("out"), "{i = {q = 1}, z = 2, s = \"s\"}");
  EXPECT_EQ(value("u"), "{i = 1, f = 1.40129846e-45}");
  EXPECT_EQ(value("hid"), "{secret = 7, open = 1}");
  EXPECT_EQ(value("bits"), "{lo = -2, hi = 17}");
  EXPECT_EQ(value("D{}"), "{<B> = {b = 1}, d = 2, f = 2.5}");
  expect_usable();
}

TEST_F(ValueFormatTest, NestingIsBoundedByDepth) {
  run("struct L3 { int z = 1; }; struct L2 { L3 c; }; struct L1 { L2 b; }; struct L0 { L1 a; } l0;");
  EXPECT_EQ(value("l0"), "{a = {b = {c = {...}}}}");
  cpp_->options().print_depth = 5;
  EXPECT_EQ(value("l0"), "{a = {b = {c = {z = 1}}}}");
  cpp_->options().print_depth = 1;
  EXPECT_EQ(value("l0"), "{a = {...}}");
}

TEST_F(ValueFormatTest, ElementLimitIsAnOption) {
  run("int five[5] = {1, 2, 3, 4, 5};");
  cpp_->options().print_elements = 2;
  EXPECT_EQ(value("five"), "{1, 2, … +3 more}");
  cpp_->options().print_elements = 5;
  EXPECT_EQ(value("five"), "{1, 2, 3, 4, 5}");
}

TEST_F(ValueFormatTest, StringsAndViews) {
  run("#include <string>\n#include <string_view>\n"
      "std::string s = \"hello \\\"w\\\"\\n\"; std::string_view view = \"view\";"
      " std::wstring wide = L\"wide\"; std::string empty;");
  EXPECT_EQ(value("s"), "\"hello \\\"w\\\"\\n\"");
  EXPECT_EQ(value("view"), "\"view\"");
  EXPECT_EQ(value("wide"), "L\"wide\"");
  EXPECT_EQ(value("empty"), "\"\"");
  EXPECT_EQ(value("std::string(\"tmp\") + \"!\""), "\"tmp!\"");
  EXPECT_NE(cpp_->evaluate("s")->find("basic_string"), std::string::npos);
  expect_usable();
}

TEST_F(ValueFormatTest, SequenceContainers) {
  run("#include <vector>\n#include <array>\n#include <deque>\n#include <list>\n"
      "#include <forward_list>\n#include <string>\n"
      "std::vector<int> v{1, 2, 3}; std::vector<int> none; std::vector<bool> flags{true, false};"
      " std::vector<std::vector<int>> grid{{1, 2}, {3}, {}}; std::vector<std::string> words{\"a\", \"bb\"};"
      " std::array<int, 3> arr{1, 2, 3}; std::deque<int> dq{1, 2}; std::list<int> ls{1, 2};"
      " std::forward_list<int> fl{1, 2};");
  EXPECT_EQ(value("v"), "{1, 2, 3}");
  EXPECT_EQ(value("none"), "{}");
  EXPECT_EQ(value("flags"), "{true, false}");
  EXPECT_EQ(value("grid"), "{{1, 2}, {3}, {}}");
  EXPECT_EQ(value("words"), "{\"a\", \"bb\"}");
  EXPECT_EQ(value("arr"), "{1, 2, 3}");
  EXPECT_EQ(value("dq"), "{1, 2}");
  EXPECT_EQ(value("ls"), "{1, 2}");
  EXPECT_EQ(value("fl"), "{1, 2}");
  EXPECT_EQ(cpp_->evaluate("v"), "(std::vector<int>) {1, 2, 3}\n");
  expect_usable();
}

TEST_F(ValueFormatTest, AssociativeContainers) {
  run("#include <map>\n#include <set>\n#include <unordered_map>\n#include <unordered_set>\n"
      "#include <string>\n"
      "std::map<std::string, int> m{{\"a\", 1}, {\"b\", 2}}; std::set<int> st{3, 1, 2};"
      " std::unordered_map<int, int> um{{1, 2}}; std::unordered_set<int> us{5};"
      " std::multimap<int, int> mm{{1, 2}, {1, 3}};");
  EXPECT_EQ(value("m"), "{\"a\": 1, \"b\": 2}");
  EXPECT_EQ(value("st"), "{1, 2, 3}");
  EXPECT_EQ(value("um"), "{1: 2}");
  EXPECT_EQ(value("us"), "{5}");
  EXPECT_EQ(value("mm"), "{1: 2, 1: 3}");
  expect_usable();
}

TEST_F(ValueFormatTest, VocabularyTypes) {
  run("#include <utility>\n#include <tuple>\n#include <optional>\n#include <variant>\n"
      "#include <memory>\n#include <string>\n#include <bitset>\n#include <complex>\n"
      "std::pair<int, double> p{1, 2.5}; std::tuple<int, std::string> t{1, \"x\"};"
      " std::optional<int> some = 5; std::optional<int> none;"
      " std::variant<int, std::string> var = std::string(\"s\"); std::variant<std::monostate, int> mono;"
      " auto up = std::make_unique<int>(5); std::shared_ptr<int> empty;"
      " std::bitset<8> bits(5); std::complex<double> z(1, 2);");
  EXPECT_EQ(value("p"), "(1, 2.5)");
  EXPECT_EQ(value("t"), "(1, \"x\")");
  EXPECT_EQ(value("some"), "optional(5)");
  EXPECT_EQ(value("none"), "nullopt");
  EXPECT_EQ(value("var"), "variant#1(\"s\")");
  EXPECT_EQ(value("mono"), "variant#0(monostate)");
  EXPECT_EQ(value("empty"), "shared_ptr(nullptr, use_count=0)");
  EXPECT_EQ(value("bits"), "00000101");
  EXPECT_EQ(value("z"), "1.0 + 2.0i");
  const auto owned = value("up");
  EXPECT_EQ(owned.substr(0, 11), "unique_ptr(");
  EXPECT_NE(owned.find(" -> 5)"), std::string::npos) << owned;
  expect_usable();
}

TEST_F(ValueFormatTest, UserTypesInsideContainersAndBack) {
  run("#include <vector>\n#include <map>\n#include <string>\n"
      "struct P { int x; double y; }; std::vector<P> pts{{1, 2.5}, {3, 4.5}};"
      " struct Q { std::string name; std::vector<int> data; int n; } q{\"nm\", {1, 2}, 3};"
      " struct R { int a; }; std::map<int, R> mr{{1, {2}}};");
  EXPECT_EQ(value("pts"), "{{x = 1, y = 2.5}, {x = 3, y = 4.5}}");
  EXPECT_EQ(value("q"), "{name = \"nm\", data = {1, 2}, n = 3}");
  EXPECT_EQ(value("mr"), "{1: {a = 2}}");
  expect_usable();
}

TEST_F(ValueFormatTest, ContainersAreBounded) {
  run("#include <vector>\n#include <map>\nstd::vector<int> big(250, 7); std::vector<std::vector<int>> deep{{{1}}};"
      " std::map<int, int> many; ");
  const auto printed = value("big");
  EXPECT_NE(printed.find(", … +150 more}"), std::string::npos) << printed;
  cpp_->options().print_elements = 1;
  EXPECT_EQ(value("big"), "{7, … +249 more}");
  cpp_->options().print_depth = 1;
  EXPECT_EQ(value("deep"), "{{...}}");
  expect_usable();
}

TEST_F(ValueFormatTest, DamagedContainersDoNotEndTheSession) {
  run("#include <map>\n#include <forward_list>\nstd::map<int, int> m{{1, 2}};"
      " std::forward_list<int> loop{1}; int sink = 0;");
  // Break the tree header so that walking it faults, and make a list cycle.
  run("*(void**)((char*)&m + 24) = (void*)16; *(void**)&loop = (void*)&loop;");
  EXPECT_NE(value("m").find("<fault while printing>"), std::string::npos);
  EXPECT_FALSE(value("loop").empty());
  expect_usable();
  // The map still points at nothing valid; do not run its destructor.
  run("new (&m) std::map<int, int>(); new (&loop) std::forward_list<int>();");
}

TEST_F(ValueFormatTest, RedefinedTypesKeepTheirOwnLayout) {
  run("#include <vector>\nstruct Z { int a; }; Z old_z{1}; std::vector<Z> old_list{{1}, {2}};");
  run("struct Z { int a; int b; }; Z new_z{2, 3}; std::vector<Z> new_list{{4, 5}};");
  EXPECT_EQ(value("old_z"), "{a = 1}");
  EXPECT_EQ(value("new_z"), "{a = 2, b = 3}");
  EXPECT_EQ(value("old_list"), "{{a = 1}, {a = 2}}");
  EXPECT_EQ(value("new_list"), "{{a = 4, b = 5}}");
  expect_usable();
}

TEST_F(ValueFormatTest, UnnamedTypesAndClosuresPrintSomething) {
  run("#include <vector>\nauto closure = [](int a) { return a; };"
      " struct { int a; } anon{3}; std::vector<decltype(anon)> anons(1);");
  EXPECT_EQ(value("closure"), "<lambda>");
  EXPECT_EQ(value("anon"), "{a = 3}");
  EXPECT_FALSE(value("anons").empty());
  expect_usable();
}

TEST_F(ValueFormatTest, VectorAndComplexTypes) {
  run("typedef int v4si __attribute__((vector_size(16))); v4si vec = {1, 2, 3, 4};"
      " _Complex double cz = 1.0 + 2.0i;");
  EXPECT_EQ(value("vec"), "{1, 2, 3, 4}");
  EXPECT_EQ(value("cz"), "1.0 + 2.0i");
  expect_usable();
}

TEST_F(ValueFormatTest, ReferenceAndFunctionExpressions) {
  run("int target = 4; int& ref = target; void nothing() {} int twice(int v) { return 2 * v; }");
  EXPECT_EQ(value("ref"), "4");
  EXPECT_EQ(cpp_->evaluate("nothing()"), "");
  EXPECT_EQ(value("twice(4)"), "8");
  EXPECT_TRUE(cpp_->evaluate("twice").has_value());
  expect_usable();
}

TEST(ValueOptionsTest, NumbersAreValidated) {
  ReplOptions options;
  EXPECT_EQ(options.print_depth, 3u);
  EXPECT_EQ(options.print_elements, 100u);
  EXPECT_TRUE(set_option_text(options, "print_depth", "7"));
  EXPECT_EQ(get_option_text(options, "print_depth"), std::optional<std::string>("7"));
  EXPECT_FALSE(set_option_text(options, "print_depth", "0"));
  EXPECT_FALSE(set_option_text(options, "print_depth", "-1"));
  EXPECT_FALSE(set_option_text(options, "print_depth", "2x"));
  EXPECT_FALSE(set_option_text(options, "print_depth", "9999999"));
  EXPECT_FALSE(set_option_text(options, "print_values", "1"));
  EXPECT_EQ(option_value_error("print_elements", "0"), "expected a number from 1 to 100000");
  EXPECT_TRUE(option_value_candidates("print_depth").empty());
  EXPECT_EQ(options.print_depth, 7u);
  EXPECT_EQ(get_option_text(options, "print_values"), std::optional<std::string>("true"));
  EXPECT_EQ(get_option_text(options, "unknown"), std::nullopt);
}

TEST(ValueOptionsTest, SetCommandChangesTheLimits) {
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  LibraryManager libraries;
  std::ostringstream output;
  EXPECT_TRUE(execute_command(libraries, *cpp, parse_command("$print_depth"), output).ok);
  EXPECT_EQ(output.str(), "print_depth = 3\n");
  output.str("");
  EXPECT_TRUE(
      execute_command(libraries, *cpp, parse_command("%set print_elements = 2"), output).ok);
  EXPECT_EQ(cpp->options().print_elements, 2u);
  EXPECT_EQ(output.str(), "print_elements = 2\n");
  EXPECT_FALSE(parse_command("%set print_elements = many").error.empty());
  EXPECT_FALSE(parse_command("%set print_elements = true").error.empty());
  EXPECT_FALSE(parse_command("%set print_values = 3").error.empty());
  EXPECT_FALSE(parse_command("%set print_depth = 0").error.empty());
  EXPECT_TRUE(parse_command("%set print_depth = 12").error.empty());
  ASSERT_TRUE(cpp->execute("int three[3] = {1, 2, 3};"));
  EXPECT_EQ(cpp->evaluate("three"), "(int[3]) {1, 2, … +1 more}\n");
}

}  // namespace
}  // namespace example
