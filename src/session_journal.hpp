#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace example {

enum class InputKind {
  Cpp,      // C++ input
  Command,  // a %command that changes the session
  Shell,    // a ! line: recorded and listed, never replayed
};

// A file a command read, as it was when the command ran.
struct FileStamp {
  std::string path;  // as typed
  bool exists = false;
  std::uintmax_t size = 0;
  std::int64_t mtime = 0;  // seconds since the epoch
};

FileStamp stamp_file(const std::string& path);
bool same_file_state(const FileStamp& left, const FileStamp& right);

struct JournalInput {
  std::string text;  // as submitted, shell substitutions already expanded
  InputKind kind = InputKind::Cpp;
  std::vector<FileStamp> files;
  // Interpreter inputs this input added, for %undo; 0 when it added none or
  // the count is unknown.
  unsigned units = 0;
  // Identifies the interpreter input for %undo; null when it is not one.
  const void* unit = nullptr;
};

// What a previous session left behind.
struct InterruptedSession {
  std::filesystem::path file;
  std::vector<JournalInput> inputs;  // finished and accepted, in order
  std::optional<JournalInput> running;  // started and never finished: replay skips it
  std::size_t failed = 0;  // finished with an error: replay skips them
};

// The inputs a session accepted, in memory and optionally in a file.
//
// begin() writes the input to the file before it runs, end() records how it
// finished, so a crash leaves the running input as the last unfinished record
// and loses nothing before it. Records are appended with one write each; they
// survive the process dying but are not synced to disk.
class SessionJournal {
 public:
  SessionJournal() = default;
  ~SessionJournal();
  SessionJournal(const SessionJournal&) = delete;
  SessionJournal& operator=(const SessionJournal&) = delete;

  struct AttachResult {
    bool attached = false;
    std::string warning;  // empty unless the journal could not be used
  };
  // Backs the journal with files in `directory`. A session that ended without
  // close() left a live file there; it is kept as the interrupted session. Only
  // one process at a time holds a directory: another live session leaves this
  // one memory-only.
  AttachResult attach(const std::filesystem::path& directory);
  bool attached() const { return descriptor_ >= 0; }

  // The session a previous run left behind, if any.
  const std::optional<InterruptedSession>& interrupted() const { return interrupted_; }
  // Forgets it and removes its file (after a successful restore).
  void discard_interrupted();

  void begin(JournalInput input);
  // Finishes the input begun last. A successful input becomes accepted().
  void end(bool ok, unsigned units = 0, const void* unit = nullptr);
  // Removes the last `count` accepted inputs; false when fewer exist.
  bool undo(std::size_t count);
  const std::vector<JournalInput>& accepted() const { return accepted_; }
  bool running() const { return running_.has_value(); }

  // Ends the session cleanly: the live file is removed so the next start does
  // not offer a restore. Also done by the destructor.
  void close();

  static std::optional<InterruptedSession> read(const std::filesystem::path& file);

 private:
  void append(const std::string& record);

  std::vector<JournalInput> accepted_;
  std::optional<JournalInput> running_;
  std::optional<InterruptedSession> interrupted_;
  std::filesystem::path directory_;
  int descriptor_ = -1;
  int lock_ = -1;
  bool write_failed_ = false;
};

// The accepted inputs as a script `%source` can run: one input after another,
// shell lines omitted. `omitted` counts those lines.
std::string session_script(const std::vector<JournalInput>& inputs, std::size_t* omitted = nullptr);

// Journal records escape backslash, newline, carriage return and tab.
std::string escape_journal_text(const std::string& text);
std::string unescape_journal_text(const std::string& text);

}  // namespace example
