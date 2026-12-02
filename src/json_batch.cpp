#include "json_batch.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <sstream>

#include "commands.hpp"
#include "cpp_interpreter.hpp"
#include "cpp_lexer.hpp"
#include "library_manager.hpp"
#include "session_control.hpp"
#include "startup_files.hpp"

namespace example {
namespace {

// Redirects one file descriptor into an unlinked temporary file and returns
// what was written when finished. Flushes the C and C++ streams around it so
// buffered output lands in the right input.
class Capture {
 public:
  explicit Capture(int fd) : fd_(fd) {
    flush();
    const char* tmp = std::getenv("TMPDIR");
    std::string pattern = std::string(tmp != nullptr && *tmp != '\0' ? tmp : "/tmp") + "/cpp-repl-json-XXXXXX";
    file_ = ::mkstemp(pattern.data());
    if (file_ >= 0) {
      ::unlink(pattern.c_str());
      saved_ = ::dup(fd_);
      ::dup2(file_, fd_);
    }
  }
  ~Capture() { restore(); }
  std::string finish() {
    flush();
    std::string text;
    if (file_ >= 0) {
      ::lseek(file_, 0, SEEK_SET);
      char buffer[8192];
      for (;;) {
        const ssize_t count = ::read(file_, buffer, sizeof buffer);
        if (count <= 0) break;
        text.append(buffer, static_cast<std::size_t>(count));
      }
    }
    restore();
    return text;
  }

 private:
  static void flush() {
    std::cout.flush();
    std::cerr.flush();
    std::fflush(nullptr);
  }
  void restore() {
    if (saved_ >= 0) {
      ::dup2(saved_, fd_);
      ::close(saved_);
      saved_ = -1;
    }
    if (file_ >= 0) {
      ::close(file_);
      file_ = -1;
    }
  }
  int fd_;
  int file_ = -1;
  int saved_ = -1;
};

void write_all(int fd, const std::string& text) {
  const char* data = text.data();
  std::size_t left = text.size();
  while (left > 0) {
    const ssize_t written = ::write(fd, data, left);
    if (written < 0) {
      if (errno == EINTR) continue;
      return;
    }
    data += written;
    left -= static_cast<std::size_t>(written);
  }
}

// Runs one input with stdout and stderr captured; the object is one line.
std::string run_one(LibraryManager& libs, CppInterpreter& cpp, const std::string& input,
                    std::size_t index, bool& ok) {
  Capture out(STDOUT_FILENO);
  Capture err(STDERR_FILENO);
  const auto start = std::chrono::steady_clock::now();
  const CommandResult result = run_input(libs, cpp, input);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  const std::string error_text = err.finish();
  const std::string output_text = out.finish();
  ok = result.ok;
  std::ostringstream line;
  line << "{\"index\":" << index << ",\"input\":\"" << json_escape(input) << "\",\"ok\":"
       << (result.ok ? "true" : "false") << ",\"stdout\":\"" << json_escape(output_text)
       << "\",\"stderr\":\"" << json_escape(error_text) << "\",\"ms\":" << std::fixed
       << std::setprecision(2) << std::chrono::duration<double, std::milli>(elapsed).count() << "}\n";
  return line.str();
}

}  // namespace

std::string json_escape(const std::string& text) {
  std::string out;
  out.reserve(text.size() + 2);
  static const char kHex[] = "0123456789abcdef";
  for (std::size_t i = 0; i < text.size();) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c < 0x80) {
      switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
          if (c < 0x20) {
            out += "\\u00";
            out += kHex[c >> 4];
            out += kHex[c & 15];
          } else {
            out += static_cast<char>(c);
          }
      }
      ++i;
      continue;
    }
    // A multi-byte sequence must be well formed to be copied.
    std::size_t length = c >= 0xF0 && c <= 0xF4 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 ? 2 : 0;
    if (c >= 0xF5) length = 0;
    bool valid = length != 0 && i + length <= text.size();
    for (std::size_t k = 1; valid && k < length; ++k)
      valid = (static_cast<unsigned char>(text[i + k]) & 0xC0) == 0x80;
    if (valid && length == 3) {
      const unsigned char second = static_cast<unsigned char>(text[i + 1]);
      valid = !(c == 0xE0 && second < 0xA0) && !(c == 0xED && second >= 0xA0);
    }
    if (valid && length == 4) {
      const unsigned char second = static_cast<unsigned char>(text[i + 1]);
      valid = !(c == 0xF0 && second < 0x90) && !(c == 0xF4 && second >= 0x90);
    }
    if (valid) {
      out.append(text, i, length);
      i += length;
    } else {
      out += "\xEF\xBF\xBD";
      ++i;
    }
  }
  return out;
}

