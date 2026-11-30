// Looking up a file in a large compilation database must not walk every entry.
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

#include <gtest/gtest.h>

#include "project_compilation_database.hpp"

namespace example {
namespace {

namespace fs = std::filesystem;

struct Project {
  fs::path root = fs::temp_directory_path() / ("cpp-repl-perf-db-" + std::to_string(getpid()));
  fs::path previous = fs::current_path();
  Project() {
    fs::remove_all(root);
    fs::create_directories(root / "src");
    fs::create_directories(root / "other");
  }
  ~Project() {
    std::error_code ignored;
    fs::current_path(previous, ignored);
    fs::remove_all(root, ignored);
  }
  void database(const std::string& entries) {
    std::ofstream(root / "compile_commands.json") << "[" << entries << "]\n";
    fs::current_path(root);
  }
  std::string entry(const std::string& file, const std::string& flags, const std::string& directory = "") const {
    return "{\"directory\": \"" + (directory.empty() ? root.string() : directory) + "\", \"file\": \"" +
           file + "\", \"command\": \"clang++ " + flags + " -c " + file + "\"}";
  }
};

// Clang may render -DNAME as one argument or as -D followed by NAME.
bool has_flag(const SourceCompileOptions& options, const std::string& flag) {
  const auto& arguments = options.arguments;
  for (std::size_t i = 0; i < arguments.size(); ++i) {
    if (arguments[i] == flag) return true;
    if (flag.rfind("-D", 0) == 0 && arguments[i] == "-D" && i + 1 < arguments.size() &&
        arguments[i + 1] == flag.substr(2))
      return true;
  }
  return false;
}

TEST(CompilationDatabaseIndexTest, ExactEntryBeatsSiblingsAndFirstDuplicateWins) {
  Project project;
  project.database(project.entry("src/other.cpp", "-DOTHER") + "," +
                   project.entry("src/exact.cpp", "-DFIRST") + "," +
                   project.entry("src/exact.cpp", "-DSECOND"));
  std::string error;
  const auto database = ProjectCompilationDatabase::load(error);
  ASSERT_NE(database, nullptr) << error;
  const auto exact = database->options_for((project.root / "src/exact.cpp").string());
  ASSERT_TRUE(exact);
  EXPECT_TRUE(has_flag(*exact, "-DFIRST"));
  EXPECT_FALSE(has_flag(*exact, "-DSECOND"));
  EXPECT_EQ(exact->source, (project.root / "src/exact.cpp").string());
}

TEST(CompilationDatabaseIndexTest, SiblingFallbackPrefersTheSameStemThenTheFirstByName) {
  Project project;
  project.database(project.entry("src/zeta.cpp", "-DZETA") + "," +
                   project.entry("src/alpha.cpp", "-DALPHA") + "," +
                   project.entry("src/widget.cc", "-DWIDGET_CC") + "," +
                   project.entry("src/data.txt", "-DNOT_CPP") + "," +
                   project.entry("other/neighbour.cpp", "-DOTHER_DIR"));
  std::string error;
  const auto database = ProjectCompilationDatabase::load(error);
  ASSERT_NE(database, nullptr) << error;
  // widget.hpp has no entry; widget.cc shares its stem.
  const auto header = database->options_for((project.root / "src/widget.hpp").string());
  ASSERT_TRUE(header);
  EXPECT_TRUE(has_flag(*header, "-DWIDGET_CC"));
  // No stem match: the first C++ sibling by name.
  const auto unrelated = database->options_for((project.root / "src/unrelated.hpp").string());
  ASSERT_TRUE(unrelated);
  EXPECT_TRUE(has_flag(*unrelated, "-DALPHA"));
  // Entries of other directories and non-C++ entries are not borrowed.
  EXPECT_FALSE(database->options_for((project.root / "nowhere/file.hpp").string()));
}

TEST(CompilationDatabaseIndexTest, LookupCostDoesNotGrowWithTheNumberOfEntries) {
  Project project;
  std::string entries;
  const int count = 4000;
  for (int i = 0; i < count; ++i) {
    if (i) entries += ",";
    entries += project.entry("src/file_" + std::to_string(i) + ".cpp", "-DFILE_ID=" + std::to_string(i));
  }
  project.database(entries);
  std::string error;
  const auto database = ProjectCompilationDatabase::load(error);
  ASSERT_NE(database, nullptr) << error;
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < count; i += 4) {
    const auto options = database->options_for((project.root / ("src/file_" + std::to_string(i) + ".cpp")).string());
    ASSERT_TRUE(options);
    ASSERT_TRUE(has_flag(*options, "-DFILE_ID=" + std::to_string(i)));
  }
  const double per_lookup =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() /
      (count / 4);
  // Normalising every entry for every lookup took several milliseconds each here.
  EXPECT_LT(per_lookup, 1.5);
}

}  // namespace
}  // namespace example
