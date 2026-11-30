#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>

#include <gtest/gtest.h>

#include "commands.hpp"
#include "cpp_interpreter.hpp"
#include "help.hpp"
#include "ir_inspection.hpp"
#include "library_manager.hpp"
#include "session_commands.hpp"

namespace example {
namespace {

namespace fs = std::filesystem;

class Directory {
 public:
  Directory() {
    auto pattern = (fs::temp_directory_path() / "ir-ast-XXXXXX").string();
    if (auto* created = mkdtemp(pattern.data())) root_ = fs::canonical(created);
  }
  ~Directory() {
    std::error_code error;
    if (!root_.empty()) fs::remove_all(root_, error);
  }
  std::string write(const std::string& name, const std::string& text) const {
    const auto path = root_ / name;
    std::ofstream(path) << text;
    return path.string();
  }

 private:
  fs::path root_;
};

class IrAstTest : public ::testing::Test {
 protected:
  void SetUp() override {
    cpp = CppInterpreter::create({}, error);
    ASSERT_NE(cpp, nullptr) << error;
  }

  std::string ir(const std::string& name) {
    const auto text = cpp->symbol_ir(name, error);
    EXPECT_TRUE(text) << name << ": " << error;
    return text ? *text : "";
  }

  std::string ast(const std::string& name) {
    const auto text = cpp->symbol_ast(name, error);
    EXPECT_TRUE(text) << name << ": " << error;
    return text ? *text : "";
  }

  // The text a failed inspection reports.
  std::string ir_error(const std::string& name) {
    EXPECT_FALSE(cpp->symbol_ir(name, error)) << name;
    return error;
  }

  std::string ast_error(const std::string& name) {
    EXPECT_FALSE(cpp->symbol_ast(name, error)) << name;
    return error;
  }

