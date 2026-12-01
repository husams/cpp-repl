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

  // An editor for a named file: unlike script(), the file may be missing or
  // already have text.
  void named_script(const std::string& body) {
    const auto path = directory / "fake ' editor.sh";
    std::ofstream file(path);
    file << "[ \"$1\" = '--wait' ] || exit 81\nshift\n" << body;
    const auto command = "/bin/sh " + quote(path.string()) + " --wait";
    setenv("EDITOR", command.c_str(), 1);
  }

  bool edit(const std::string& arguments = "") {
    const auto result =
        execute_command(libraries, *cpp, parse_command("%edit" + arguments), output);
    EXPECT_TRUE(result.keep_running);
    EXPECT_TRUE(std::filesystem::is_empty(directory / "temp ' files"));
    return result.ok;
  }

  static std::string read(const std::filesystem::path& path) {
    std::ifstream file(path);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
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

TEST_F(ExternalEditor, NamedFileIsCreatedRunAndKept) {
  ASSERT_TRUE(cpp->execute("int named_base = 40;"));
  const auto file = directory / "kept ' file.cpp";
  named_script("[ ! -e \"$1\" ] || exit 84\n"
               "printf 'int named_value() {\\n  return named_base + 2;\\n}\\n' > \"$1\"\n");
  ASSERT_TRUE(edit(" \"" + file.string() + "\"")) << output.str();
  EXPECT_EQ(output.str(), "");
  EXPECT_EQ(read(file), "int named_value() {\n  return named_base + 2;\n}\n");
  EXPECT_TRUE(cpp->sources().empty());
  EXPECT_EQ(cpp->evaluate("named_value()"), "(int) 42\n");
}

TEST_F(ExternalEditor, ExistingNamedFileIsOpenedWithItsText) {
  const auto file = directory / "existing.cpp";
  std::ofstream(file) << "int existing_value = 1;\n";
  named_script("grep -q 'existing_value = 1' \"$1\" || exit 85\n"
               "printf 'int existing_value = 41;\\n' > \"$1\"\n");
  ASSERT_TRUE(edit(" " + file.string())) << output.str();
  EXPECT_EQ(read(file), "int existing_value = 41;\n");
  EXPECT_EQ(cpp->evaluate("existing_value + 1"), "(int) 42\n");
  // Leaving the editor without a change runs the file as it is.
  std::ofstream(file) << "int unchanged_value = 42;\n";
  named_script(":\n");
  ASSERT_TRUE(edit(" " + file.string())) << output.str();
  EXPECT_EQ(cpp->evaluate("unchanged_value"), "(int) 42\n");
}

TEST_F(ExternalEditor, UnsavedOrEmptyNamedFileDoesNothing) {
  const auto file = directory / "unsaved.cpp";
  named_script(":\n");
  EXPECT_TRUE(edit(" " + file.string()));
  EXPECT_FALSE(std::filesystem::exists(file));
  named_script("printf ' \\n' > \"$1\"\n");
  EXPECT_TRUE(edit(" " + file.string()));
  EXPECT_TRUE(std::filesystem::exists(file)) << "an empty file the editor saved is kept";
  EXPECT_EQ(output.str(), "");
}

TEST_F(ExternalEditor, NamedFileIsKeptWhenTheInputIsNotRun) {
  const auto file = directory / "failed.cpp";
  named_script("printf 'int named_not_run = 1;' > \"$1\"\nexit 7\n");
  EXPECT_FALSE(edit(" " + file.string()));
  EXPECT_NE(output.str().find("exit status 7"), std::string::npos);
  EXPECT_EQ(read(file), "int named_not_run = 1;");
  named_script("printf 'int named_broken = ;' > \"$1\"\n");
  EXPECT_FALSE(edit(" " + file.string()));
  EXPECT_EQ(read(file), "int named_broken = ;");
  output.str("");
  named_script("printf 'int named_open() {\\n' > \"$1\"\n");
  EXPECT_FALSE(edit(" " + file.string()));
  EXPECT_NE(output.str().find("incomplete C++ input"), std::string::npos) << output.str();
  EXPECT_EQ(read(file), "int named_open() {\n");
  EXPECT_TRUE(cpp->execute("int named_not_run = 42;"));
  EXPECT_EQ(cpp->evaluate("named_not_run"), "(int) 42\n");
}

TEST_F(ExternalEditor, NamedDirectoryAndUnreadableFileReportErrors) {
  named_script("exit 86\n");
  EXPECT_FALSE(edit(" " + directory.string()));
  EXPECT_NE(output.str().find("is a directory"), std::string::npos) << output.str();
  EXPECT_EQ(output.str().find("exit status"), std::string::npos) << "the editor did not run";
  if (geteuid() != 0) {
    output.str("");
    const auto file = directory / "unreadable.cpp";
    named_script("printf 'int unreadable = 1;' > \"$1\"\nchmod 000 \"$1\"\n");
    EXPECT_FALSE(edit(" " + file.string()));
    EXPECT_NE(output.str().find("cannot read file"), std::string::npos) << output.str();
    EXPECT_TRUE(std::filesystem::exists(file));
  }
}

TEST_F(ExternalEditor, RelativeNamesUseTheWorkingDirectoryAndHome) {
  const auto old = std::filesystem::current_path();
  SavedEnvironment home{"HOME"};
  std::filesystem::current_path(directory);
  setenv("HOME", directory.c_str(), 1);
  // A leading '-' must reach the editor as a file, not as an option.
  named_script("[ \"$1\" = './-dash.cpp' ] || exit 87\n"
               "printf 'int dash_value = 42;\\n' > \"$1\"\n");
  EXPECT_TRUE(edit(" -dash.cpp")) << output.str();
  EXPECT_TRUE(std::filesystem::exists(directory / "-dash.cpp"));
  EXPECT_EQ(cpp->evaluate("dash_value"), "(int) 42\n");
  named_script("printf 'int home_value = 42;\\n' > \"$1\"\n");
  EXPECT_TRUE(edit(" ~/home.cpp")) << output.str();
  EXPECT_TRUE(std::filesystem::exists(directory / "home.cpp"));
  EXPECT_EQ(cpp->evaluate("home_value"), "(int) 42\n");
  std::filesystem::current_path(old);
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
