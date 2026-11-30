#include "pager.hpp"

#include <fcntl.h>
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>

#include "commands.hpp"

#ifdef __APPLE__
#include <crt_externs.h>
#else
extern char** environ;
#endif

namespace example {
namespace {

// Rows the text must leave free: the command line above it and the next prompt.
constexpr std::size_t kReservedRows = 2;

bool executable_file(const std::string& path) {
  return ::access(path.c_str(), X_OK) == 0;
}

// True unless the program that starts the command is certainly missing. Only a
// plain program name or path is checked; anything the shell must interpret is
// left to it.
bool program_available(const std::string& command) {
  const auto begin = command.find_first_not_of(" \t");
  if (begin == std::string::npos) return false;
  auto end = command.find_first_of(" \t", begin);
  if (end == std::string::npos) end = command.size();
  const std::string program = command.substr(begin, end - begin);
  if (program.find_first_of("\"'`$|&;<>()\\") != std::string::npos) return true;
  if (program.find('/') != std::string::npos) return executable_file(program);
  const char* path = std::getenv("PATH");
  std::string directories = path != nullptr ? path : "/usr/bin:/bin";
  for (std::size_t from = 0; from <= directories.size();) {
    auto colon = directories.find(':', from);
    if (colon == std::string::npos) colon = directories.size();
    const std::string directory = directories.substr(from, colon - from);
    if (executable_file((directory.empty() ? "." : directory) + '/' + program)) return true;
    from = colon + 1;
  }
  return false;
}

// Ignores a signal for the lifetime of the object, then puts back whatever
// handler was installed (the execution guard's, for SIGINT).
class IgnoredSignal {
 public:
  explicit IgnoredSignal(int signal) : signal_(signal) {
    struct sigaction ignore {};
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    installed_ = ::sigaction(signal_, &ignore, &previous_) == 0;
  }
  ~IgnoredSignal() {
    if (installed_) ::sigaction(signal_, &previous_, nullptr);
  }
  IgnoredSignal(const IgnoredSignal&) = delete;
  IgnoredSignal& operator=(const IgnoredSignal&) = delete;

 private:
  int signal_;
  bool installed_ = false;
  struct sigaction previous_ {};
};

class Descriptor {
 public:
  explicit Descriptor(int fd) : fd_(fd) {}
  ~Descriptor() { reset(); }
  Descriptor(const Descriptor&) = delete;
  Descriptor& operator=(const Descriptor&) = delete;
  int get() const { return fd_; }
  void reset() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
  }

 private:
  int fd_;
};

enum class Outcome { Shown, NotStarted };

// Feeds `text` to a pager started with `sh -c command` and waits for it.
Outcome run_pager(const std::string& command, const std::string& text) {
  int fds[2];
  if (::pipe(fds) != 0) return Outcome::NotStarted;
  Descriptor reader(fds[0]);
  Descriptor writer(fds[1]);
  posix_spawn_file_actions_t actions;
  if (posix_spawn_file_actions_init(&actions) != 0) return Outcome::NotStarted;
  posix_spawnattr_t attributes;
  if (posix_spawnattr_init(&attributes) != 0) {
    posix_spawn_file_actions_destroy(&actions);
    return Outcome::NotStarted;
  }
  // The pager is a program of its own: default handlers, nothing blocked.
  sigset_t defaults, none;
  sigemptyset(&defaults);
  sigemptyset(&none);
  for (const int signal : {SIGINT, SIGQUIT, SIGPIPE, SIGTSTP, SIGTTIN, SIGTTOU})
    sigaddset(&defaults, signal);
  posix_spawnattr_setsigdefault(&attributes, &defaults);
  posix_spawnattr_setsigmask(&attributes, &none);
  posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
  int code = posix_spawn_file_actions_adddup2(&actions, reader.get(), STDIN_FILENO);
  if (code == 0) code = posix_spawn_file_actions_addclose(&actions, reader.get());
  if (code == 0) code = posix_spawn_file_actions_addclose(&actions, writer.get());
  const char* argv[] = {"sh", "-c", command.c_str(), nullptr};
#ifdef __APPLE__
  char** environment = *_NSGetEnviron();
#else
  char** environment = environ;
#endif
  // Ctrl+C and Ctrl+\ reach every process of the foreground group. The pager
  // handles them; cpp-repl must neither unwind its command nor die, so it
  // ignores them while the pager runs, as system() does. A pager that quits
  // early closes the pipe: ignoring SIGPIPE turns that into an EPIPE error.
  IgnoredSignal interrupt(SIGINT);
  IgnoredSignal quit(SIGQUIT);
  IgnoredSignal broken_pipe(SIGPIPE);
  struct termios saved {};
  const bool have_terminal = ::tcgetattr(STDIN_FILENO, &saved) == 0;
  std::cout.flush();
  std::fflush(nullptr);
  pid_t child = -1;
  if (code == 0)
    code = posix_spawn(&child, "/bin/sh", &actions, &attributes, const_cast<char**>(argv),
                       environment);
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attributes);
  if (code != 0) return Outcome::NotStarted;
  reader.reset();
  for (std::size_t done = 0; done < text.size();) {
    const ssize_t count = ::write(writer.get(), text.data() + done, text.size() - done);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) break;  // EPIPE: the reader quit before the end
    done += static_cast<std::size_t>(count);
  }
  writer.reset();
  int status = 0;
  pid_t waited;
  do {
    waited = ::waitpid(child, &status, 0);
  } while (waited < 0 && errno == EINTR);
  if (have_terminal) {
    // A pager that was killed can leave the terminal in a mode of its own.
    IgnoredSignal background_write(SIGTTOU);
    ::tcsetattr(STDIN_FILENO, TCSADRAIN, &saved);
  }
  // 126 and 127: the shell could not run the command, so nothing was shown.
  if (waited == child && WIFEXITED(status) && (WEXITSTATUS(status) == 126 || WEXITSTATUS(status) == 127))
    return Outcome::NotStarted;
  return Outcome::Shown;
}

}  // namespace

