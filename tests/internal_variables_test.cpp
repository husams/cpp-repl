#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include "block_add.hpp"
#include "cpp_interpreter.hpp"

namespace example {
namespace {

namespace fs = std::filesystem;

// A variable without external linkage is one object for the whole session:
// every input, and the code of the file that declares it, must see the same
// storage. Clang emits such a variable again in each input's module.
class InternalVariables : public ::testing::Test {
 protected:
  void SetUp() override {
    cpp = CppInterpreter::create({}, error);
    ASSERT_TRUE(cpp) << error;
    auto pattern = (fs::temp_directory_path() / "internal-variables-XXXXXX").string();
    if (auto* created = mkdtemp(pattern.data())) root_ = fs::canonical(created);
    ASSERT_FALSE(root_.empty());
  }
  void TearDown() override {
    cpp.reset();
    std::error_code ignored;
    if (!root_.empty()) fs::remove_all(root_, ignored);
  }
  std::string write(const std::string& name, const std::string& text) {
    const auto path = root_ / name;
    fs::create_directories(path.parent_path());
    std::ofstream(path) << text;
    return path.string();
  }
  std::string value(const std::string& expression) {
    return cpp->evaluate(expression).value_or("<failed>");
  }

  std::string error;
  std::unique_ptr<CppInterpreter> cpp;
  fs::path root_;
};

TEST_F(InternalVariables, AnonymousNamespaceInsideANamespaceOfAnAddedFile) {
  const auto source = write("anon.cpp",
                            "namespace X {\n"
                            "namespace {\n"
                            "int x = 0;\n"
                            "}\n"
                            "int getx() { return x; }\n"
                            "void setx(int value) { x = value; }\n"
                            "}\n");
  const auto added = cpp->add_source(source);
  ASSERT_TRUE(added.ok) << added.message;
  EXPECT_EQ(value("X::x"), "(int) 0\n");
  ASSERT_TRUE(cpp->execute("X::x = 5;"));
  EXPECT_EQ(value("X::getx()"), "(int) 5\n");
  EXPECT_EQ(value("X::x"), "(int) 5\n");
  ASSERT_TRUE(cpp->execute("X::setx(9);"));
  EXPECT_EQ(value("X::x"), "(int) 9\n");
  ASSERT_TRUE(cpp->execute("int* where = &X::x;"));
  ASSERT_TRUE(cpp->execute("*where = 12;"));
  EXPECT_EQ(value("X::getx() + X::x"), "(int) 24\n");
}

TEST_F(InternalVariables, StaticAndAnonymousVariablesOfAnAddedFile) {
  const auto source = write("file.cpp",
                            "static int file_static = 1;\n"
                            "namespace { int file_anonymous = 2; }\n"
                            "namespace { namespace inner { long nested = 3; } }\n"
                            "int file_sum() { return file_static + file_anonymous + int(inner::nested); }\n");
  const auto added = cpp->add_source(source);
  ASSERT_TRUE(added.ok) << added.message;
  ASSERT_TRUE(cpp->execute("file_static = 10;"));
  ASSERT_TRUE(cpp->execute("file_anonymous = 20;"));
  ASSERT_TRUE(cpp->execute("inner::nested = 30;"));
  EXPECT_EQ(value("file_sum()"), "(int) 60\n");
  EXPECT_EQ(value("file_static + file_anonymous + int(inner::nested)"), "(int) 60\n");
}

TEST_F(InternalVariables, DefinedAtThePrompt) {
  ASSERT_TRUE(cpp->execute("static int counter = 1;"));
  ASSERT_TRUE(cpp->execute("counter = 11;"));
  EXPECT_EQ(value("counter"), "(int) 11\n");
  ASSERT_TRUE(cpp->execute("namespace { int hidden = 2; }"));
  ASSERT_TRUE(cpp->execute("hidden += 5;"));
  EXPECT_EQ(value("hidden"), "(int) 7\n");
  ASSERT_TRUE(cpp->execute(
      "namespace Y { namespace { int y = 3; } int gety() { return y; } }"));
  ASSERT_TRUE(cpp->execute("Y::y = 33;"));
  EXPECT_EQ(value("Y::y"), "(int) 33\n");
  EXPECT_EQ(value("Y::gety()"), "(int) 33\n");
  // First used by a later input than the one that declares it.
  ASSERT_TRUE(cpp->execute("static int late = 4;"));
  ASSERT_TRUE(cpp->execute("int read_late() { return late; }"));
  ASSERT_TRUE(cpp->execute("late = 40;"));
  EXPECT_EQ(value("read_late()"), "(int) 40\n");
}

TEST_F(InternalVariables, InitializerAndDestructorRunOnce) {
  ASSERT_TRUE(cpp->execute("#include <vector>\n"));
  ASSERT_TRUE(cpp->execute("int made = 0;"));
  ASSERT_TRUE(cpp->execute(
      "namespace { struct Probe { std::vector<int> items{1, 2, 3}; Probe() { ++made; } }; "
      "Probe probe; }"));
  EXPECT_EQ(value("int(probe.items.size())"), "(int) 3\n");
  ASSERT_TRUE(cpp->execute("probe.items.push_back(4);"));
  EXPECT_EQ(value("int(probe.items.size())"), "(int) 4\n");
  ASSERT_TRUE(cpp->execute("auto size_now = probe.items.size();"));
  EXPECT_EQ(value("int(size_now)"), "(int) 4\n");
  EXPECT_EQ(value("made"), "(int) 1\n");
}

TEST_F(InternalVariables, StaticDataMemberOfAClassInAnAnonymousNamespace) {
  ASSERT_TRUE(cpp->execute(
      "namespace { struct Tally { static int total; static inline int inlined = 1; }; "
      "int Tally::total = 0; }"));
  ASSERT_TRUE(cpp->execute("Tally::total = 3;"));
  ASSERT_TRUE(cpp->execute("Tally::inlined = 4;"));
  EXPECT_EQ(value("Tally::total + Tally::inlined"), "(int) 7\n");
}

TEST_F(InternalVariables, RedefinitionGetsItsOwnStorage) {
  ASSERT_TRUE(cpp->execute("static int level = 1;"));
  ASSERT_TRUE(cpp->execute("int old_level() { return level; }"));
  ASSERT_TRUE(cpp->execute("level = 5;"));
  ASSERT_TRUE(cpp->execute("static int level = 100;"));
  EXPECT_EQ(value("level"), "(int) 100\n");
  ASSERT_TRUE(cpp->execute("level = 7;"));
  EXPECT_EQ(value("level"), "(int) 7\n");
  EXPECT_EQ(value("old_level()"), "(int) 5\n");
}

TEST_F(InternalVariables, RejectedInputLeavesTheVariableUsable) {
  ASSERT_TRUE(cpp->execute("int never_defined();"));
  ASSERT_TRUE(cpp->execute("static int kept = 4;"));
  // The first module to define `kept` is undone with this input.
  EXPECT_FALSE(cpp->execute("kept = never_defined();"));
  ASSERT_TRUE(cpp->execute("kept = 6;"));
  EXPECT_EQ(value("kept"), "(int) 6\n");
  EXPECT_FALSE(cpp->execute("kept = never_defined();"));
  EXPECT_FALSE(cpp->execute("kept = ;"));
  EXPECT_EQ(value("kept"), "(int) 6\n");
}

TEST_F(InternalVariables, BlockAddKeepsOneObjectPerFile) {
  write("block/a.cpp",
        "namespace { int a_hits = 0; int calls = 0; }\n"
        "struct Tally { void hit() { ++a_hits; } int seen() const { return a_hits; } };\n"
        "int total_hits() { return a_hits; }\n"
        "int a_calls() { return ++calls; }\n");
  write("block/b.cpp",
        "namespace { int calls = 100; }\n"
        "int b_calls() { return ++calls; }\n");
  ASSERT_TRUE(cpp->add_source_block({(root_ / "block").string()}, {}).ok);
  // An inline member first compiled for the prompt uses the file's variable.
  ASSERT_TRUE(cpp->execute("Tally tally; tally.hit(); tally.hit();"));
  EXPECT_EQ(value("total_hits()"), "(int) 2\n");
  EXPECT_EQ(value("tally.seen()"), "(int) 2\n");
  // Two files that use one name still have a variable each.
  EXPECT_EQ(value("a_calls()"), "(int) 1\n");
  EXPECT_EQ(value("b_calls()"), "(int) 101\n");
  EXPECT_EQ(value("a_calls() + b_calls()"), "(int) 104\n");
}

TEST_F(InternalVariables, ReloadedFileStartsAgain) {
  const auto source = write("reload.cpp",
                            "namespace { int level = 1; }\n"
                            "int level_now() { return level; }\n");
  const auto added = cpp->add_source(source);
  ASSERT_TRUE(added.ok) << added.message;
  ASSERT_TRUE(cpp->execute("level = 5;"));
  EXPECT_EQ(value("level_now()"), "(int) 5\n");
  write("reload.cpp",
        "namespace { int level = 2; }\n"
        "int level_now() { return level * 10; }\n");
  const auto reloaded = cpp->reload_source(source);
  ASSERT_TRUE(reloaded.ok) << reloaded.message;
  EXPECT_EQ(value("level_now()"), "(int) 20\n");
  ASSERT_TRUE(cpp->execute("level = 3;"));
  EXPECT_EQ(value("level_now()"), "(int) 30\n");
  EXPECT_EQ(value("level"), "(int) 3\n");
}

}  // namespace
}  // namespace example