// Whether an input must not reach the parser. wants_more_input is wider: it
// also asks for more after a trailing operator, which `-e '&S::operator+'`
// legitimately ends in. Only what can hang or is certainly unfinished counts.
static bool is_unfinished(const std::string& input) {
  if (is_command_line(input)) return parse_command(input).incomplete;
  const LexResult lexed = lex_cpp(input);
  return lexed.unterminated || !lexed.open_brackets.empty();
}

std::vector<std::string> split_inputs(std::istream& stream, bool& incomplete_tail) {
  std::vector<std::string> inputs;
  std::string line;
  std::string pending;
  incomplete_tail = false;
  while (std::getline(stream, line)) {
    if (!pending.empty()) {
      line = pending + '\n' + line;
      pending.clear();
    } else if (line.find_first_not_of(" \t\r") == std::string::npos) {
      continue;
    }
    if (wants_more_input(line)) {
      pending = std::move(line);
      continue;
    }
    inputs.push_back(std::move(line));
  }
  if (!pending.empty()) {
    inputs.push_back(std::move(pending));
    incomplete_tail = true;
  }
  return inputs;
}

int run_json_batch(LibraryManager& libs, CppInterpreter& cpp, const std::vector<std::string>& inputs,
                   bool incomplete_tail, bool startup, int result_fd) {
  bool all_ok = true;
  if (startup) {
    // Startup scripts print what they loaded; report them as one event.
    Capture out(STDOUT_FILENO);
    Capture err(STDERR_FILENO);
    const StartupFilesResult loaded = load_startup_directories(libs, cpp, std::cout);
    const std::string error_text = err.finish();
    const std::string output_text = out.finish();
    if (loaded.found || !output_text.empty() || !error_text.empty()) {
      write_all(result_fd, "{\"event\":\"startup\",\"ok\":" + std::string(loaded.failed == 0 ? "true" : "false") +
                               ",\"stdout\":\"" + json_escape(output_text) + "\",\"stderr\":\"" +
                               json_escape(error_text) + "\"}\n");
      all_ok = loaded.failed == 0;
    }
    if (loaded.quit) return all_ok ? EXIT_SUCCESS : EXIT_FAILURE;
  }
  std::size_t index = 0;
  for (const std::string& input : inputs) {
    ++index;
    bool ok = true;
    // Inputs from -e arrive unsplit, and an unfinished one must not reach the
    // parser: an unclosed `(` of a macro call hangs the preprocessor itself.
    if ((incomplete_tail && index == inputs.size()) || is_unfinished(input)) {
      write_all(result_fd, "{\"index\":" + std::to_string(index) + ",\"input\":\"" + json_escape(input) +
                               "\",\"ok\":false,\"stdout\":\"\",\"stderr\":\"error: incomplete input\\n\",\"ms\":0.00}\n");
      all_ok = false;
      continue;
    }
    write_all(result_fd, run_one(libs, cpp, input, index, ok));
    all_ok = all_ok && ok;
  }
  return all_ok ? EXIT_SUCCESS : EXIT_FAILURE;
}

}  // namespace example
