// Large-session behaviour: header declarations scale linearly, and hooks still
// reach functions found through the symbol index instead of an AST walk.
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

#include "cpp_interpreter.hpp"

namespace example {
namespace {

struct Scratch {
  std::filesystem::path root = std::filesystem::temp_directory_path() /
                               ("cpp-repl-perf-hooks-" + std::to_string(getpid()) + "-" +
                                std::to_string(counter()++));
  Scratch() { std::filesystem::create_directories(root); }
  ~Scratch() { std::filesystem::remove_all(root); }
  static int& counter() {
    static int value = 0;
    return value;
  }
  void write(const std::string& name, const std::string& text) const {
    std::ofstream(root / name) << text;
  }
};

std::unique_ptr<CppInterpreter> session(const std::vector<std::string>& args = {}) {
  std::string error;
  auto cpp = CppInterpreter::create(args, error);
  EXPECT_NE(cpp, nullptr) << error;
  return cpp;
}

double milliseconds_since(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

TEST(HookSymbolIndexTest, MocksAFunctionDefinedLongBeforeTheHook) {
  auto cpp = session();
  ASSERT_NE(cpp, nullptr);
  std::string error;
  ASSERT_TRUE(cpp->execute("int old_target(int x) { return x + 1; }"));
  ASSERT_TRUE(cpp->execute("int old_caller(int x) { return old_target(x); }"));
  for (int i = 0; i < 300; ++i)
    ASSERT_TRUE(cpp->execute("int pad_" + std::to_string(i) + " = " + std::to_string(i) + ";"));
  EXPECT_EQ(cpp->evaluate("old_caller(1)"), "(int) 2\n");
  ASSERT_TRUE(cpp->set_hook(HookKind::Mock, "int old_target(int x)", "return x + 100;", error))
      << error;
  EXPECT_EQ(cpp->evaluate("old_caller(1)"), "(int) 101\n");
  ASSERT_TRUE(cpp->restore("int old_target(int x)", error)) << error;
  EXPECT_EQ(cpp->evaluate("old_caller(1)"), "(int) 2\n");
}

TEST(HookSymbolIndexTest, HooksFunctionsDeclaredInNonSystemHeaders) {
  Scratch tree;
  tree.write("perf_header.hpp",
             "#pragma once\ninline int header_double(int x) { return x * 2; }\n"
             "int header_declared(int x);\n");
  auto cpp = session({"-I" + tree.root.string()});
  ASSERT_NE(cpp, nullptr);
  std::string error;
  ASSERT_TRUE(cpp->execute("#include \"perf_header.hpp\""));
  ASSERT_TRUE(cpp->execute("int header_def(int x) { return x - 3; }"));
  ASSERT_TRUE(cpp->execute("int header_user(int x) { return header_double(x) + header_def(x); }"));
  for (int i = 0; i < 50; ++i)
    ASSERT_TRUE(cpp->execute("int header_pad_" + std::to_string(i) + " = 0;"));
  EXPECT_EQ(cpp->evaluate("header_user(5)"), "(int) 12\n");
  ASSERT_TRUE(cpp->set_hook(HookKind::Mock, "int header_double(int x)", "return 1000;", error))
      << error;
  EXPECT_EQ(cpp->evaluate("header_user(5)"), "(int) 1002\n");
  ASSERT_TRUE(cpp->restore("", error)) << error;
  EXPECT_EQ(cpp->evaluate("header_user(5)"), "(int) 12\n");
}

TEST(HookSymbolIndexTest, HooksFunctionsOfAddedSourcesAndTheirCallers) {
  Scratch tree;
  tree.write("perf_added.cpp", "int added_value(int x) { return x + 10; }\n");
  auto cpp = session();
  ASSERT_NE(cpp, nullptr);
  std::string error;
  const auto added = cpp->add_source((tree.root / "perf_added.cpp").string());
  ASSERT_TRUE(added.ok) << added.message;
  ASSERT_TRUE(cpp->execute("int added_caller(int x) { return added_value(x) * 2; }"));
  for (int i = 0; i < 40; ++i)
    ASSERT_TRUE(cpp->execute("int added_pad_" + std::to_string(i) + " = 0;"));
  EXPECT_EQ(cpp->evaluate("added_caller(1)"), "(int) 22\n");
  ASSERT_TRUE(cpp->set_hook(HookKind::Mock, "int added_value(int x)", "return 5;", error)) << error;
  EXPECT_EQ(cpp->evaluate("added_caller(1)"), "(int) 10\n");
}

TEST(HookSymbolIndexTest, HooksFollowARedefinedFunction) {
  auto cpp = session();
  ASSERT_NE(cpp, nullptr);
  std::string error;
  ASSERT_TRUE(cpp->execute("int redefined(int x) { return 1; }"));
  ASSERT_TRUE(cpp->execute("int first_caller() { return redefined(0); }"));
  ASSERT_TRUE(cpp->execute("int redefined(int x) { return 2; }"));
  ASSERT_TRUE(cpp->execute("int second_caller() { return redefined(0); }"));
  EXPECT_EQ(cpp->evaluate("redefined(0)"), "(int) 2\n");
  EXPECT_EQ(cpp->evaluate("first_caller()"), "(int) 1\n");
  ASSERT_TRUE(cpp->set_hook(HookKind::Mock, "int redefined(int x)", "return 30;", error)) << error;
  // The mock follows the current definition, as it did before the index existed.
  EXPECT_EQ(cpp->evaluate("redefined(0)"), "(int) 30\n");
  EXPECT_EQ(cpp->evaluate("second_caller()"), "(int) 30\n");
  ASSERT_TRUE(cpp->execute("int redefined(int x) { return 3; }"));
  EXPECT_EQ(cpp->evaluate("redefined(0)"), "(int) 3\n");
}

TEST(HookSymbolIndexTest, RejectedInputsDoNotLeaveStaleEntries) {
  auto cpp = session();
  ASSERT_NE(cpp, nullptr);
  std::string error;
  ASSERT_TRUE(cpp->execute("int survivor(int x) { return x; }"));
  // The unresolved call fails after parsing, and the input is undone.
  EXPECT_FALSE(cpp->execute("extern int perf_never_defined(); "
                            "int doomed() { return perf_never_defined() + survivor(1); }"));
  ASSERT_TRUE(cpp->execute("int doomed() { return survivor(41) + 1; }"));
  EXPECT_EQ(cpp->evaluate("doomed()"), "(int) 42\n");
  ASSERT_TRUE(cpp->set_hook(HookKind::Mock, "int doomed()", "return 7;", error)) << error;
  EXPECT_EQ(cpp->evaluate("doomed()"), "(int) 7\n");
  ASSERT_TRUE(cpp->set_hook(HookKind::Mock, "int survivor(int x)", "return -1;", error)) << error;
  ASSERT_TRUE(cpp->restore("int doomed()", error)) << error;
  EXPECT_EQ(cpp->evaluate("doomed()"), "(int) 0\n");
}

TEST(HookSymbolIndexTest, PreAndPostHooksStillRunForOldFunctions) {
  auto cpp = session();
  ASSERT_NE(cpp, nullptr);
  std::string error;
  ASSERT_TRUE(cpp->execute("int hook_log = 0; int hooked_old(int x) { return x; }"));
  for (int i = 0; i < 100; ++i)
    ASSERT_TRUE(cpp->execute("int hook_pad_" + std::to_string(i) + " = 0;"));
  ASSERT_TRUE(cpp->set_hook(HookKind::Pre, "int hooked_old(int x)", "hook_log += 1;", error)) << error;
  ASSERT_TRUE(cpp->set_hook(HookKind::Post, "int hooked_old(int x)", "hook_log += 10;", error)) << error;
  EXPECT_EQ(cpp->evaluate("hooked_old(4)"), "(int) 4\n");
  EXPECT_EQ(cpp->evaluate("hook_log"), "(int) 11\n");
}

TEST(HeaderDeclarationScaling, DeclarationCostGrowsLinearly) {
  Scratch tree;
  const auto header = [&](int count) {
    std::string text = "#pragma once\n";
    for (int i = 0; i < count; ++i)
      text += "int perf_proto_" + std::to_string(count) + "_" + std::to_string(i) + "(int value);\n";
    tree.write("protos_" + std::to_string(count) + ".hpp", text);
  };
  header(5000);
  header(20000);
  auto cpp = session({"-I" + tree.root.string()});
  ASSERT_NE(cpp, nullptr);
  const auto small_start = std::chrono::steady_clock::now();
  ASSERT_TRUE(cpp->execute("#include \"protos_5000.hpp\""));
  const double small = milliseconds_since(small_start);
  const auto large_start = std::chrono::steady_clock::now();
  ASSERT_TRUE(cpp->execute("#include \"protos_20000.hpp\""));
  const double large = milliseconds_since(large_start);
  // Four times the declarations: linear growth is about 4x, the old scan of the
  // whole context for every declaration was about 16x.
  EXPECT_LT(large, small * 10.0) << "5000: " << small << " ms, 20000: " << large << " ms";
}

TEST(HeaderDeclarationScaling, HeaderPrototypesCanStillBeDefinedAndRedefined) {
  Scratch tree;
  tree.write("protos.hpp", "#pragma once\nint proto_a(int x);\nint proto_b(int x);\nextern int proto_v;\n"
                           "struct ProtoClass { int old_member; };\n");
  auto cpp = session({"-I" + tree.root.string()});
  ASSERT_NE(cpp, nullptr);
  ASSERT_TRUE(cpp->execute("#include \"protos.hpp\""));
  ASSERT_TRUE(cpp->execute("int proto_a(int x) { return x + 1; }"));
  ASSERT_TRUE(cpp->execute("int proto_v = 4;"));
  EXPECT_EQ(cpp->evaluate("proto_a(1) + proto_v"), "(int) 6\n");
  ASSERT_TRUE(cpp->execute("int proto_a(int x) { return x + 2; }"));
  EXPECT_EQ(cpp->evaluate("proto_a(1)"), "(int) 3\n");
  ASSERT_TRUE(cpp->execute("struct PromptClass { int old_member; };"));
  ASSERT_TRUE(cpp->execute("struct PromptClass { int old_member; int added_member; };"));
  EXPECT_EQ(cpp->evaluate("sizeof(PromptClass)"), "(unsigned long) 8\n");
}

TEST(PerInputScaling, InputCostDoesNotGrowWithDefinedFunctions) {
  auto cpp = session();
  ASSERT_NE(cpp, nullptr);
  const auto median_input = [&](const char* prefix) {
    std::vector<double> samples;
    for (int i = 0; i < 40; ++i) {
      const auto start = std::chrono::steady_clock::now();
      EXPECT_TRUE(cpp->execute(std::string("int ") + prefix + std::to_string(i) + " = 0;"));
      samples.push_back(milliseconds_since(start));
    }
    std::sort(samples.begin(), samples.end());
    return samples[samples.size() / 2];
  };
  const double before = median_input("scale_a_");
  for (int i = 0; i < 2000; ++i)
    ASSERT_TRUE(cpp->execute("int scale_fn_" + std::to_string(i) + "(int x) { return x + " +
                             std::to_string(i) + "; }"));
  const double after = median_input("scale_b_");
  // Instrumenting every function on every input made this several times slower
  // than a fresh session, and slower still with each definition.
  EXPECT_LT(after, std::max(before * 8.0, 3.0)) << "fresh " << before << " ms, after 2000 definitions "
                                               << after << " ms";
}

}  // namespace
}  // namespace example