std::optional<TerminalSize> terminal_size() {
  if (!::isatty(STDIN_FILENO) || !::isatty(STDOUT_FILENO)) return std::nullopt;
  const char* term = std::getenv("TERM");
  if (term == nullptr || std::strcmp(term, "dumb") == 0) return std::nullopt;
  struct winsize size {};
  if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) != 0 || size.ws_row == 0 || size.ws_col == 0)
    return std::nullopt;
  return TerminalSize{size.ws_row, size.ws_col};
}

std::size_t screen_rows(const std::string& text, std::size_t columns) {
  if (columns == 0) columns = 1;
  std::size_t rows = 0;
  std::size_t width = 0;
  for (std::size_t i = 0; i < text.size();) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c == '\n') {
      rows += std::max<std::size_t>(1, (width + columns - 1) / columns);
      width = 0;
      ++i;
    } else if (c == 0x1b && i + 1 < text.size() && text[i + 1] == '[') {
      i += 2;
      while (i < text.size() && (text[i] < 0x40 || text[i] > 0x7e)) ++i;
      ++i;
    } else if (c == '\t') {
      width = (width / 8 + 1) * 8;
      ++i;
    } else {
      if ((c & 0xC0) != 0x80) ++width;
      ++i;
    }
  }
  if (width > 0) rows += (width + columns - 1) / columns;
  return rows;
}

bool is_pageable(CommandKind kind) {
  switch (kind) {
    case CommandKind::Help:
    case CommandKind::Class:
    case CommandKind::Methods:
    case CommandKind::Fields:
    case CommandKind::Info:
    case CommandKind::Type:
    case CommandKind::Asm:
    case CommandKind::Ir:
    case CommandKind::Ast:
    case CommandKind::Symbols:
    case CommandKind::Hooks:
    case CommandKind::History:
    case CommandKind::Vars:
    case CommandKind::Libs:
    case CommandKind::LibInfo:
    case CommandKind::CompileOpts:
      return true;
    default:
      return false;
  }
}

std::string pager_command() {
  const char* configured = std::getenv("PAGER");
  std::string command = configured != nullptr ? configured : "less -FRX";
  const auto begin = command.find_first_not_of(" \t");
  if (begin == std::string::npos) return "";
  return program_available(command) ? command : "";
}

bool page_if_long(const std::string& text) {
  const auto size = terminal_size();
  if (!size || screen_rows(text, size->columns) + kReservedRows <= size->rows) return false;
  const std::string command = pager_command();
  if (command.empty()) return false;
  return run_pager(command, text) == Outcome::Shown;
}

}  // namespace example
