#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "session_journal.hpp"
#include "session_state.hpp"

namespace example {
namespace {

namespace fs = std::filesystem;

// A scratch directory under the test environment's TMPDIR, plus a private HOME
// and XDG_STATE_HOME so no test touches the user's real state.
class StateFixture : public ::testing::Test {
 protected:
  void SetUp() override {
    const char* tmp = std::getenv("TMPDIR");
    root_ = fs::path(tmp != nullptr ? tmp : "/tmp") /
            ("cpp-repl-state-test-" + std::to_string(::getpid()) + "-" +
             ::testing::UnitTest::GetInstance()->current_test_info()->name());
    fs::remove_all(root_);
    fs::create_directories(root_ / "home");
    save("HOME");
    save("XDG_STATE_HOME");
    save("CPP_REPL_HISTORY_SIZE");
    ::setenv("HOME", (root_ / "home").c_str(), 1);
    ::unsetenv("XDG_STATE_HOME");
    ::unsetenv("CPP_REPL_HISTORY_SIZE");
  }
  void TearDown() override {
    for (const auto& entry : saved_) {
      if (entry.second.first)
        ::setenv(entry.first.c_str(), entry.second.second.c_str(), 1);
      else
        ::unsetenv(entry.first.c_str());
    }
    std::error_code ec;
    fs::remove_all(root_, ec);
  }
  void save(const char* name) {
    const char* value = std::getenv(name);
    saved_.emplace_back(name, std::make_pair(value != nullptr, std::string(value ? value : "")));
  }
  static void write(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << content;
  }
  static std::string read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }
  fs::path root_;
  std::vector<std::pair<std::string, std::pair<bool, std::string>>> saved_;
};

using SessionState = StateFixture;
using SessionJournalFile = StateFixture;

TEST_F(SessionState, StateRootFollowsXdgThenHome) {
  EXPECT_EQ(state_root(), root_ / "home" / ".local" / "state" / "cpp-repl");
  ::setenv("XDG_STATE_HOME", (root_ / "xdg").c_str(), 1);
  EXPECT_EQ(state_root(), root_ / "xdg" / "cpp-repl");
  ::setenv("XDG_STATE_HOME", "relative/path", 1);  // the specification says to ignore these
  EXPECT_EQ(state_root(), root_ / "home" / ".local" / "state" / "cpp-repl");
  ::unsetenv("HOME");
  EXPECT_TRUE(state_root().empty());
}

TEST_F(SessionState, HistoryGoesToTheStateDirectoryWithoutAProject) {
  const fs::path work = root_ / "work";
  fs::create_directories(work);
  const HistoryConfig config = history_config(work, std::nullopt);
  EXPECT_EQ(config.file, root_ / "home" / ".local" / "state" / "cpp-repl" / "history");
  EXPECT_EQ(config.legacy, work / ".replxx_history");
  EXPECT_EQ(config.limit, 1000u);
}

TEST_F(SessionState, HistoryGoesToTheNearestProjectDirectory) {
  const fs::path project = root_ / "project";
  fs::create_directories(project / ".cpp-repl");
  fs::create_directories(project / "src" / "deep");
  EXPECT_EQ(history_config(project / "src" / "deep", std::nullopt).file,
            project / ".cpp-repl" / "history");
}

TEST_F(SessionState, TheUserStartupDirectoryIsNotAProject) {
  fs::create_directories(root_ / "home" / ".cpp-repl");
  const fs::path work = root_ / "home" / "work";
  fs::create_directories(work);
  EXPECT_TRUE(find_project_directory(work).empty());
  EXPECT_EQ(history_config(work, std::nullopt).file,
            root_ / "home" / ".local" / "state" / "cpp-repl" / "history");
}

TEST_F(SessionState, HistoryLimitComesFromTheArgumentThenTheEnvironment) {
  const fs::path work = root_ / "work";
  fs::create_directories(work);
  EXPECT_EQ(history_config(work, std::nullopt).limit, 1000u);
  ::setenv("CPP_REPL_HISTORY_SIZE", "250", 1);
  EXPECT_EQ(history_config(work, std::nullopt).limit, 250u);
  EXPECT_EQ(history_config(work, 7).limit, 7u);
  ::setenv("CPP_REPL_HISTORY_SIZE", "many", 1);
  EXPECT_EQ(history_config(work, std::nullopt).limit, 1000u);
  EXPECT_EQ(parse_history_size("0"), std::optional<std::size_t>(0));
  EXPECT_FALSE(parse_history_size("-1"));
  EXPECT_FALSE(parse_history_size(""));
}

TEST_F(SessionState, JournalDirectoriesDifferPerWorkingDirectory) {
  const fs::path first = journal_directory(root_ / "a" / "same");
  const fs::path second = journal_directory(root_ / "b" / "same");
  EXPECT_NE(first, second);
  EXPECT_EQ(first.parent_path(), root_ / "home" / ".local" / "state" / "cpp-repl" / "sessions");
  EXPECT_EQ(first, journal_directory(root_ / "a" / "same"));
}

TEST_F(SessionState, PrivateDirectoriesAreCreatedForTheOwnerOnly) {
  std::string error;
  const fs::path directory = root_ / "x" / "y" / "z";
  ASSERT_TRUE(create_private_directory(directory, error)) << error;
  for (const fs::path& level : {root_ / "x", root_ / "x" / "y", directory}) {
    const auto permissions = fs::status(level).permissions();
    EXPECT_EQ(permissions & (fs::perms::group_all | fs::perms::others_all), fs::perms::none)
        << level;
  }
}

TEST(JournalText, EscapingRoundTrips) {
  const std::string text = "line one\nline\ttwo\\ \r\nend";
  const std::string escaped = escape_journal_text(text);
  EXPECT_EQ(escaped.find('\n'), std::string::npos);
  EXPECT_EQ(escaped.find('\t'), std::string::npos);
  EXPECT_EQ(unescape_journal_text(escaped), text);
  EXPECT_EQ(unescape_journal_text("trailing\\"), "trailing\\");
}

TEST_F(SessionJournalFile, MemoryOnlyJournalKeepsAcceptedInputs) {
  SessionJournal journal;
  EXPECT_FALSE(journal.attached());
  journal.begin({"int a = 1;", InputKind::Cpp, {}, 0, nullptr});
  EXPECT_TRUE(journal.running());
  journal.end(true, 1);
  journal.begin({"int broken(", InputKind::Cpp, {}, 0, nullptr});
  journal.end(false);
  journal.begin({"%lib x", InputKind::Command, {}, 0, nullptr});
  journal.end(true);
  ASSERT_EQ(journal.accepted().size(), 2u);
  EXPECT_EQ(journal.accepted()[0].text, "int a = 1;");
  EXPECT_EQ(journal.accepted()[0].units, 1u);
  EXPECT_EQ(journal.accepted()[1].kind, InputKind::Command);
  EXPECT_FALSE(journal.undo(3));
  EXPECT_TRUE(journal.undo(1));
  EXPECT_EQ(journal.accepted().size(), 1u);
}

TEST_F(SessionJournalFile, ScriptOmitsShellLines) {
  std::vector<JournalInput> inputs = {{"int a = 1;", InputKind::Cpp, {}, 0, nullptr},
                                      {"!rm -rf build", InputKind::Shell, {}, 0, nullptr},
                                      {"struct S {\n  int x;\n};", InputKind::Cpp, {}, 0, nullptr}};
  std::size_t omitted = 0;
  EXPECT_EQ(session_script(inputs, &omitted), "int a = 1;\nstruct S {\n  int x;\n};\n");
  EXPECT_EQ(omitted, 1u);
}

TEST_F(SessionJournalFile, CleanCloseLeavesNothingToRestore) {
  const fs::path directory = root_ / "journal";
  {
    SessionJournal journal;
    const auto attached = journal.attach(directory);
    ASSERT_TRUE(attached.attached) << attached.warning;
    EXPECT_FALSE(journal.interrupted());
    journal.begin({"int a = 1;", InputKind::Cpp, {}, 0, nullptr});
    journal.end(true, 1);
    EXPECT_NE(read(directory / "current.journal").find("int a = 1;"), std::string::npos);
  }
  EXPECT_FALSE(fs::exists(directory / "current.journal"));
  SessionJournal next;
  ASSERT_TRUE(next.attach(directory).attached);
  EXPECT_FALSE(next.interrupted());
}

TEST_F(SessionJournalFile, AnUnfinishedLiveFileBecomesTheInterruptedSession) {
  const fs::path directory = root_ / "journal";
  // What a session that died while running the third input leaves behind.
  write(directory / "current.journal",
        "cpp-repl-journal 1\ncwd /work\n"
        "Rc int a = 1;\nD ok\n"
        "Rk %add src/util.cpp\nM\t1\t120\t1700000000\tsrc/util.cpp\nD ok\n"
        "Rc int broken(\nD fail\n"
        "Rc struct S {\\n  int x;\\n};\nD ok\n"
        "U 1\n"
        "Rc while (true) {}\n"
        "Rc torn");  // no trailing newline: a torn write is dropped
  SessionJournal journal;
  const auto attached = journal.attach(directory);
  ASSERT_TRUE(attached.attached) << attached.warning;
  ASSERT_TRUE(journal.interrupted());
  const InterruptedSession& previous = *journal.interrupted();
  ASSERT_EQ(previous.inputs.size(), 2u);  // the undone struct is gone
  EXPECT_EQ(previous.inputs[0].text, "int a = 1;");
  EXPECT_EQ(previous.inputs[1].text, "%add src/util.cpp");
  ASSERT_EQ(previous.inputs[1].files.size(), 1u);
  EXPECT_EQ(previous.inputs[1].files[0].path, "src/util.cpp");
  EXPECT_EQ(previous.inputs[1].files[0].size, 120u);
  EXPECT_EQ(previous.failed, 1u);
  ASSERT_TRUE(previous.running);
  EXPECT_EQ(previous.running->text, "while (true) {}");
  EXPECT_TRUE(fs::exists(directory / "interrupted.journal"));
  // The new session starts from an empty live file.
  EXPECT_TRUE(journal.accepted().empty());
  journal.discard_interrupted();
  EXPECT_FALSE(fs::exists(directory / "interrupted.journal"));
  EXPECT_FALSE(journal.interrupted());
}

TEST_F(SessionJournalFile, AnInterruptedSessionSurvivesAnUneventfulRestart) {
  const fs::path directory = root_ / "journal";
  write(directory / "interrupted.journal", "cpp-repl-journal 1\ncwd /work\nRc int a = 1;\nD ok\n");
  {
    SessionJournal journal;
    ASSERT_TRUE(journal.attach(directory).attached);
    ASSERT_TRUE(journal.interrupted());
  }
  SessionJournal again;
  ASSERT_TRUE(again.attach(directory).attached);
  EXPECT_TRUE(again.interrupted()) << "only %restore-session or a newer crash may replace it";
}

TEST_F(SessionJournalFile, OnlyOneLiveSessionOwnsADirectory) {
  const fs::path directory = root_ / "journal";
  SessionJournal first;
  ASSERT_TRUE(first.attach(directory).attached);
  SessionJournal second;
  const auto attached = second.attach(directory);
  EXPECT_FALSE(attached.attached);
  EXPECT_NE(attached.warning.find("another cpp-repl"), std::string::npos);
  // The second session still keeps its inputs in memory.
  second.begin({"int b = 2;", InputKind::Cpp, {}, 0, nullptr});
  second.end(true, 1);
  EXPECT_EQ(second.accepted().size(), 1u);
  // And it did not disturb the first one's file.
  first.begin({"int a = 1;", InputKind::Cpp, {}, 0, nullptr});
  EXPECT_NE(read(directory / "current.journal").find("int a = 1;"), std::string::npos);
  EXPECT_EQ(read(directory / "current.journal").find("int b = 2;"), std::string::npos);
}

TEST_F(SessionJournalFile, FileStampsDetectChangedFiles) {
  const fs::path file = root_ / "source.cpp";
  write(file, "int x;\n");
  const FileStamp before = stamp_file(file.string());
  EXPECT_TRUE(before.exists);
  EXPECT_TRUE(same_file_state(before, stamp_file(file.string())));
  write(file, "int x; int y;\n");
  EXPECT_FALSE(same_file_state(before, stamp_file(file.string())));
  fs::remove(file);
  EXPECT_FALSE(stamp_file(file.string()).exists);
}

}  // namespace
}  // namespace example
