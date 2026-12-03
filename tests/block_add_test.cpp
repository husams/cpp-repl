#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "block_add.hpp"
#include "commands.hpp"
#include "cpp_interpreter.hpp"
#include "function_hooks.hpp"
#include "library_manager.hpp"
#include "session_commands.hpp"

namespace example {
namespace {

namespace fs = std::filesystem;

class Tree {
 public:
  Tree() {
    auto pattern = (fs::temp_directory_path() / "block-add-XXXXXX").string();
    if (auto* created = mkdtemp(pattern.data())) root_ = fs::canonical(created);
  }
  ~Tree() {
    std::error_code error;
    if (!root_.empty()) fs::remove_all(root_, error);
  }
  std::string write(const std::string& name, const std::string& text) {
    const auto path = root_ / name;
    fs::create_directories(path.parent_path());
    std::ofstream(path) << text;
    return path.string();
  }
  std::string path(const std::string& name = "") const { return (root_ / name).string(); }

 private:
  fs::path root_;
};

std::vector<std::string> names(const std::vector<std::string>& paths) {
  std::vector<std::string> result;
  for (const auto& path : paths) result.push_back(fs::path(path).filename().string());
  return result;
}

TEST(BlockAddSelection, ExpandsDirectoriesAndGlobsInSortedOrder) {
  Tree tree;
  tree.write("src/b.cpp", "");
  tree.write("src/a.cc", "");
  tree.write("src/c.cxx", "");
  tree.write("src/notes.txt", "");
  tree.write("src/api.hpp", "");
  tree.write("src/deep/d.cpp", "");
  tree.write("src/.hidden/e.cpp", "");
  BlockAddOptions options;
  auto flat = select_block_sources({tree.path("src")}, options, nullptr);
  EXPECT_EQ(names(flat.files), (std::vector<std::string>{"a.cc", "b.cpp", "c.cxx"}));
  EXPECT_TRUE(flat.errors.empty());
  options.recursive = true;
  auto deep = select_block_sources({tree.path("src")}, options, nullptr);
  EXPECT_EQ(names(deep.files), (std::vector<std::string>{"a.cc", "b.cpp", "c.cxx", "d.cpp"}));
  options.recursive = false;
  auto glob = select_block_sources({tree.path("src/*.cpp")}, options, nullptr);
  EXPECT_EQ(names(glob.files), (std::vector<std::string>{"b.cpp"}));
}

TEST(BlockAddSelection, KeepsExplicitOrderAndDropsDuplicates) {
  Tree tree;
  const auto b = tree.write("b.cpp", "");
  const auto a = tree.write("a.cpp", "");
  auto selection = select_block_sources({b, a, b}, BlockAddOptions{}, nullptr);
  EXPECT_EQ(names(selection.files), (std::vector<std::string>{"b.cpp", "a.cpp"}));
}

TEST(BlockAddSelection, ExcludesByRegexAndSkipsMain) {
  Tree tree;
  tree.write("lib.cpp", "int lib() { return 1; }\n");
  tree.write("lib_test.cpp", "int t() { return 2; }\n");
  tree.write("tool.cpp", "#include <cstdio>\nint main(int argc, char** argv) { return 0; }\n");
  BlockAddOptions options;
  options.exclude = "_test\\.cpp$";
  auto selection = select_block_sources({tree.path()}, options, nullptr);
  EXPECT_EQ(names(selection.files), (std::vector<std::string>{"lib.cpp"}));
  bool noted_main = false;
  for (const auto& note : selection.notes) noted_main |= note.find("defines main") != std::string::npos;
  EXPECT_TRUE(noted_main);
  options.with_main = true;
  EXPECT_EQ(names(select_block_sources({tree.path()}, options, nullptr).files),
            (std::vector<std::string>{"lib.cpp", "tool.cpp"}));
  options.exclude = "(";
  EXPECT_FALSE(select_block_sources({tree.path()}, options, nullptr).errors.empty());
}

TEST(BlockAddSelection, ReportsOperandsThatSelectNothing) {
  Tree tree;
  tree.write("empty/readme.txt", "");
  auto missing = select_block_sources({tree.path("nope.cpp")}, BlockAddOptions{}, nullptr);
  EXPECT_FALSE(missing.errors.empty());
  auto empty = select_block_sources({tree.path("empty")}, BlockAddOptions{}, nullptr);
  EXPECT_FALSE(empty.errors.empty());
  auto nomatch = select_block_sources({tree.path("*.cpp")}, BlockAddOptions{}, nullptr);
  EXPECT_FALSE(nomatch.errors.empty());
}

TEST(BlockAddSelection, FindsMainOnlyAtTopLevel) {
  Tree tree;
  EXPECT_TRUE(defines_main(tree.write("a.cpp", "int main() { return 0; }\n")));
  EXPECT_TRUE(defines_main(tree.write("b.cpp", "int main(int, char**)\n{\n  return 0;\n}\n")));
  EXPECT_TRUE(defines_main(tree.write("c.cpp", "auto main() -> int { return 0; }\n")));
  EXPECT_FALSE(defines_main(tree.write("d.cpp", "int main();\nint use() { return main(); }\n")));
  EXPECT_FALSE(defines_main(tree.write("e.cpp", "// int main() {}\nconst char* s = \"int main() {}\";\n")));
  EXPECT_FALSE(defines_main(tree.write("f.cpp", "struct S { int main() { return 1; } };\n")));
  EXPECT_FALSE(defines_main(tree.write("g.cpp", "int domain() { return 2; }\n")));
}

TEST(BlockAddCommand, ParsesOptionsAndLeavesPathsAlone) {
  auto cmd = parse_command(R"(%add src "my dir" --recursive --exclude "_test|_fuzz" --keep-going a.cpp)");
  EXPECT_TRUE(cmd.error.empty()) << cmd.error;
  ASSERT_EQ(cmd.paths.size(), 3u);
  EXPECT_EQ(cmd.paths[1].value, "my dir");
  EXPECT_EQ(cmd.paths[2].value, "a.cpp");
  ASSERT_EQ(cmd.add_flags.size(), 2u);
  EXPECT_EQ(cmd.add_flags[0].value, "--recursive");
  ASSERT_TRUE(cmd.add_exclude);
  EXPECT_EQ(cmd.add_exclude->value, "_test|_fuzz");
  EXPECT_FALSE(parse_command("%add --bogus").error.empty());
  EXPECT_FALSE(parse_command("%add src --exclude").error.empty());
  // A quoted word is always a path, even when it starts with dashes.
  const auto quoted = parse_command(R"(%add "--odd.cpp")");
  EXPECT_TRUE(quoted.error.empty());
  EXPECT_EQ(quoted.paths.size(), 1u);
  // A plain file still parses exactly as before.
  const auto plain = parse_command("%add a.cpp");
  EXPECT_TRUE(plain.add_flags.empty());
  EXPECT_FALSE(plain.add_exclude);
  EXPECT_FALSE(is_block_add({"a.cpp"}, BlockAddOptions{}));
  EXPECT_TRUE(is_block_add({"a.cpp", "b.cpp"}, BlockAddOptions{}));
  BlockAddOptions dry;
  dry.dry_run = true;
  EXPECT_TRUE(is_block_add({"a.cpp"}, dry));
}

class BlockAdd : public ::testing::Test {
 protected:
  void SetUp() override {
    cpp = CppInterpreter::create({}, error);
    ASSERT_TRUE(cpp) << error;
    // The scenarios below have no failing file unless a test says so, and the
    // trial child process is the default; tests of both modes are below.
  }
  BlockAddReport add(const std::vector<std::string>& operands, BlockAddOptions options = {}) {
    return cpp->add_source_block(operands, options);
  }
  void write_project(Tree& tree) {
    tree.write("proj/api.hpp", "#pragma once\nint helper(int x);\nint top(int x);\n");
    tree.write("proj/a_top.cpp",
               "#include \"api.hpp\"\nstatic int scale() { return 10; }\n"
               "int top(int x) { return helper(x) * scale(); }\n");
    tree.write("proj/b_helper.cpp",
               "#include \"api.hpp\"\nstatic int scale() { return 3; }\n"
               "int helper(int x) { return x + scale(); }\n");
  }
  std::string error;
  std::unique_ptr<CppInterpreter> cpp;
};

TEST_F(BlockAdd, LoadsFilesThatNeedEachOtherInAnyOrder) {
  Tree tree;
  write_project(tree);
  const auto report = add({tree.path("proj/a_top.cpp"), tree.path("proj/b_helper.cpp")});
  ASSERT_TRUE(report.ok) << report.failures.size();
  EXPECT_EQ(report.added.size(), 2u);
  // Each file calls its own static scale().
  EXPECT_EQ(cpp->evaluate("top(1)"), "(int) 40\n");
  EXPECT_EQ(cpp->sources().size(), 2u);
}

TEST_F(BlockAdd, ReverseOrderLoadsToo) {
  Tree tree;
  write_project(tree);
  const auto report = add({tree.path("proj/b_helper.cpp"), tree.path("proj/a_top.cpp")});
  ASSERT_TRUE(report.ok);
  EXPECT_EQ(cpp->evaluate("top(1)"), "(int) 40\n");
}

TEST_F(BlockAdd, DirectoryAndGlobSelectTheSameFiles) {
  Tree tree;
  write_project(tree);
  const auto report = add({tree.path("proj")});
  ASSERT_TRUE(report.ok);
  EXPECT_EQ(report.added.size(), 2u);
  EXPECT_EQ(cpp->evaluate("top(2)"), "(int) 50\n");
  auto second = CppInterpreter::create({}, error);
  ASSERT_TRUE(second) << error;
  ASSERT_TRUE(second->add_source_block({tree.path("proj/*.cpp")}, {}).ok);
  EXPECT_EQ(second->evaluate("top(2)"), "(int) 50\n");
}

TEST_F(BlockAdd, FilesThatCallEachOtherInBothDirectionsLoad) {
  Tree tree;
  tree.write("cycle/api.hpp", "#pragma once\nint even(int n);\nint odd(int n);\n");
  tree.write("cycle/even.cpp",
             "#include \"api.hpp\"\nnamespace { int calls = 0; }\n"
             "int even(int n) { ++calls; return n == 0 ? 1 : odd(n - 1); }\n"
             "int even_calls() { return calls; }\n");
  tree.write("cycle/odd.cpp",
             "#include \"api.hpp\"\nnamespace { int calls = 100; }\n"
             "int odd(int n) { ++calls; return n == 0 ? 0 : even(n - 1); }\n"
             "int odd_calls() { return calls; }\n");
  ASSERT_TRUE(add({tree.path("cycle")}).ok);
  EXPECT_EQ(cpp->evaluate("even(4)"), "(int) 1\n");
  // The anonymous-namespace counters are separate, one per file.
  EXPECT_EQ(cpp->evaluate("even_calls()"), "(int) 3\n");
  EXPECT_EQ(cpp->evaluate("odd_calls()"), "(int) 102\n");
}

TEST_F(BlockAdd, StaticInitializersRunInListOrder) {
  Tree tree;
  tree.write("init/a.cpp", "int order_log[4]; int order_n = 0;\nstatic int a = (order_log[order_n++] = 1);\n");
  tree.write("init/b.cpp", "extern int order_log[4]; extern int order_n;\n"
                           "static int b = (order_log[order_n++] = 2);\n");
  tree.write("init/c.cpp", "extern int order_log[4]; extern int order_n;\n"
                           "static int c = (order_log[order_n++] = 3);\n");
  ASSERT_TRUE(add({tree.path("init/a.cpp"), tree.path("init/c.cpp"), tree.path("init/b.cpp")}).ok);
  EXPECT_EQ(cpp->evaluate("order_log[0] * 100 + order_log[1] * 10 + order_log[2]"), "(int) 132\n");
}

TEST_F(BlockAdd, FailureRollsBackTheWholeBatch) {
  Tree tree;
  tree.write("mixed/api.hpp", "#pragma once\ninline int shared() { return 5; }\n");
  tree.write("mixed/a_ok.cpp", "#include <cstdint>\n#include \"api.hpp\"\nint a_value() { return shared(); }\n");
  tree.write("mixed/b_broken.cpp", "#include \"api.hpp\"\nint b_value() { return missing_name; }\n");
  tree.write("mixed/c_ok.cpp", "#include \"api.hpp\"\nint c_value() { return 3; }\n");
  ASSERT_TRUE(cpp->execute("int before = 41;"));
  const auto report = add({tree.path("mixed")});
  EXPECT_FALSE(report.ok);
  EXPECT_TRUE(report.rolled_back);
  ASSERT_EQ(report.failures.size(), 1u);
  EXPECT_NE(report.failures[0].file.find("b_broken.cpp"), std::string::npos);
  EXPECT_NE(report.failures[0].message.find("missing_name"), std::string::npos);
  EXPECT_TRUE(report.added.empty());
  EXPECT_TRUE(cpp->sources().empty());
  // The session is as it was: nothing from the batch is visible, earlier state
  // survives, and a header first included by the batch (here <cstdint>, whose
  // global typedefs Clang's own rollback would lose) can still be included.
  EXPECT_FALSE(cpp->evaluate("a_value()"));
  EXPECT_EQ(cpp->evaluate("before"), "(int) 41\n");
  ASSERT_TRUE(cpp->execute("#include <cstdint>\nuint8_t byte = 7;"));
  EXPECT_EQ(cpp->evaluate("byte"), "(unsigned char) 7\n");
  // After the broken file is fixed the same directory loads.
  tree.write("mixed/b_broken.cpp", "#include \"api.hpp\"\nint b_value() { return 2; }\n");
  const auto fixed = add({tree.path("mixed")});
  ASSERT_TRUE(fixed.ok);
  EXPECT_EQ(cpp->evaluate("a_value() + b_value() + c_value()"), "(int) 10\n");
}

TEST_F(BlockAdd, KeepGoingKeepsTheFilesThatLoad) {
  Tree tree;
  tree.write("mixed/api.hpp", "#pragma once\ninline int shared() { return 5; }\n");
  tree.write("mixed/a_ok.cpp", "#include \"api.hpp\"\nint a_value() { return shared(); }\n");
  tree.write("mixed/b_broken.cpp", "#include \"api.hpp\"\nint b_value() { return missing_name; }\n");
  tree.write("mixed/c_needs_b.cpp", "int b_value();\nint c_value() { return b_value() + 1; }\n");
  tree.write("mixed/d_ok.cpp", "#include \"api.hpp\"\nint d_value() { return 4; }\n");
  BlockAddOptions options;
  options.keep_going = true;
  const auto report = add({tree.path("mixed")}, options);
  EXPECT_FALSE(report.ok);
  EXPECT_FALSE(report.rolled_back);
  EXPECT_EQ(report.added.size(), 2u);
  EXPECT_EQ(report.failures.size(), 2u);  // the broken file, and the one that needs it
  EXPECT_EQ(cpp->evaluate("a_value() + d_value()"), "(int) 9\n");
  EXPECT_EQ(cpp->sources().size(), 2u);
}

TEST_F(BlockAdd, MocksReachCallersInFilesAddedBeforeTheDefinition) {
  Tree tree;
  tree.write("hook/a_calls.cpp", "int target();\nint a_call() { return target() + 1; }\n");
  tree.write("hook/b_defines.cpp", "int target() { return 5; }\nint b_call() { return target() * 2; }\n");
  ASSERT_TRUE(add({tree.path("hook")}).ok);
  EXPECT_EQ(cpp->evaluate("a_call() + b_call()"), "(int) 16\n");
  ASSERT_TRUE(cpp->set_hook(HookKind::Mock, "target()", "return 99;", error)) << error;
  EXPECT_EQ(cpp->evaluate("a_call()"), "(int) 100\n");
  EXPECT_EQ(cpp->evaluate("b_call()"), "(int) 198\n");
}

TEST_F(BlockAdd, ASetOfFilesCanBeAddedAgainAfterAnInitializerFaulted) {
  Tree tree;
  tree.write("fault/a.cpp", "int a_ok() { return 1; }\n");
  tree.write("fault/b.cpp", "int* null_pointer = nullptr;\nint boom = *null_pointer;\n");
  const auto first = add({tree.path("fault")});
  EXPECT_FALSE(first.ok);
  EXPECT_TRUE(cpp->sources().empty());
  EXPECT_FALSE(cpp->evaluate("a_ok()"));
  tree.write("fault/b.cpp", "int fine = 2;\n");
  ASSERT_TRUE(add({tree.path("fault")}).ok);
  EXPECT_EQ(cpp->evaluate("a_ok() + fine"), "(int) 3\n");
}

TEST_F(BlockAdd, TrialPassCanBeSkipped) {
  Tree tree;
  write_project(tree);
  BlockAddOptions options;
  options.no_probe = true;
  const auto report = add({tree.path("proj")}, options);
  ASSERT_TRUE(report.ok);
  EXPECT_EQ(cpp->evaluate("top(1)"), "(int) 40\n");
}

TEST_F(BlockAdd, WithoutTheTrialPassAFailureStillRollsBack) {
  Tree tree;
  tree.write("mixed/api.hpp", "#pragma once\ninline int shared() { return 5; }\n");
  // File-local names (hidden between files) must not trip the undo.
  tree.write("mixed/a_ok.cpp",
             "#include <string>\n#include \"api.hpp\"\nusing namespace std;\n"
             "namespace { int base = 3; struct Local { int v = 1; }; }\nstatic int twice() { return 2; }\n"
             "int a_value() { Local l; return shared() + base - 3 + l.v - 1 + twice() - 2; }\n");
  tree.write("mixed/b_unresolved.cpp", "int nowhere(int);\nint b_value() { return nowhere(1); }\n");
  BlockAddOptions options;
  options.no_probe = true;
  const auto report = add({tree.path("mixed")}, options);
  EXPECT_TRUE(report.rolled_back);
  ASSERT_EQ(report.failures.size(), 1u);
  EXPECT_NE(report.failures[0].message.find("nowhere"), std::string::npos);
  EXPECT_TRUE(cpp->sources().empty());
  EXPECT_FALSE(cpp->evaluate("a_value()"));
  // The header the batch parsed is parsed again by a later add.
  ASSERT_TRUE(cpp->add_source(tree.path("mixed/a_ok.cpp")).ok);
  EXPECT_EQ(cpp->evaluate("a_value()"), "(int) 5\n");
}

TEST_F(BlockAdd, WithoutTheTrialPassKeepGoingParsesTheFilesThatResolveAgain) {
  Tree tree;
  tree.write("mixed/a_ok.cpp", "int a_value() { return 1; }\n");
  tree.write("mixed/b_unresolved.cpp", "int nowhere(int);\nint b_value() { return nowhere(1); }\n");
  tree.write("mixed/c_ok.cpp", "int c_value() { return 3; }\n");
  BlockAddOptions options;
  options.no_probe = true;
  options.keep_going = true;
  const auto report = add({tree.path("mixed")}, options);
  EXPECT_FALSE(report.ok);
  EXPECT_EQ(report.added.size(), 2u);
  EXPECT_EQ(cpp->evaluate("a_value() + c_value()"), "(int) 4\n");
}

TEST_F(BlockAdd, DryRunChangesNothing) {
  Tree tree;
  write_project(tree);
  BlockAddOptions options;
  options.dry_run = true;
  const auto report = add({tree.path("proj")}, options);
  EXPECT_TRUE(report.ok);
  EXPECT_FALSE(report.plan.empty());
  EXPECT_TRUE(report.added.empty());
  EXPECT_TRUE(cpp->sources().empty());
  EXPECT_FALSE(cpp->evaluate("top(1)"));
}

TEST_F(BlockAdd, UnreadableIncludesAreRejectedBeforeTheyReachTheParser) {
  Tree tree;
  tree.write("gone/a.cpp", "#include <block_add_no_such_header.h>\nint a() { return 1; }\n");
  tree.write("gone/b.cpp", "int b() { return 2; }\n");
  BlockAddOptions options;
  options.keep_going = true;
  const auto report = add({tree.path("gone")}, options);
  ASSERT_EQ(report.failures.size(), 1u);
  EXPECT_NE(report.failures[0].message.find("block_add_no_such_header.h"), std::string::npos);
  EXPECT_EQ(report.added.size(), 1u);
  EXPECT_EQ(cpp->evaluate("b()"), "(int) 2\n");
}

TEST_F(BlockAdd, ReloadsOneFileOfABatchAndListsEveryFile) {
  Tree tree;
  tree.write("live/api.hpp", "#pragma once\nint get_a();\nint get_b();\n");
  const auto a = tree.write("live/a.cpp", "#include \"api.hpp\"\nnamespace { int v = 1; }\nint get_a() { return v; }\n");
  const auto b = tree.write("live/b.cpp", "#include \"api.hpp\"\nnamespace { int v = 2; }\nint get_b() { return v; }\n");
  ASSERT_TRUE(add({tree.path("live")}).ok);
  EXPECT_EQ(cpp->sources(), (std::vector<std::string>{a, b}));
  tree.write("live/a.cpp", "#include \"api.hpp\"\nnamespace { int v = 11; }\nint get_a() { return v; }\n");
  const auto reloaded = cpp->reload_source(a);
  ASSERT_TRUE(reloaded.ok) << reloaded.message;
  EXPECT_EQ(cpp->evaluate("get_a()"), "(int) 11\n");
  EXPECT_EQ(cpp->evaluate("get_b()"), "(int) 2\n");
  // Both files can be reloaded again, although both define the same name.
  tree.write("live/b.cpp", "#include \"api.hpp\"\nnamespace { int v = 22; }\nint get_b() { return v; }\n");
  ASSERT_TRUE(cpp->reload_source(b).ok);
  EXPECT_EQ(cpp->evaluate("get_b()"), "(int) 22\n");
  EXPECT_EQ(cpp->evaluate("get_a()"), "(int) 11\n");
}

// The names a file declares without external linkage are hidden from the
// other files, and visible at the prompt once the batch is added.
TEST_F(BlockAdd, FileLocalNamesAreVisibleAtThePrompt) {
  Tree tree;
  tree.write("local/a.cpp",
             "namespace X {\nnamespace {\nint x = 0;\n}\nint getx() { return x; }\n}\n"
             "static int a_scale() { return 10; }\n"
             "namespace { struct Local { int v = 7; }; enum Shade { dark = 4 }; }\n"
             "using Count = long;\n"
             "int a_value() { return a_scale() + Local().v + dark + int(sizeof(Count)); }\n");
  tree.write("local/b.cpp",
             "namespace X {\nnamespace {\nint y = 5;\n}\nint gety() { return y; }\n}\n"
             "static const int b_limit = 3;\n"
             "int b_value() { return b_limit; }\n");
  ASSERT_TRUE(add({tree.path("local")}).ok);
  EXPECT_EQ(cpp->evaluate("X::x"), "(int) 0\n");
  ASSERT_TRUE(cpp->execute("X::x = 5;"));
  EXPECT_EQ(cpp->evaluate("X::getx()"), "(int) 5\n");
  EXPECT_EQ(cpp->evaluate("X::x + X::y"), "(int) 10\n");
  ASSERT_TRUE(cpp->execute("X::y = 6;"));
  EXPECT_EQ(cpp->evaluate("X::gety()"), "(int) 6\n");
  EXPECT_EQ(cpp->evaluate("a_scale() + b_limit"), "(int) 13\n");
  EXPECT_EQ(cpp->evaluate("Local().v + dark"), "(int) 11\n");
  EXPECT_EQ(cpp->evaluate("int(sizeof(Count))"), "(int) 8\n");
}

TEST_F(BlockAdd, ANameTwoFilesDeclareIsAmbiguousAtThePrompt) {
  Tree tree;
  write_project(tree);
  tree.write("proj/c_only.cpp", "static int only_here() { return 6; }\nint c_value() { return only_here(); }\n");
  ASSERT_TRUE(add({tree.path("proj")}).ok);
  // Both a_top.cpp and b_helper.cpp define a static scale().
  EXPECT_FALSE(cpp->evaluate("scale()"));
  EXPECT_EQ(cpp->evaluate("only_here()"), "(int) 6\n");
  // As after a plain add, the prompt cannot define a name a file already uses.
  EXPECT_FALSE(cpp->execute("int only_here() { return 99; }"));
  EXPECT_EQ(cpp->evaluate("only_here() + top(1)"), "(int) 46\n");
}

TEST_F(BlockAdd, FileLocalNamesStayHiddenFromLaterSourceFiles) {
  Tree tree;
  tree.write("first/a.cpp", "static int scale() { return 10; }\nnamespace { int hits = 1; }\n"
                            "int a_value() { return scale() + hits; }\n");
  tree.write("first/b.cpp", "static int b_tag = 2;\nint b_value() { return b_tag; }\n");
  ASSERT_TRUE(add({tree.path("first")}).ok);
  // Calling a file's function from the prompt compiles it again there; the
  // files below must still call their own function of that name.
  EXPECT_EQ(cpp->evaluate("scale() + hits"), "(int) 11\n");
  // A second batch, a plain add and a file that fails each declare the names again.
  tree.write("second/c.cpp", "namespace { int hits = 100; }\nstatic int scale() { return 7; }\n"
                             "int c_value() { return hits + scale() - 7; }\n");
  tree.write("second/d.cpp", "int d_value() { return 4; }\n");
  ASSERT_TRUE(add({tree.path("second")}).ok);
  EXPECT_EQ(cpp->evaluate("c_value() + d_value()"), "(int) 104\n");
  const auto plain = cpp->add_source(tree.write(
      "plain.cpp", "static int scale() { return 3; }\nint plain_value() { return scale(); }\n"));
  ASSERT_TRUE(plain.ok) << plain.message;
  EXPECT_EQ(cpp->evaluate("plain_value()"), "(int) 3\n");
  EXPECT_FALSE(cpp->add_source(tree.write("bad.cpp", "static int scale() { return missing_name; }\n")).ok);
  EXPECT_EQ(cpp->evaluate("a_value()"), "(int) 11\n");
  // The first batch's names are back at the prompt after each of them.
  EXPECT_EQ(cpp->evaluate("b_value() + a_value()"), "(int) 13\n");
  EXPECT_FALSE(cpp->evaluate("hits"));  // first/a.cpp and second/c.cpp
  EXPECT_EQ(cpp->evaluate("a_value() + c_value()"), "(int) 111\n");
  // A variable the prompt hides behind a type of the same name stays hidden
  // when the next source file is added.
  ASSERT_TRUE(cpp->execute("struct b_tag { int v = 6; };"));
  ASSERT_TRUE(cpp->add_source(tree.write("more.cpp", "int more_value() { return 5; }\n")).ok);
  EXPECT_EQ(cpp->evaluate("b_tag().v + more_value()"), "(int) 11\n");
}

TEST_F(BlockAdd, ReloadedBatchFileExposesItsNewNames) {
  Tree tree;
  const auto a = tree.write("live/a.cpp", "namespace { int level = 1; int gone = 8; }\n"
                                          "int level_now() { return level + gone - 8; }\n");
  tree.write("live/b.cpp", "namespace { int other = 2; }\nint other_now() { return other; }\n");
  ASSERT_TRUE(add({tree.path("live")}).ok);
  ASSERT_TRUE(cpp->execute("level = 5;"));
  EXPECT_EQ(cpp->evaluate("level_now() + gone"), "(int) 13\n");
  // A reload that fails leaves the names as they were.
  tree.write("live/a.cpp", "namespace { int level = missing_name; }\n");
  EXPECT_FALSE(cpp->reload_source(a).ok);
  EXPECT_EQ(cpp->evaluate("level + other"), "(int) 7\n");
  tree.write("live/a.cpp", "namespace { int level = 2; int extra = 9; }\n"
                           "int level_now() { return level * 10; }\n");
  const auto reloaded = cpp->reload_source(a);
  ASSERT_TRUE(reloaded.ok) << reloaded.message;
  EXPECT_EQ(cpp->evaluate("level + extra + other"), "(int) 13\n");
  ASSERT_TRUE(cpp->execute("level = 3;"));
  EXPECT_EQ(cpp->evaluate("level_now()"), "(int) 30\n");
  EXPECT_FALSE(cpp->evaluate("gone"));
}

TEST_F(BlockAdd, WhatAFileImportsStaysWithTheFile) {
  Tree tree;
  tree.write("imports/api.hpp", "#pragma once\nnamespace lib { inline int item() { return 4; } }\n");
  tree.write("imports/a.cpp", "#include \"api.hpp\"\nusing namespace lib;\nnamespace short_name = lib;\n"
                              "int a_item() { return item() + short_name::item(); }\n");
  tree.write("imports/b.cpp", "#include \"api.hpp\"\nusing lib::item;\nint b_item() { return item(); }\n");
  ASSERT_TRUE(add({tree.path("imports")}).ok);
  EXPECT_EQ(cpp->evaluate("a_item() + b_item() + lib::item()"), "(int) 16\n");
  EXPECT_FALSE(cpp->evaluate("item()"));
  EXPECT_FALSE(cpp->evaluate("short_name::item()"));
}

TEST_F(BlockAdd, AlreadyAddedFilesAreNotAddedAgain) {
  Tree tree;
  write_project(tree);
  ASSERT_TRUE(add({tree.path("proj")}).ok);
  const auto again = add({tree.path("proj")});
  EXPECT_TRUE(again.ok);
  EXPECT_EQ(again.total, 0u);
  EXPECT_FALSE(again.notes.empty());
  EXPECT_EQ(cpp->sources().size(), 2u);
}

TEST_F(BlockAdd, TheAddCommandRunsBlocksAndKeepsSingleFilesAsTheyWere) {
  Tree tree;
  write_project(tree);
  LibraryManager libraries;
  std::ostringstream output;
  const auto first = execute_command(libraries, *cpp,
      parse_command("%add \"" + tree.path("proj") + "\""), output);
  EXPECT_TRUE(first.ok) << output.str();
  EXPECT_NE(output.str().find("added 2 of 2 files"), std::string::npos) << output.str();
  std::ostringstream single;
  auto second = CppInterpreter::create({}, error);
  ASSERT_TRUE(second) << error;
  const auto one = execute_command(libraries, *second,
      parse_command("%add \"" + tree.path("proj/b_helper.cpp") + "\""), single);
  EXPECT_TRUE(one.ok);
  EXPECT_NE(single.str().find("added: "), std::string::npos) << single.str();
}

}  // namespace
}  // namespace example
