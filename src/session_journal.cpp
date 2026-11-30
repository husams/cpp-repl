#include "session_journal.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <sstream>
#include <system_error>
#include <utility>

#include "library_manager.hpp"
#include "session_state.hpp"

namespace example {

namespace fs = std::filesystem;

namespace {

constexpr const char* kHeader = "cpp-repl-journal 1\n";

char kind_letter(InputKind kind) {
  return kind == InputKind::Cpp ? 'c' : kind == InputKind::Command ? 'k' : 's';
}

InputKind kind_from_letter(char letter) {
  return letter == 'c' ? InputKind::Cpp : letter == 'k' ? InputKind::Command : InputKind::Shell;
}

std::vector<std::string> split_tabs(const std::string& line) {
  std::vector<std::string> fields;
  std::size_t begin = 0;
  for (;;) {
    const std::size_t tab = line.find('\t', begin);
    if (tab == std::string::npos) {
      fields.push_back(line.substr(begin));
      return fields;
    }
    fields.push_back(line.substr(begin, tab - begin));
    begin = tab + 1;
  }
}

std::string stamp_record(const FileStamp& stamp) {
  return std::string("M\t") + (stamp.exists ? "1" : "0") + '\t' + std::to_string(stamp.size) + '\t' +
         std::to_string(stamp.mtime) + '\t' + escape_journal_text(stamp.path) + '\n';
}

}  // namespace

std::string escape_journal_text(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    switch (c) {
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default: out += c;
    }
  }
  return out;
}

std::string unescape_journal_text(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '\\' || i + 1 == text.size()) {
      out += text[i];
      continue;
    }
    switch (text[++i]) {
      case 'n': out += '\n'; break;
      case 'r': out += '\r'; break;
      case 't': out += '\t'; break;
      default: out += text[i];
    }
  }
  return out;
}

FileStamp stamp_file(const std::string& path) {
  FileStamp stamp;
  stamp.path = path;
  struct stat info {};
  if (::stat(expand_home(path).c_str(), &info) == 0 && S_ISREG(info.st_mode)) {
    stamp.exists = true;
    stamp.size = static_cast<std::uintmax_t>(info.st_size);
    stamp.mtime = static_cast<std::int64_t>(info.st_mtime);
  }
  return stamp;
}

bool same_file_state(const FileStamp& left, const FileStamp& right) {
  return left.exists == right.exists && left.size == right.size && left.mtime == right.mtime;
}

