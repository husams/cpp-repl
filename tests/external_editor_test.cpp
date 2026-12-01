#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>

#include <gtest/gtest.h>
#include <unistd.h>

#include "commands.hpp"
#include "cpp_interpreter.hpp"
#include "session_commands.hpp"

namespace example {
namespace {

struct SavedEnvironment {
  const char* name;
  std::optional<std::string> value;
  explicit SavedEnvironment(const char* key) : name(key) {
    if (const char* old = std::getenv(key)) value = old;
  }
  ~SavedEnvironment() {
    if (value) setenv(name, value->c_str(), 1);
    else unsetenv(name);
  }
};

std::string quote(const std::string& value) {
  std::string result = "'";
  for (char c : value) result += c == '\'' ? "'\\''" : std::string(1, c);
  return result + "'";
}

class ExternalEditor : public ::testing::Test {
 protected:
  SavedEnvironment editor{"EDITOR"}, tmp{"TMP"};
  std::filesystem::path directory;
  std::unique_ptr<CppInterpreter> cpp;
  LibraryManager libraries;
  std::ostringstream output;

  void SetUp() override {
    std::string pattern = (std::filesystem::temp_directory_path() /
                           "cpp-repl-editor-test-XXXXXX").string();
    ASSERT_NE(mkdtemp(pattern.data()), nullptr);
    directory = pattern;
    // Exercise both argument and temporary path quoting.
    std::filesystem::create_directory(directory / "temp ' files");
    setenv("TMP", (directory / "temp ' files").c_str(), 1);
    std::string error;
    cpp = CppInterpreter::create({}, error);
    ASSERT_NE(cpp, nullptr) << error;
  }

  void TearDown() override {
    if (!directory.empty()) std::filesystem::remove_all(directory);
  }

  void script(const std::string& body) {
    const auto path = directory / "fake ' editor.sh";
    std::ofstream file(path);
    file << "[ \"$1\" = '--wait' ] || exit 81\nshift\n"
            "[ -f \"$1\" ] && [ ! -s \"$1\" ] || exit 82\n"
            "case \"$1\" in *.cpp) ;; *) exit 83 ;; esac\n"
         << body;
    const auto command = "/bin/sh " + quote(path.string()) + " --wait";
    setenv("EDITOR", command.c_str(), 1);
  }

  bool edit() {
    const auto result = execute_command(libraries, *cpp, parse_command("%edit"), output);
    EXPECT_TRUE(result.keep_running);
    EXPECT_TRUE(std::filesystem::is_empty(directory / "temp ' files"));
    return result.ok;
  }
};

TEST_F(ExternalEditor, ImportsMultilineCodeAndKeepsItAfterDeletion) {
  ASSERT_TRUE(cpp->execute("int editor_base = 40;"));
  script("cat > \"$1\" <<'CPP'\nint edited_value = editor_base + 2;\n"
         "int edited_function() {\n  return edited_value;\n}\nCPP\n");
  ASSERT_TRUE(edit()) << output.str();
  EXPECT_TRUE(cpp->sources().empty());
  EXPECT_EQ(cpp->evaluate("edited_function()"), "(int) 42\n");
  EXPECT_TRUE(cpp->execute("int after_edit = edited_function();"));
  EXPECT_EQ(cpp->evaluate("after_edit"), "(int) 42\n");
  script("printf 'int second_edit = edited_function() + 1;' > \"$1\"\n");
  ASSERT_TRUE(edit()) << output.str();
  EXPECT_EQ(cpp->evaluate("second_edit"), "(int) 43\n");
}

TEST_F(ExternalEditor, EmptyInputDoesNothing) {
  script(":\n");
  EXPECT_TRUE(edit());
  script("printf '  \\n\\t' > \"$1\"\n");
  EXPECT_TRUE(edit());
  EXPECT_TRUE(cpp->execute("int after_empty_editor = 42;"));
}

TEST_F(ExternalEditor, FailureDoesNotImportAndCleansUp) {
  script("printf 'int must_not_import = 1;' > \"$1\"\nexit 7\n");
  EXPECT_FALSE(edit());
  EXPECT_NE(output.str().find("exit status 7"), std::string::npos);
  EXPECT_TRUE(cpp->execute("int must_not_import = 42;"));
  EXPECT_EQ(cpp->evaluate("must_not_import"), "(int) 42\n");
}

TEST_F(ExternalEditor, MissingFileAndInvalidCodeLeaveSessionUsable) {
  script("rm \"$1\"\n");
  EXPECT_FALSE(edit());
  EXPECT_NE(output.str().find("cannot read"), std::string::npos);
  script("printf 'int broken = ;' > \"$1\"\n");
  EXPECT_FALSE(edit());
  EXPECT_TRUE(cpp->execute("int after_bad_edit = 42;"));
  EXPECT_EQ(cpp->evaluate("after_bad_edit"), "(int) 42\n");
}

TEST_F(ExternalEditor, IncompleteInputIsRejectedWithoutRunning) {
  const char* const saved[] = {
      "int open_fn() {\\n  return 1;\\n",
      "struct Open {\\n  int a;\\n",
      "!false;\\nint open_after_bang() {\\n",
  };
  for (const char* text : saved) {
    output.str("");
    script(std::string("printf '") + text + "' > \"$1\"\n");
    EXPECT_FALSE(edit()) << text;
    EXPECT_NE(output.str().find("incomplete C++ input"), std::string::npos)
        << text << "\n" << output.str();
  }
  EXPECT_TRUE(cpp->execute("int open_fn = 42;"));
  EXPECT_EQ(cpp->evaluate("open_fn"), "(int) 42\n");
}

TEST_F(ExternalEditor, MissingEditorAndTemporaryDirectoryReportErrors) {
  unsetenv("EDITOR");
  EXPECT_FALSE(edit());
  EXPECT_NE(output.str().find("EDITOR is not set"), std::string::npos);
  setenv("EDITOR", " \t", 1);
  EXPECT_FALSE(edit());
  setenv("EDITOR", "/nonexistent/cpp-repl-editor", 1);
  EXPECT_FALSE(edit());
  EXPECT_NE(output.str().find("exit status 127"), std::string::npos);
  script(":\n");
  setenv("TMP", (directory / "missing").c_str(), 1);
  EXPECT_FALSE(edit());
  EXPECT_NE(output.str().find("cannot create"), std::string::npos);
}

}  // namespace
}  // namespace example
