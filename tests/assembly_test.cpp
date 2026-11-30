#include <regex>
#include <sstream>

#include <gtest/gtest.h>

#include "commands.hpp"
#include "cpp_interpreter.hpp"
#include "session_commands.hpp"

namespace example {
namespace {

class AssemblyTest : public ::testing::Test {
 protected:
  void SetUp() override {
    cpp = CppInterpreter::create({}, error);
    ASSERT_NE(cpp, nullptr) << error;
  }

  void expect_assembly(const std::string& name) {
    const auto output = cpp->symbol_assembly(name, error);
    ASSERT_TRUE(output) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_NE(output->find("Address: 0x"), std::string::npos) << *output;
    EXPECT_NE(output->find("<+0>:"), std::string::npos) << *output;
    EXPECT_EQ(output->find("assembly unavailable"), std::string::npos) << *output;
  }

  std::string error;
  std::unique_ptr<CppInterpreter> cpp;
};

TEST_F(AssemblyTest, DumpsBodyWithoutCallingFunction) {
  ASSERT_TRUE(cpp->execute("int asm_calls = 0; int asm_add(int x) { ++asm_calls; return x + 7; }"));
  expect_assembly("asm_add");
  const auto info = cpp->symbol_info("asm_add", error);
  ASSERT_TRUE(info) << error;
  std::smatch mangled;
  ASSERT_TRUE(std::regex_search(*info, mangled, std::regex("Mangled\\s*:\\s*(\\S+)"))) << *info;
  expect_assembly(mangled[1].str());
  EXPECT_EQ(cpp->evaluate("asm_calls"), "(int) 0\n");
  EXPECT_EQ(cpp->evaluate("asm_add(3)"), "(int) 10\n");
}

TEST_F(AssemblyTest, SelectsOverloadsAndQualifiedMethods) {
  ASSERT_TRUE(cpp->execute(R"cpp(
    namespace asm_demo {
      int add(int x) { return x + 1; }
      double add(double x) { return x + 2; }
      struct Counter { int add(int x) const; static int twice(int x); };
      int Counter::add(int x) const { return x + 3; }
      int Counter::twice(int x) { return x * 2; }
    }
  )cpp"));
  const auto overloads = cpp->symbol_assembly("asm_demo::add", error);
  ASSERT_TRUE(overloads) << error;
  EXPECT_NE(overloads->find("(int) -> int"), std::string::npos);
  EXPECT_NE(overloads->find("(double) -> double"), std::string::npos);
  const auto selected = cpp->symbol_assembly("asm_demo::add(int)", error);
  ASSERT_TRUE(selected) << error;
  EXPECT_EQ(selected->find("(double) -> double"), std::string::npos);
  expect_assembly("asm_demo::Counter::add(int) const");
  expect_assembly("asm_demo::Counter::twice");
}

TEST_F(AssemblyTest, RejectsMissingDataAndUnemittedSymbolsAndRecovers) {
  ASSERT_TRUE(cpp->execute("int asm_data = 4; int asm_missing(int); struct AsmInline { int get() { return 4; } };"));
  for (const auto* name : {"no_such_asm_symbol", "asm_data", "asm_missing", "AsmInline::get"}) {
    EXPECT_FALSE(cpp->symbol_assembly(name, error)) << name;
    EXPECT_FALSE(error.empty()) << name;
  }
  ASSERT_TRUE(cpp->execute("int asm_missing(int x) { return x; }"));
  expect_assembly("asm_missing");
}

TEST_F(AssemblyTest, CommandDispatchReportsUsageErrorsAndAssembly) {
  ASSERT_TRUE(cpp->execute("int asm_command(int x, int y) { return x + y; }"));
  LibraryManager libraries;
  std::ostringstream output;
  EXPECT_FALSE(execute_command(libraries, *cpp, parse_command("%asm"), output).ok);
  EXPECT_NE(output.str().find("usage: %asm <symbol>"), std::string::npos);
  output.str("");
  EXPECT_TRUE(execute_command(libraries, *cpp,
      parse_command("%asm 'asm_command(int, int)'"), output).ok) << output.str();
  EXPECT_NE(output.str().find("<+0>:"), std::string::npos);
  output.str("");
  EXPECT_FALSE(execute_command(libraries, *cpp, parse_command("%asm nonexistent"), output).ok);
  EXPECT_NE(output.str().find("error:"), std::string::npos);
}

TEST_F(AssemblyTest, PreservesHooksAndShowsIdentifiedOriginalBody) {
  ASSERT_TRUE(cpp->execute("int asm_hooked(int x) { return x + 1; }"));
  ASSERT_TRUE(cpp->set_hook(HookKind::Mock, "int asm_hooked(int x)", "return x + 9;", error)) << error;
  expect_assembly("asm_hooked");
  EXPECT_EQ(cpp->evaluate("asm_hooked(1)"), "(int) 10\n");
  ASSERT_TRUE(cpp->restore("int asm_hooked(int)", error)) << error;
  EXPECT_EQ(cpp->evaluate("asm_hooked(1)"), "(int) 2\n");
}

#ifdef CPP_REPL_RUNTIME_SYMBOLS
TEST_F(AssemblyTest, DumpsNativeFunctionsAndMethodsWithoutHeaders) {
  ASSERT_TRUE(cpp->load_library(HOOK_TEST_LIBRARY).empty());
  expect_assembly("hook_library::add(int, int)");
  expect_assembly("hook_library::NativePoint::inc(int)");
  expect_assembly("_ZN12hook_library3addEii");
  EXPECT_FALSE(cpp->symbol_assembly("hook_library::symbol_counter", error));
}
#endif

}  // namespace
}  // namespace example