  std::string error;
  std::unique_ptr<CppInterpreter> cpp;
};

bool has(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
}

bool contains_command(const std::string& name) {
  const auto names = command_names();
  return std::find(names.begin(), names.end(), name) != names.end();
}

std::string help(const std::string& topic) {
  std::ostringstream out;
  write_help(out, topic);
  return out.str();
}

TEST_F(IrAstTest, IrOfAPlainFunctionHasHeaderDefinitionAndNoSideEffects) {
  ASSERT_TRUE(cpp->execute("int ir_calls = 0; int ir_add(int x) { ++ir_calls; return x + 7; }"));
  const auto text = ir("ir_add");
  EXPECT_EQ(text.rfind("IR: ir_add (int) -> int\n", 0), 0u) << text;
  EXPECT_TRUE(has(text, "define ")) << text;
  EXPECT_TRUE(has(text, "add nsw i32")) << text;
  EXPECT_TRUE(has(text, "\n}\n")) << text;
  EXPECT_TRUE(has(text, "attributes #")) << text;
  EXPECT_EQ(cpp->evaluate("ir_calls"), "(int) 0\n") << "inspection must not call the function";
  EXPECT_EQ(cpp->evaluate("ir_add(3)"), "(int) 10\n");
}

TEST_F(IrAstTest, IrSelectsOverloadsMethodsAndMangledNames) {
  ASSERT_TRUE(cpp->execute(R"cpp(
    namespace ir_demo {
      int add(int x) { return x + 1; }
      double add(double x) { return x + 2; }
      struct Counter { int add(int x) const; static int twice(int x); };
      int Counter::add(int x) const { return x + 3; }
      int Counter::twice(int x) { return x * 2; }
    }
  )cpp"));
  const auto both = ir("ir_demo::add");
  EXPECT_TRUE(has(both, "(int) -> int")) << both;
  EXPECT_TRUE(has(both, "(double) -> double")) << both;
  const auto one = ir("ir_demo::add(int)");
  EXPECT_TRUE(has(one, "(int) -> int")) << one;
  EXPECT_FALSE(has(one, "(double) -> double")) << one;
  EXPECT_TRUE(has(ir("ir_demo::Counter::add(int) const"), "add nsw i32")) << "method";
  EXPECT_TRUE(has(ir("ir_demo::Counter::twice"), "mul nsw i32"));
  const auto info = cpp->symbol_info("ir_demo::add(int)", error);
  ASSERT_TRUE(info) << error;
  std::smatch mangled;
  ASSERT_TRUE(std::regex_search(*info, mangled, std::regex("Mangled\\s*:\\s*(\\S+)"))) << *info;
  EXPECT_EQ(ir(mangled[1].str()), one);
}

TEST_F(IrAstTest, IrOfARedefinedFunctionIsTheCurrentBody) {
  ASSERT_TRUE(cpp->execute("int ir_redef(int x) { return x + 1111; }"));
  EXPECT_TRUE(has(ir("ir_redef"), "1111"));
  ASSERT_TRUE(cpp->execute("int ir_redef(int x) { return x + 2222; }"));
  const auto text = ir("ir_redef");
  EXPECT_TRUE(has(text, "2222")) << text;
  EXPECT_FALSE(has(text, "1111")) << text;
  EXPECT_EQ(cpp->evaluate("ir_redef(1)"), "(int) 2223\n");
}

TEST_F(IrAstTest, IrOfInlineMembersConstructorsAndDestructorsNeedNoEarlierUse) {
  ASSERT_TRUE(cpp->execute(R"cpp(
    struct IrBox {
      IrBox(int v) : v(v + 55) {}
      ~IrBox() { v = 66; }
      int get() const { return v * 77; }
      int v;
    };
  )cpp"));
  EXPECT_TRUE(has(ir("IrBox::get"), "77"));
  EXPECT_TRUE(has(ir("IrBox::IrBox(int)"), "55"));
  EXPECT_TRUE(has(ir("IrBox::~IrBox"), "66"));
}

TEST_F(IrAstTest, IrOfAHookedFunctionIsTheOriginalBodyAndNamesTheHook) {
  ASSERT_TRUE(cpp->execute("int ir_hooked(int x) { return x + 4444; }"));
  ASSERT_TRUE(cpp->set_hook(HookKind::Mock, "int ir_hooked(int x)", "return x + 5555;", error))
      << error;
  const auto text = ir("ir_hooked");
  EXPECT_TRUE(has(text, "4444")) << text;
  EXPECT_FALSE(has(text, "5555")) << text;
  EXPECT_TRUE(has(text, "Hook: %mock (global)")) << text;
  EXPECT_TRUE(has(text, "Code symbol: __cpp_repl_original_")) << text;
  EXPECT_EQ(cpp->evaluate("ir_hooked(1)"), "(int) 5556\n");
}

TEST_F(IrAstTest, IrIncludesTheConstantsAndLoopMetadataItUses) {
  ASSERT_TRUE(cpp->execute("#include <cstdio>"));
  ASSERT_TRUE(cpp->execute(
      "int ir_loop(int n) { int s = 0; for (int i = 0; i < n; ++i) s += i; "
      "printf(\"sum %d\\n\", s); return s; }"));
  const auto text = ir("ir_loop");
  EXPECT_TRUE(has(text, "!llvm.loop !")) << text;
  EXPECT_TRUE(has(text, "\n!")) << "the metadata the loop refers to is printed\n" << text;
  EXPECT_TRUE(has(text, "@.str = private unnamed_addr constant")) << text;
  EXPECT_TRUE(has(text, "sum %d")) << text;
}

TEST_F(IrAstTest, IrOfHeaderAndAddedSourceFunctions) {
  Directory directory;
  const auto header = directory.write(
      "ir_header.hpp",
      "#pragma once\ninline int ir_header_twice(int x) { return x * 31; }\n"
      "int ir_header_plain(int x) { return x - 41; }\n");
  ASSERT_TRUE(cpp->execute("#include \"" + header + "\""));
  EXPECT_TRUE(has(ir("ir_header_twice"), "mul nsw i32")) << "inline function of an included header";
  EXPECT_TRUE(has(ir("ir_header_plain"), "sub nsw i32"));
  const auto one = directory.write("ir_one.cpp", "int ir_one(int x) { return x + 101; }\n");
  const auto two = directory.write("ir_two.cpp", "int ir_two(int x) { return x + 202; }\n");
  const auto three = directory.write("ir_three.cpp", "int ir_three(int x) { return x + 303; }\n");
  const auto added = cpp->add_source(one);
  ASSERT_TRUE(added.ok) << added.message;
  EXPECT_TRUE(has(ir("ir_one"), "101"));
  const auto batch = cpp->add_source_block({two, three}, {});
  ASSERT_TRUE(batch.ok);
  EXPECT_TRUE(has(ir("ir_two"), "202"));
  EXPECT_TRUE(has(ir("ir_three"), "303"));
}

TEST_F(IrAstTest, IrReportsWhyThereIsNone) {
  ASSERT_TRUE(cpp->execute(
      "int ir_data = 4; int ir_declared(int); template <class T> T ir_template(T v) { return v; }"));
  EXPECT_TRUE(has(ir_error("no_such_ir_symbol"), "no function or method named 'no_such_ir_symbol'"));
  EXPECT_TRUE(has(ir_error("ir_declared"), "declared but not defined"));
  EXPECT_TRUE(has(ir_error("ir_data"), "not a function or method"));
  EXPECT_TRUE(has(ir_error("ir_template"), "function template"));
  // A rejected input leaves nothing to inspect, and the session recovers.
  EXPECT_FALSE(cpp->execute("int ir_rejected(int x) { return undeclared_ir_name(x); }"));
  EXPECT_TRUE(has(ir_error("ir_rejected"), "no function or method named"));
  ASSERT_TRUE(cpp->execute("int ir_declared(int x) { return x; }"));
  EXPECT_TRUE(has(ir("ir_declared"), "define "));
}

#ifdef CPP_REPL_RUNTIME_SYMBOLS
TEST_F(IrAstTest, LibraryOnlySymbolsHaveNeitherIrNorAst) {
  ASSERT_TRUE(cpp->load_library(HOOK_TEST_LIBRARY).empty());
  EXPECT_TRUE(has(ir_error("hook_library::add(int, int)"), "defined in a loaded library"));
  EXPECT_TRUE(has(ir_error("_ZN12hook_library3addEii"), "defined in a loaded library"));
  EXPECT_TRUE(has(ast_error("hook_library::add(int, int)"), "defined in a loaded library"));
}
#endif

TEST_F(IrAstTest, AstDumpsFunctionsMethodsRecordsVariablesAndAliases) {
  ASSERT_TRUE(cpp->execute(R"cpp(
    int ast_var = 5;
    using AstInt = int;
    int ast_fn(int a) { return a + 8888; }
    int ast_fn(double a);
    struct AstS { int field; int get() const { return field; } };
  )cpp"));
  const auto function = ast("ast_fn(int)");
  EXPECT_TRUE(has(function, "FunctionDecl")) << function;
  EXPECT_TRUE(has(function, "ReturnStmt")) << "the definition is dumped, with its body\n" << function;
  EXPECT_TRUE(has(function, "8888")) << function;
  EXPECT_FALSE(has(function, "double")) << function;
  const auto both = ast("ast_fn");
  EXPECT_TRUE(has(both, "8888")) << both;
  EXPECT_TRUE(has(both, "'int (double)'")) << both;
  const auto method = ast("AstS::get");
  EXPECT_TRUE(has(method, "CXXMethodDecl")) << method;
  EXPECT_TRUE(has(method, "MemberExpr")) << method;
  const auto record = ast("AstS");
  EXPECT_TRUE(has(record, "CXXRecordDecl")) << record;
  EXPECT_TRUE(has(record, "FieldDecl")) << record;
  EXPECT_TRUE(has(ast("ast_var"), "VarDecl")) << "variable";
  EXPECT_TRUE(has(ast("AstInt"), "TypeAliasDecl")) << "alias";
  EXPECT_TRUE(has(ast("ast_fn(double)"), "FunctionDecl")) << "declaration without a body";
}

TEST_F(IrAstTest, AstShowsTheCurrentDefinitionWithoutVersionNamespaces) {
  ASSERT_TRUE(cpp->execute(
      "struct AstV { int a; int get() const; }; int AstV::get() const { return a + 1111; }"));
  ASSERT_TRUE(cpp->execute(
      "struct AstV { int a; int b; int get() const; }; int AstV::get() const { return b + 2222; }"));
  ASSERT_TRUE(cpp->execute("int ast_caller() { AstV v{1, 2}; auto copy = v; return copy.get(); }"));
  const auto method = ast("AstV::get");
  EXPECT_TRUE(has(method, "2222")) << method;
  EXPECT_FALSE(has(method, "1111")) << method;
  EXPECT_TRUE(has(ast("AstV"), " b 'int'"));
  for (const auto* name : {"AstV", "AstV::get", "ast_caller"})
    EXPECT_FALSE(has(ast(name), "__cpp_repl_version")) << name;
}

TEST_F(IrAstTest, AstUsesColoursOnlyWhenAsked) {
  ASSERT_TRUE(cpp->execute("int ast_colour(int x) { return x; }"));
  const auto plain = cpp->symbol_ast("ast_colour", error, false);
  ASSERT_TRUE(plain) << error;
  EXPECT_FALSE(has(*plain, "\x1b[")) << *plain;
  const auto coloured = cpp->symbol_ast("ast_colour", error, true);
  ASSERT_TRUE(coloured) << error;
  EXPECT_TRUE(has(*coloured, "\x1b[")) << *coloured;
  EXPECT_TRUE(has(*coloured, "FunctionDecl"));
  const auto again = cpp->symbol_ast("ast_colour", error, false);
  ASSERT_TRUE(again);
  EXPECT_EQ(*again, *plain) << "a coloured dump must not change later plain ones";
}

TEST_F(IrAstTest, AstReportsWhatItCannotDump) {
  ASSERT_TRUE(cpp->execute("namespace ast_space { int member() { return 1; } }"));
  EXPECT_TRUE(has(ast_error("no_such_ast_symbol"), "no declaration named 'no_such_ast_symbol'"));
  EXPECT_TRUE(has(ast_error("ast_space"), "is a namespace"));
  EXPECT_TRUE(has(ast("ast_space::member"), "FunctionDecl"));
}

TEST_F(IrAstTest, CommandsParseDispatchAndReportErrors) {
  EXPECT_TRUE(contains_command("%ir"));
  EXPECT_TRUE(contains_command("%ast"));
  EXPECT_EQ(parse_command("%ir add").kind, CommandKind::Ir);
  EXPECT_EQ(parse_command("%ast 'ns::S::f(int) const'").kind, CommandKind::Ast);
  EXPECT_FALSE(parse_command("%ir").error.empty());
  EXPECT_FALSE(parse_command("%ast a b").error.empty());
  ASSERT_TRUE(cpp->execute("int ir_command(int x, int y) { return x + y; }"));
  LibraryManager libraries;
  std::ostringstream output;
  EXPECT_FALSE(execute_command(libraries, *cpp, parse_command("%ir"), output).ok);
  EXPECT_TRUE(has(output.str(), "usage: %ir <symbol>")) << output.str();
  output.str("");
  EXPECT_FALSE(execute_command(libraries, *cpp, parse_command("%ast"), output).ok);
  EXPECT_TRUE(has(output.str(), "usage: %ast <symbol>")) << output.str();
  output.str("");
  EXPECT_TRUE(execute_command(libraries, *cpp, parse_command("%ir 'ir_command(int, int)'"), output).ok)
      << output.str();
  EXPECT_TRUE(has(output.str(), "define ")) << output.str();
  output.str("");
  EXPECT_TRUE(execute_command(libraries, *cpp, parse_command("%ast ir_command"), output).ok)
      << output.str();
  EXPECT_TRUE(has(output.str(), "FunctionDecl")) << output.str();
  output.str("");
  EXPECT_FALSE(execute_command(libraries, *cpp, parse_command("%ir nonexistent"), output).ok);
  EXPECT_TRUE(has(output.str(), "error: no function or method named 'nonexistent'")) << output.str();
  output.str("");
  EXPECT_FALSE(execute_command(libraries, *cpp, parse_command("%ast nonexistent"), output).ok);
  EXPECT_TRUE(has(output.str(), "error: no declaration named 'nonexistent'")) << output.str();
}

TEST(IrAstHelp, CommandsAreDocumentedAndTypoedNamesAreSuggested) {
  EXPECT_TRUE(has(help("ir"), "%ir"));
  EXPECT_TRUE(has(help("ast"), "%ast"));
  EXPECT_TRUE(has(help(""), "%ir"));
  EXPECT_TRUE(has(help(""), "%ast"));
  EXPECT_EQ(suggest_command("%ats"), "%ast");
  EXPECT_EQ(suggest_command("%ar"), "%ir");
  EXPECT_EQ(suggest_command("%ir"), "") << "an exact match needs no suggestion";
  EXPECT_EQ(parse_command("%asr x").error.find("unknown command '%asr' (did you mean"), 0u);
}

TEST(IrAstExtraction, KeepsOnlyTheNamedFunctionAndWhatItRefersTo) {
  const std::string module =
      "; ModuleID = 'm'\n"
      "@.str = private unnamed_addr constant [3 x i8] c\"hi\\00\", align 1\n"
      "@.other = private constant i8 0\n"
      "define i32 @first(i32 %0) #0 {\n  ret i32 %0\n}\n"
      "define i32 @second(i32 %0) #1 {\n"
      "  %2 = call i32 @puts(ptr @.str) #3\n"
      "  br label %3, !llvm.loop !6\n3:\n  ret i32 %2\n}\n"
      "attributes #0 = { nounwind }\nattributes #1 = { noinline }\nattributes #3 = { cold }\n"
      "!5 = !{}\n!6 = distinct !{!6, !7}\n!7 = !{!\"llvm.loop.mustprogress\"}\n";
  const auto text = extract_function_ir(module, "second");
  EXPECT_EQ(text.rfind("define i32 @second", 0), 0u) << text;
  EXPECT_TRUE(has(text, "attributes #1 = { noinline }")) << text;
  EXPECT_TRUE(has(text, "attributes #3 = { cold }")) << text;
  EXPECT_TRUE(has(text, "@.str = private")) << text;
  EXPECT_TRUE(has(text, "!6 = distinct !{!6, !7}")) << text;
  EXPECT_TRUE(has(text, "!7 = !{!\"llvm.loop.mustprogress\"}")) << text;
  for (const char* unrelated : {"@first", "attributes #0", "@.other", "!5 ="})
    EXPECT_FALSE(has(text, unrelated)) << unrelated << "\n" << text;
  EXPECT_EQ(extract_function_ir(module, "missing"), "");
}

}  // namespace
}  // namespace example
