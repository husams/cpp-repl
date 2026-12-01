#include <gtest/gtest.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>

#include "commands.hpp"
#include "cpp_interpreter.hpp"
#include "library_manager.hpp"
#include "session_commands.hpp"
#include "session_control.hpp"
#include "session_journal.hpp"

namespace example {
namespace {

namespace fs = std::filesystem;

// Runs inputs the way the prompt does, with the output of commands captured.
class SessionControl : public ::testing::Test {
 protected:
  void SetUp() override {
    std::string error;
    cpp_ = CppInterpreter::create({}, error);
    ASSERT_TRUE(cpp_) << error;
    const char* tmp = std::getenv("TMPDIR");
    directory_ = fs::path(tmp != nullptr ? tmp : "/tmp") /
                 ("cpp-repl-control-" + std::to_string(::getpid()) + "-" +
                  ::testing::UnitTest::GetInstance()->current_test_info()->name());
    fs::remove_all(directory_);
    fs::create_directories(directory_);
    session_context().journal = &journal_;
    session_context().reset = nullptr;
  }
  void TearDown() override {
    session_context().journal = nullptr;
    std::error_code ec;
    fs::remove_all(directory_, ec);
  }
  // Command output goes to std::cout, so capture it there.
  std::string run(const std::string& line, bool* ok = nullptr) {
    std::ostringstream captured;
    auto* old = std::cout.rdbuf(captured.rdbuf());
    const CommandResult result = run_input(libs_, *cpp_, line);
    std::cout.rdbuf(old);
    if (ok) *ok = result.ok;
    return captured.str();
  }
  std::string session(const std::string& line, bool* ok = nullptr) {
    // Session commands also work through execute_command, with the output given.
    std::ostringstream out;
    const CommandResult result = execute_command(libs_, *cpp_, parse_command(line), out);
    if (ok) *ok = result.ok;
    return out.str();
  }
  LibraryManager libs_;
  std::unique_ptr<CppInterpreter> cpp_;
  SessionJournal journal_;
  fs::path directory_;
};

TEST_F(SessionControl, AcceptedInputsAreListedAndFailuresAreNot) {
  run("int a = 1;");
  bool ok = true;
  run("int broken(", &ok);
  EXPECT_FALSE(ok);
  run("%set print_values = false");
  run("%libs");  // a query, not recorded
  run("a + 1");
  EXPECT_EQ(session("%history"),
            "   1  int a = 1;\n   2  %set print_values = false\n   3  a + 1\n");
  EXPECT_EQ(session("%history 1"),
            "(2 earlier inputs not shown; %history all lists every input)\n   3  a + 1\n");
  EXPECT_EQ(session("%history all"), session("%history"));
}

TEST_F(SessionControl, HistoryOfAnEmptySession) {
  EXPECT_EQ(session("%history"), "no accepted inputs\n");
}

TEST_F(SessionControl, TimeRunsTheInputAndReportsTheElapsedTime) {
  bool ok = false;
  const std::string text = session("%time int t = 6 * 7;", &ok);
  EXPECT_TRUE(ok);
  EXPECT_EQ(text.rfind("time: ", 0), 0u) << text;
  EXPECT_TRUE(text.find(" ms\n") != std::string::npos || text.find(" us\n") != std::string::npos ||
              text.find(" s\n") != std::string::npos)
      << text;
  EXPECT_EQ(cpp_->evaluate("t"), "(int) 42\n");
  session("%time nothing_here;", &ok);
  EXPECT_FALSE(ok);
  EXPECT_NE(session("%time %help", &ok).find("takes C++ input"), std::string::npos);
  EXPECT_FALSE(ok);
}

TEST_F(SessionControl, TimeIsRecordedAsThePlainInput) {
  run("%time int t = 3;");
  EXPECT_EQ(session("%history"), "   1  int t = 3;\n");
}

TEST_F(SessionControl, VarsListsUserVariablesOnly) {
  EXPECT_EQ(session("%vars"), "no variables defined\n");
  run("int counter = 3;");
  run("double ratio = 0.5;");
  run("namespace app { long depth = 2; }");
  run("int f() { return 1; }");
  run("int counter = 4;");  // redefined: listed once, current type
  EXPECT_EQ(session("%vars"), "long app::depth\nint counter\ndouble ratio\n");
}

TEST_F(SessionControl, SaveWritesAScriptThatSourceCanReplay) {
  run("int a = 5;");
  run("int twice(int x) { return 2 * x; }");
  run("!true");
  const std::string target = (directory_ / "saved.repl").string();
  bool ok = false;
  EXPECT_EQ(session("%save " + target, &ok), "saved 2 inputs to " + target + " (1 shell lines omitted)\n");
  EXPECT_TRUE(ok);
  EXPECT_NE(session("%save " + target, &ok).find("exists"), std::string::npos);
  EXPECT_FALSE(ok);
  EXPECT_TRUE(session("%save " + target + " --force", &ok).rfind("saved", 0) == 0);
  std::ifstream in(target);
  const std::string script((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  EXPECT_EQ(script, "int a = 5;\nint twice(int x) { return 2 * x; }\n");

  std::string error;
  auto fresh = CppInterpreter::create({}, error);
  ASSERT_TRUE(fresh) << error;
  LibraryManager other;
  std::ostringstream out;
  EXPECT_TRUE(execute_command(other, *fresh, parse_command("%source " + target), out).ok) << out.str();
  EXPECT_EQ(fresh->evaluate("twice(a)"), "(int) 10\n");
}

TEST_F(SessionControl, UndoRemovesDeclarationsAndAllowsRedeclaring) {
  run("int a = 1;");
  run("int b = 2;");
  run("int f() { return 1; }");
  bool ok = false;
  EXPECT_EQ(session("%undo", &ok), "undone: int f() { return 1; }\n");
  EXPECT_TRUE(ok);
  run("f()", &ok);
  EXPECT_FALSE(ok);
  EXPECT_EQ(session("%undo 2", &ok), "undone: int a = 1;\nundone: int b = 2;\n");
  run("a", &ok);
  EXPECT_FALSE(ok);
  EXPECT_TRUE(cpp_->execute("int a = 9;"));
  EXPECT_EQ(cpp_->evaluate("a"), "(int) 9\n");
  EXPECT_EQ(session("%history"), "no accepted inputs\n");
}

TEST_F(SessionControl, UndoOfAClassAllowsAnotherDefinition) {
  run("struct S { int x = 1; };");
  EXPECT_EQ(session("%undo"), "undone: struct S { int x = 1; };\n");
  run("struct S { int y = 2; };");
  EXPECT_EQ(cpp_->evaluate("S{}.y"), "(int) 2\n");
}

TEST_F(SessionControl, UndoRefusesWhatItCannotTakeBack) {
  bool ok = true;
  run("int a = 1;");
  run("a = 2;");
  EXPECT_NE(session("%undo", &ok).find("ran statements or an expression"), std::string::npos);
  EXPECT_FALSE(ok);
  EXPECT_EQ(cpp_->evaluate("a"), "(int) 2\n");

  run("int g() { return 1; }");
  run("int g() { return 2; }");
  EXPECT_NE(session("%undo", &ok).find("'g' was declared before"), std::string::npos);
  EXPECT_FALSE(ok);
  EXPECT_EQ(cpp_->evaluate("g()"), "(int) 2\n");

  run("%set keep_hints = true");
  EXPECT_NE(session("%undo", &ok).find("commands cannot be undone"), std::string::npos);

  run("#include <string>");
  EXPECT_NE(session("%undo", &ok).find("preprocessor directives"), std::string::npos);
}

TEST_F(SessionControl, UndoRefusesVariablesWhoseDestructorsRunAtExit) {
  run("#include <string>");
  run("std::string s = \"kept\";");
  bool ok = true;
  EXPECT_NE(session("%undo", &ok).find("has a destructor that runs at exit"), std::string::npos);
  EXPECT_FALSE(ok);
  EXPECT_EQ(cpp_->evaluate("s.size()"), "(unsigned long) 4\n");
  run("int computed = 6 * 7;");  // a constant initializer is fine
  EXPECT_EQ(session("%undo"), "undone: int computed = 6 * 7;\n");
  run("int runtime() { return 1; }");
  run("int value = runtime();");  // the initializer runs code
  EXPECT_NE(session("%undo", &ok).find("is initialized by running code"), std::string::npos);
  EXPECT_FALSE(ok);
}

TEST_F(SessionControl, UndoRefusesWhenTheSessionChangedBehindItsBack) {
  run("int a = 1;");
  EXPECT_TRUE(cpp_->execute("int hidden = 2;"));  // an input that bypassed the journal
  bool ok = true;
  EXPECT_NE(session("%undo", &ok).find("session changed since the last input"), std::string::npos);
  EXPECT_FALSE(ok);
}

TEST_F(SessionControl, UndoAfterAFailedInputStillWorks) {
  run("int a = 1;");
  run("int not valid;");
  EXPECT_EQ(session("%undo"), "undone: int a = 1;\n");
}

TEST_F(SessionControl, UndoCountIsChecked) {
  run("int a = 1;");
  bool ok = true;
  EXPECT_NE(session("%undo 5", &ok).find("only 1 accepted inputs"), std::string::npos);
  EXPECT_FALSE(ok);
}

// An editor (the EDITOR command) that fills the file it is given, or fails.
class FakeEditor {
 public:
  FakeEditor(const fs::path& directory, const std::string& body) {
    const fs::path script = directory / "editor.sh";
    std::ofstream(script) << "#!/bin/sh\n" << body << "\n";
    fs::permissions(script, fs::perms::owner_all);
    const char* old = std::getenv("EDITOR");
    had_ = old != nullptr;
    if (had_) old_ = old;
    ::setenv("EDITOR", script.c_str(), 1);
  }
  ~FakeEditor() {
    if (had_) ::setenv("EDITOR", old_.c_str(), 1);
    else ::unsetenv("EDITOR");
  }

 private:
  bool had_ = false;
  std::string old_;
};

TEST_F(SessionControl, EditedInputIsRecordedLikeTypedInput) {
  run("int edit_base = 40;");
  FakeEditor editor(directory_, "printf 'int edit_fn() { return 42; }\\n' > \"$1\"");
  bool ok = false;
  run("%edit", &ok);
  EXPECT_TRUE(ok);
  EXPECT_EQ(session("%history"), "   1  int edit_base = 40;\n   2  int edit_fn() { return 42; }\n");
  EXPECT_EQ(journal_.accepted().size(), 2u);
  EXPECT_EQ(journal_.accepted().back().kind, InputKind::Cpp);
  // %undo sees the edited input as the last one (an evaluation here would
  // add an input of its own and make %undo refuse).
  EXPECT_EQ(session("%undo", &ok), "undone: int edit_fn() { return 42; }\n");
  EXPECT_TRUE(ok);
  EXPECT_FALSE(cpp_->evaluate("edit_fn()").has_value()) << "the edited function is gone";
}

TEST_F(SessionControl, NamedEditIsRecordedAsItsTextNotAsTheCommand) {
  const fs::path file = directory_ / "named_edit.cpp";
  FakeEditor editor(directory_, "printf 'int named_edit_fn() { return 42; }\\n' > \"$1\"");
  bool ok = false;
  run("%edit " + file.string(), &ok);
  EXPECT_TRUE(ok);
  EXPECT_TRUE(fs::exists(file));
  EXPECT_EQ(session("%history"), "   1  int named_edit_fn() { return 42; }\n");
  EXPECT_EQ(journal_.accepted().back().kind, InputKind::Cpp);
}

TEST_F(SessionControl, FailedAndEmptyEditsAreNotRecorded) {
  bool ok = true;
  {
    FakeEditor editor(directory_, "printf 'int never_run = 1;' > \"$1\"\nexit 3");
    run("%edit", &ok);
    EXPECT_FALSE(ok);
  }
  {
    FakeEditor editor(directory_, ":");
    run("%edit", &ok);
    EXPECT_TRUE(ok);
  }
  {
    FakeEditor editor(directory_, "printf 'int broken_edit = ;' > \"$1\"");
    run("%edit", &ok);
    EXPECT_FALSE(ok);
  }
  EXPECT_EQ(session("%history"), "no accepted inputs\n");
}

TEST_F(SessionControl, EditIsRefusedWhenTheEditorCannotHaveTheTerminal) {
  FakeEditor editor(directory_, "printf 'int refused = 1;' > \"$1\"");
  session_context().external_editor = false;
  bool ok = true;
  const std::string text = run("%edit", &ok);
  session_context().external_editor = true;
  EXPECT_FALSE(ok);
  EXPECT_NE(text.find("%edit is not available with --json"), std::string::npos) << text;
  EXPECT_EQ(session("%history"), "no accepted inputs\n");
}

TEST_F(SessionControl, ResetNeedsATerminal) {
  bool ok = true;
  EXPECT_NE(session("%reset", &ok).find("needs a terminal"), std::string::npos);
  EXPECT_FALSE(ok);
  session_context().reset = [] { return std::string("cannot restart: test"); };
  EXPECT_EQ(session("%reset", &ok), "error: cannot restart: test\n");
  EXPECT_FALSE(ok);
}

TEST_F(SessionControl, ShellSubstitutionsAreRecordedAsTheTextThatRan) {
  run("%add-compile-opt ``printf -- -DJOURNALED=1``");
  EXPECT_EQ(session("%history"), "   1  %add-compile-opt -DJOURNALED=1\n");
}

TEST_F(SessionControl, RestoreReplaysWhatFinishedAndSkipsTheRest) {
  const fs::path journal_directory = directory_ / "journal";
  fs::create_directories(journal_directory);
  const fs::path source = directory_ / "util.cpp";
  std::ofstream(source) << "int util_value() { return 40; }\n";
  const FileStamp stamp = stamp_file(source.string());
  {
    std::ofstream live(journal_directory / "current.journal");
    live << "cpp-repl-journal 1\ncwd /work\n"
         << "Rc int base = 2;\nD ok\n"
         << "Rk %add " << source.string() << "\nM\t1\t" << stamp.size << '\t' << stamp.mtime << '\t'
         << source.string() << "\nD ok\n"
         << "Rc int never_defined(\nD fail\n"
         << "Rc int after = util_value() + base;\nD ok\n"
         << "Rs !echo should-not-run > " << (directory_ / "ran-shell").string() << "\nD ok\n"
         << "Rc crash_here();\n";
  }
  ASSERT_TRUE(journal_.attach(journal_directory).attached);
  ASSERT_TRUE(journal_.interrupted());
  std::ostringstream out;
  EXPECT_TRUE(restore_interrupted_session(libs_, *cpp_, out)) << out.str();
  EXPECT_EQ(cpp_->evaluate("after"), "(int) 42\n");
  EXPECT_FALSE(fs::exists(directory_ / "ran-shell")) << "shell lines are never replayed";
  const std::string text = out.str();
  EXPECT_NE(text.find("restoring 4 inputs"), std::string::npos) << text;
  EXPECT_NE(text.find("restored 3 inputs; 1 shell lines skipped; 1 inputs that had failed were not replayed"),
            std::string::npos) << text;
  EXPECT_NE(text.find("skipped the input that was running when the session ended: crash_here();"),
            std::string::npos) << text;
  EXPECT_FALSE(journal_.interrupted());
  // The replayed inputs are journaled again, so a second crash would lose nothing.
  EXPECT_EQ(journal_.accepted().size(), 3u);
}

TEST_F(SessionControl, RestoreReportsFilesThatChangedAndStopsAtTheFirstFailure) {
  const fs::path journal_directory = directory_ / "journal";
  fs::create_directories(journal_directory);
  const fs::path source = directory_ / "util.cpp";
  std::ofstream(source) << "int util_value() { return 1; }\n";
  const FileStamp stamp = stamp_file(source.string());
  std::ofstream(source) << "int util_value() { return 1; }\n// grown since it was recorded\n";
  {
    std::ofstream live(journal_directory / "current.journal");
    live << "cpp-repl-journal 1\ncwd /work\n"
         << "Rk %add " << source.string() << "\nM\t1\t" << stamp.size << '\t' << stamp.mtime << '\t'
         << source.string() << "\nD ok\n"
         << "Rc int uses_missing = missing_symbol + 1;\nD ok\n"
         << "Rc int later = 5;\nD ok\n";
  }
  ASSERT_TRUE(journal_.attach(journal_directory).attached);
  std::ostringstream out;
  EXPECT_FALSE(restore_interrupted_session(libs_, *cpp_, out));
  const std::string text = out.str();
  EXPECT_NE(text.find("warning: " + source.string() + " has changed"), std::string::npos) << text;
  EXPECT_NE(text.find("restore stopped at input 2 (int uses_missing = missing_symbol + 1;); 1 later inputs were not replayed"),
            std::string::npos)
      << text;
  EXPECT_TRUE(journal_.interrupted()) << "a partial restore keeps the interrupted session";
  EXPECT_FALSE(cpp_->evaluate("later"));
}

TEST_F(SessionControl, RestoreWithNothingToRestore) {
  ASSERT_TRUE(journal_.attach(directory_ / "journal").attached);
  std::ostringstream out;
  EXPECT_FALSE(restore_interrupted_session(libs_, *cpp_, out));
  EXPECT_EQ(out.str(), "no interrupted session to restore in this directory\n");
}

TEST_F(SessionControl, RunInputJournalsTheRunningInputBeforeItRuns) {
  ASSERT_TRUE(journal_.attach(directory_ / "journal").attached);
  run("int a = 1;");
  const std::string live = [&] {
    std::ifstream in(directory_ / "journal" / "current.journal");
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  }();
  EXPECT_NE(live.find("Rc int a = 1;\nD ok\n"), std::string::npos) << live;
}

}  // namespace
}  // namespace example