std::optional<InterruptedSession> SessionJournal::read(const fs::path& file) {
  std::ifstream input(file, std::ios::binary);
  if (!input) return std::nullopt;
  const std::string content((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
  InterruptedSession session;
  session.file = file;
  std::size_t begin = 0;
  bool header = false;
  for (;;) {
    const std::size_t end = content.find('\n', begin);
    if (end == std::string::npos) break;  // a torn last record is dropped
    const std::string line = content.substr(begin, end - begin);
    begin = end + 1;
    if (!header) {
      if (line.rfind("cpp-repl-journal ", 0) != 0) return std::nullopt;
      header = true;
      continue;
    }
    if (line.empty()) continue;
    switch (line[0]) {
      case 'R':
        if (line.size() >= 3) {
          JournalInput record;
          record.kind = kind_from_letter(line[1]);
          record.text = unescape_journal_text(line.substr(3));
          session.running = std::move(record);
        }
        break;
      case 'M': {
        const auto fields = split_tabs(line);
        if (session.running && fields.size() == 5) {
          FileStamp stamp;
          stamp.exists = fields[1] == "1";
          stamp.size = std::strtoull(fields[2].c_str(), nullptr, 10);
          stamp.mtime = std::strtoll(fields[3].c_str(), nullptr, 10);
          stamp.path = unescape_journal_text(fields[4]);
          session.running->files.push_back(std::move(stamp));
        }
        break;
      }
      case 'D':
        if (session.running) {
          if (line == "D ok")
            session.inputs.push_back(std::move(*session.running));
          else
            ++session.failed;
          session.running.reset();
        }
        break;
      case 'U': {
        std::size_t count = std::strtoull(line.c_str() + 1, nullptr, 10);
        while (count-- > 0 && !session.inputs.empty()) session.inputs.pop_back();
        break;
      }
      default:
        break;  // unknown records from a newer version are ignored
    }
  }
  if (!header) return std::nullopt;
  return session;
}

SessionJournal::~SessionJournal() { close(); }

SessionJournal::AttachResult SessionJournal::attach(const fs::path& directory) {
  AttachResult result;
  if (directory.empty()) {
    result.warning = "no state directory (HOME is not set); the session is not journaled";
    return result;
  }
  std::string error;
  if (!create_private_directory(directory, error)) {
    result.warning = "session journal disabled: " + error;
    return result;
  }
  const int lock = ::open((directory / "session.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (lock < 0) {
    result.warning = "session journal disabled: cannot open the lock file: " +
                     std::error_code(errno, std::generic_category()).message();
    return result;
  }
  if (::flock(lock, LOCK_EX | LOCK_NB) != 0) {
    ::close(lock);
    result.warning =
        "another cpp-repl is running in this directory; this session is not journaled";
    return result;
  }
  lock_ = lock;
  directory_ = directory;
  const fs::path live = directory / "current.journal";
  const fs::path kept = directory / "interrupted.journal";
  std::error_code ec;
  if (fs::exists(live, ec)) {
    const auto previous = read(live);
    if (previous && (!previous->inputs.empty() || previous->running || previous->failed != 0))
      fs::rename(live, kept, ec);
    else
      fs::remove(live, ec);
  }
  if (fs::exists(kept, ec)) {
    interrupted_ = read(kept);
    if (!interrupted_ || (interrupted_->inputs.empty() && !interrupted_->running)) {
      interrupted_.reset();
      fs::remove(kept, ec);
    }
  }
  descriptor_ = ::open(live.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0600);
  if (descriptor_ < 0) {
    result.warning = "session journal disabled: cannot write " + live.string() + ": " +
                     std::error_code(errno, std::generic_category()).message();
    ::close(lock_);
    lock_ = -1;
    return result;
  }
  std::error_code cwd_error;
  const std::string cwd = fs::current_path(cwd_error).string();
  append(std::string(kHeader) + "cwd " + escape_journal_text(cwd) + '\n');
  result.attached = true;
  return result;
}

void SessionJournal::discard_interrupted() {
  if (!interrupted_) return;
  std::error_code ec;
  fs::remove(interrupted_->file, ec);
  interrupted_.reset();
}

void SessionJournal::append(const std::string& record) {
  if (descriptor_ < 0 || write_failed_) return;
  const char* data = record.data();
  std::size_t left = record.size();
  while (left > 0) {
    const ssize_t written = ::write(descriptor_, data, left);
    if (written < 0) {
      if (errno == EINTR) continue;
      write_failed_ = true;  // a full disk must not stop the session
      return;
    }
    data += written;
    left -= static_cast<std::size_t>(written);
  }
}

void SessionJournal::begin(JournalInput input) {
  std::string record = std::string("R") + kind_letter(input.kind) + ' ' + escape_journal_text(input.text) + '\n';
  for (const FileStamp& stamp : input.files) record += stamp_record(stamp);
  append(record);
  running_ = std::move(input);
}

void SessionJournal::end(bool ok, unsigned units, const void* unit) {
  if (!running_) return;
  append(ok ? "D ok\n" : "D fail\n");
  if (ok) {
    running_->units = units;
    running_->unit = unit;
    accepted_.push_back(std::move(*running_));
  }
  running_.reset();
}

bool SessionJournal::undo(std::size_t count) {
  if (count > accepted_.size()) return false;
  accepted_.resize(accepted_.size() - count);
  append("U " + std::to_string(count) + '\n');
  return true;
}

void SessionJournal::close() {
  if (descriptor_ >= 0) {
    ::close(descriptor_);
    descriptor_ = -1;
    std::error_code ec;
    fs::remove(directory_ / "current.journal", ec);
  }
  if (lock_ >= 0) {
    ::close(lock_);
    lock_ = -1;
  }
}

std::string session_script(const std::vector<JournalInput>& inputs, std::size_t* omitted) {
  std::string script;
  std::size_t skipped = 0;
  for (const JournalInput& input : inputs) {
    if (input.kind == InputKind::Shell) {
      ++skipped;
      continue;
    }
    script += input.text;
    script += '\n';
  }
  if (omitted) *omitted = skipped;
  return script;
}

}  // namespace example
