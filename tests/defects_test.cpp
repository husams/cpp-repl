#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#ifdef __linux__
#include <dlfcn.h>

#include <exception>
#endif

#include "commands.hpp"
#include "cpp_interpreter.hpp"
#include "library_manager.hpp"

namespace example {
namespace {

namespace fs = std::filesystem;

class TemporaryProject {
 public:
  TemporaryProject() {
    static std::atomic<unsigned> next{0};
    root_ = fs::temp_directory_path() /
            ("cpp_repl_defects_" + std::to_string(::getpid()) + "_" +
             std::to_string(next++));
    fs::create_directories(root_);
  }
  ~TemporaryProject() {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }
  const fs::path& root() const { return root_; }
  fs::path write(const fs::path& relative, const std::string& contents) const {
    const fs::path file = root_ / relative;
    fs::create_directories(file.parent_path());
    std::ofstream out(file);
    out << contents;
    return file;
  }

 private:
  fs::path root_;
};

class CurrentDirectory {
 public:
  explicit CurrentDirectory(const fs::path& path) : old_(fs::current_path()) {
    fs::current_path(path);
  }
  ~CurrentDirectory() {
    std::error_code ec;
    fs::current_path(old_, ec);
  }

 private:
  fs::path old_;
};

std::unique_ptr<CppInterpreter> create(std::string& error) {
  return CppInterpreter::create({}, error);
}

// Special members whose exception specification Clang has not computed.
TEST(Defects, InspectionResolvesImplicitExceptionSpecifications) {
  std::string error;
  auto cpp = create(error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->execute("struct DtorOnly { ~DtorOnly(); };"));
  ASSERT_TRUE(cpp->execute(
      "struct Defaulted { int v; Defaulted& operator=(const Defaulted&) = default; };"));
  ASSERT_TRUE(cpp->execute("template <class T> struct Wrapped { void f() noexcept(sizeof(T) > 1) {} };"));
  ASSERT_TRUE(cpp->execute("Wrapped<int> wrapped_int; Wrapped<char> wrapped_char;"));
  for (const char* name : {"DtorOnly::~DtorOnly", "Defaulted::operator="}) {
    const auto type = cpp->symbol_type(name, error);
    ASSERT_TRUE(type) << name << ": " << error;
    EXPECT_NE(type->find("noexcept"), std::string::npos) << name << ": " << *type;
    EXPECT_TRUE(cpp->symbol_info(name, error)) << name << ": " << error;
    cpp->symbol_assembly(name, error);  // must not crash; the body is not emitted
  }
  // A signature query with the implicit noexcept matches the same declaration.
  EXPECT_TRUE(cpp->symbol_type("DtorOnly::~DtorOnly() noexcept", error)) << error;
  EXPECT_EQ(cpp->evaluate("1 + 1"), "(int) 2\n");
}

TEST(Defects, HooksAndDefinitionsAcceptImplicitlyNoexceptMembers) {
  std::string error;
  auto cpp = create(error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->execute("struct HookHost { int v = 1; int get() const; HookHost& operator=(const HookHost&) = default; };"));
  ASSERT_TRUE(cpp->define_callable("HookHost::get() const", "return 5;", error)) << error;
  EXPECT_EQ(cpp->evaluate("HookHost h; h.get()"), "(int) 5\n");
}

#ifdef __linux__
TEST(Defects, LibraryLoadRejectsTruncatedAndNonRegularFiles) {
  Dl_info info{};
  ASSERT_NE(dladdr(reinterpret_cast<void*>(&std::terminate), &info), 0);
  std::ifstream library(info.dli_fname, std::ios::binary);
  ASSERT_TRUE(library) << info.dli_fname;
  std::string head(3000, '\0');
  library.read(head.data(), static_cast<std::streamsize>(head.size()));
  ASSERT_EQ(library.gcount(), 3000);
  TemporaryProject project;
  const auto truncated = project.write("libtruncated.so", head);
  ASSERT_EQ(::mkfifo((project.root() / "libfifo.so").c_str(), 0600), 0);
  LibraryManager libs;
  for (const char* name : {"libtruncated.so", "libfifo.so"}) {
    const auto direct = libs.load((project.root() / name).string());
    EXPECT_FALSE(direct.ok) << name;
    CurrentDirectory directory(project.root());
    const auto plain = libs.load(name);
    EXPECT_FALSE(plain.ok) << name;
  }
  EXPECT_NE(libs.load(truncated.string()).message.find("truncated"),
            std::string::npos);
  EXPECT_TRUE(libs.loaded().empty());
}
#endif

TEST(Defects, RestoreBySignatureReachesVersionsBeforeRedefinition) {
  std::string error;
  auto cpp = create(error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->execute("int stale_f(int x) { return x; }"));
  ASSERT_TRUE(cpp->execute("int stale_g(int x) { return stale_f(x); }"));
  ASSERT_TRUE(cpp->set_hook(HookKind::Mock, "int stale_f(int x)", "return 30;", error)) << error;
  EXPECT_EQ(cpp->evaluate("stale_g(1)"), "(int) 30\n");
  ASSERT_TRUE(cpp->execute("int stale_f(int x) { return x + 100; }"));
  ASSERT_TRUE(cpp->restore("int stale_f(int x)", error)) << error;
  EXPECT_EQ(cpp->evaluate("stale_g(1)"), "(int) 1\n");
  EXPECT_TRUE(cpp->active_hooks().empty());
}

TEST(Defects, RestoreForCallerReachesVersionsBeforeRedefinition) {
  std::string error;
  auto cpp = create(error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->execute("int edge_f(int x) { return x; }"));
  ASSERT_TRUE(cpp->execute("int edge_g(int x) { return edge_f(x) * 10; }"));
  ASSERT_TRUE(cpp->set_hook(HookKind::Mock, "int edge_f(int x)", "return 3;", error,
                            "int edge_g(int x)")) << error;
  EXPECT_EQ(cpp->evaluate("edge_g(1)"), "(int) 30\n");
  ASSERT_TRUE(cpp->execute("int edge_f(int x) { return -x; }"));
  ASSERT_TRUE(cpp->restore("int edge_f(int x)", error, "int edge_g(int x)")) << error;
  EXPECT_EQ(cpp->evaluate("edge_g(1)"), "(int) 10\n");
  EXPECT_TRUE(cpp->active_hooks().empty());
}

TEST(Defects, RestoreKeepsHooksOnOtherOverloads) {
  std::string error;
  auto cpp = create(error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->execute("int ov(int x) { return x; }"));
  ASSERT_TRUE(cpp->execute("int ov(long x) { return 2; }"));
  ASSERT_TRUE(cpp->set_hook(HookKind::Mock, "int ov(int x)", "return 7;", error)) << error;
  ASSERT_TRUE(cpp->set_hook(HookKind::Mock, "int ov(long x)", "return 8;", error)) << error;
  ASSERT_TRUE(cpp->restore("int ov(int x)", error)) << error;
  EXPECT_EQ(cpp->evaluate("ov(1)"), "(int) 1\n");
  EXPECT_EQ(cpp->evaluate("ov(1L)"), "(int) 8\n");
  EXPECT_EQ(cpp->active_hooks().size(), 1u);
}

TEST(Defects, DefineCompletesGlobalNamespaceDeclarations) {
  std::string error;
  auto cpp = create(error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->execute("extern int defined_global;"));
  ASSERT_TRUE(cpp->define_variable("defined_global", "7", error)) << error;
  EXPECT_EQ(cpp->evaluate("defined_global"), "(int) 7\n");
  ASSERT_TRUE(cpp->execute("int defined_function(int);"));
  ASSERT_TRUE(cpp->define_callable("defined_function(int x)", "return x + 1;", error)) << error;
  EXPECT_EQ(cpp->evaluate("defined_function(2)"), "(int) 3\n");
  ASSERT_TRUE(cpp->execute("namespace dn { extern int dv; }"));
  ASSERT_TRUE(cpp->define_variable("dn::dv", "9", error)) << error;
  EXPECT_EQ(cpp->evaluate("dn::dv"), "(int) 9\n");
}

TEST(Defects, ShellSubstitutionOutputIsBounded) {
  const auto parsed = parse_command(
      "%demangle ``head -c 40000000 /dev/zero | tr '\\000' a``");
  ASSERT_TRUE(parsed.error.empty()) << parsed.error;
  const auto expanded = expand_shell_substitutions(parsed);
  EXPECT_NE(expanded.error.find("substitution limit"), std::string::npos)
      << expanded.error;
  const auto fine = expand_shell_substitutions(
      parse_command("%demangle ``printf _Z1fv``"));
  EXPECT_TRUE(fine.error.empty()) << fine.error;
  ASSERT_TRUE(fine.symbol);
  EXPECT_EQ(fine.symbol->value, "_Z1fv");
}

TEST(Defects, LongSymbolQueriesAndRegexesAreRejectedBeforeCompiling) {
  const std::string huge(120000, 'a');
  for (const char* command : {"%syminfo ", "%type ", "%asm ", "%libinfo ", "%libs ",
                              "%symbols name ", "%symbols lib "}) {
    const auto parsed = parse_command(std::string(command) + huge);
    EXPECT_NE(parsed.error.find("too long"), std::string::npos) << command;
  }
  EXPECT_TRUE(parse_command("%demangle " + huge).error.empty());
  const std::string fine(2000, 'a');
  EXPECT_TRUE(parse_command("%syminfo " + fine).error.empty());
  EXPECT_TRUE(parse_command("%symbols name " + fine).error.empty());
}

TEST(Defects, FailedSourceRetrySeesHeaderIncludedByRelativePath) {
  TemporaryProject project;
  project.write("h.hpp", "#pragma once\ninline int one() { return 1; }\n");
  const auto source = project.write("m.cpp", "#include \"h.hpp\"\nint use() { return two(); }\n");
  CurrentDirectory directory(project.root());
  std::string error;
  auto cpp = create(error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->execute("#include \"h.hpp\"\n"));
  EXPECT_FALSE(cpp->add_source(source.string()).ok);
  project.write("h.hpp",
                "#pragma once\ninline int one() { return 1; }\ninline int two() { return 2; }\n");
  const auto retried = cpp->add_source(source.string());
  EXPECT_TRUE(retried.ok) << retried.message;
  EXPECT_EQ(cpp->evaluate("use()"), "(int) 2\n");
}

// An input that ends inside an open `{` made Clang's parser report "expected
// expression" for ever; the open-block guard ends it with eof instead. The
// timeout of the discovered test (CMakeLists.txt) fails a regression here.
bool execute_captured(CppInterpreter& cpp, const std::string& code, std::string& diagnostics) {
  ::testing::internal::CaptureStderr();
  const bool accepted = cpp.execute(code);
  diagnostics = ::testing::internal::GetCapturedStderr();
  return accepted;
}

// A parser left holding eof accepts every later input and does nothing, so
// "execute returned true" proves nothing: read a value back.
void expect_session_alive(CppInterpreter& cpp, unsigned& index) {
  const std::string name = "alive_" + std::to_string(index);
  ASSERT_TRUE(cpp.execute("int " + name + " = " + std::to_string(index) + ";"));
  EXPECT_EQ(cpp.evaluate(name + " + 1"), "(int) " + std::to_string(index + 1) + "\n");
  ++index;
}

TEST(Defects, InputEndingInsideABlockIsRejectedInsteadOfHanging) {
  std::string error;
  auto cpp = create(error);
  ASSERT_NE(cpp, nullptr) << error;
  unsigned index = 10;
  for (const char* code : {"void f() {", "namespace n {", "struct S {", "enum E {",
                           "extern \"C\" {", "void g() { if (true) { for (;;) {",
                           "auto l = [] {", "int a[] = {1,",
                           // Something else is unfinished inside the block.
                           "void f() { g(", "void f() { g( }",
                           // The parser backtracks at the end of these inputs;
                           // its token cache must not replay the end token.
                           "void f() { int (", "struct S { int x; }; void f() { S (",
                           "struct T { void m() { T (", "void f() { x < y > (",
                           // A stray `}` balances the braces, and the input
                           // ends during a tentative parse, before any error.
                           "void f() { int (*fp)( }"}) {
    SCOPED_TRACE(code);
    std::string diagnostics;
    EXPECT_FALSE(execute_captured(*cpp, code, diagnostics));
    EXPECT_NE(diagnostics.find("expected '}'"), std::string::npos) << diagnostics;
    expect_session_alive(*cpp, index);
  }
}

TEST(Defects, ErrorsInsideBalancedInputsDoNotDisturbTheSession) {
  std::string error;
  auto cpp = create(error);
  ASSERT_NE(cpp, nullptr) << error;
  unsigned index = 10;
  std::string diagnostics;
  EXPECT_FALSE(execute_captured(*cpp, "void f() { undeclared_name(); }", diagnostics));
  EXPECT_NE(diagnostics.find("undeclared_name"), std::string::npos) << diagnostics;
  expect_session_alive(*cpp, index);
  // A mistyped top-level expression is not inside a block: no extra complaint.
  EXPECT_FALSE(execute_captured(*cpp, "undeclared_fn(1)", diagnostics));
  EXPECT_NE(diagnostics.find("undeclared_fn"), std::string::npos) << diagnostics;
  EXPECT_EQ(diagnostics.find("expected ';'"), std::string::npos) << diagnostics;
  EXPECT_EQ(diagnostics.find("expected '}'"), std::string::npos) << diagnostics;
  expect_session_alive(*cpp, index);
}

TEST(Defects, BraceLessBodiesAreNotBlocksAndValidBracesStillWork) {
  std::string error;
  auto cpp = create(error);
  ASSERT_NE(cpp, nullptr) << error;
  unsigned index = 10;
  std::string diagnostics;
  for (const char* code : {"if (true) undeclared_fn(1)",
                           "for (int i = 0; i < 2; ++i) undeclared_fn(i)"}) {
    SCOPED_TRACE(code);
    EXPECT_FALSE(execute_captured(*cpp, code, diagnostics));
    EXPECT_NE(diagnostics.find("undeclared_fn"), std::string::npos) << diagnostics;
    EXPECT_EQ(diagnostics.find("expected ';'"), std::string::npos) << diagnostics;
    EXPECT_EQ(diagnostics.find("expected '}'"), std::string::npos) << diagnostics;
    expect_session_alive(*cpp, index);
  }
  // A valid input that ends in a brace still prints its value.
  EXPECT_EQ(cpp->evaluate("[]{ return 1; }()"), "(int) 1\n");
  ASSERT_TRUE(cpp->execute("struct P { int a; int b; };"));
  EXPECT_EQ(cpp->evaluate("P{4, 5}.b"), "(int) 5\n");
}

TEST(Defects, ManyErrorsAfterTheInputEndedStillReachTheGuard) {
  // Clang drops errors past its limit; the guard must still see the ones that
  // come after the input ended.
  std::string code = "void f() { int (*fp)(";
  for (unsigned i = 1; i <= 25; ++i)
    code += std::string(i == 1 ? "" : ", ") + "A" + std::to_string(i) + " a" + std::to_string(i);
  code += " }";
  std::string error;
  auto cpp = create(error);
  ASSERT_NE(cpp, nullptr) << error;
  unsigned index = 10;
  std::string diagnostics;
  EXPECT_FALSE(execute_captured(*cpp, code, diagnostics));
  expect_session_alive(*cpp, index);
}

TEST(Defects, OpenBlockGuardCountsBracesTheParserReceives) {
  std::string error;
  auto cpp = create(error);
  ASSERT_NE(cpp, nullptr) << error;
  std::string diagnostics;
  // A macro that opens a block: the input is unfinished only once expanded.
  ASSERT_TRUE(cpp->execute("#define OPEN_NS namespace n {\n"));
  EXPECT_FALSE(execute_captured(*cpp, "OPEN_NS", diagnostics));
  EXPECT_NE(diagnostics.find("expected '}'"), std::string::npos) << diagnostics;
  ASSERT_TRUE(cpp->execute("OPEN_NS int in_n = 1; }"));
  EXPECT_EQ(cpp->evaluate("n::in_n"), "(int) 1\n");

  // Braces that balance only after preprocessing are accepted: the other
  // #if alternative is never seen by the parser.
  EXPECT_TRUE(execute_captured(
      *cpp, "#if 1\nint alt() {\n#else\nint alt(int) {\n#endif\n  return 1; }", diagnostics))
      << diagnostics;
  EXPECT_EQ(cpp->evaluate("alt()"), "(int) 1\n");
  ASSERT_TRUE(cpp->execute("#define END_BLOCK }\n"));
  EXPECT_TRUE(execute_captured(*cpp, "namespace m { int v = 2; END_BLOCK", diagnostics))
      << diagnostics;
  EXPECT_EQ(cpp->evaluate("m::v"), "(int) 2\n");
  EXPECT_EQ(cpp->evaluate("1 + 1"), "(int) 2\n");
}

TEST(Defects, AddingAFileThatEndsInsideABlockFailsAndKeepsTheSession) {
  TemporaryProject project;
  const auto unclosed = project.write("open.cpp", "namespace n {\n");
  const auto balanced = project.write("balanced.cpp",
                                      "#define CLOSE_Q }\nnamespace q { int qv = 7; CLOSE_Q\n");
  CurrentDirectory directory(project.root());
  std::string error;
  auto cpp = create(error);
  ASSERT_NE(cpp, nullptr) << error;
  ::testing::internal::CaptureStderr();
  const auto failed = cpp->add_source(unclosed.string());
  const auto diagnostics = ::testing::internal::GetCapturedStderr();
  EXPECT_FALSE(failed.ok);
  EXPECT_TRUE(cpp->sources().empty());
  const std::string reported = diagnostics + failed.message;
  EXPECT_NE(reported.find("expected '}'"), std::string::npos) << reported;
  EXPECT_EQ(cpp->evaluate("40 + 2"), "(int) 42\n");
  const auto loaded = cpp->add_source(balanced.string());
  EXPECT_TRUE(loaded.ok) << loaded.message;
  EXPECT_EQ(cpp->evaluate("q::qv"), "(int) 7\n");
}

}  // namespace
}  // namespace example
