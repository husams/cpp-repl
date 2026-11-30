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

}  // namespace
}  // namespace example
