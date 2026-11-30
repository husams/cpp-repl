#include "session_state.hpp"

#include <sys/stat.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <system_error>
#include <vector>

namespace example {

namespace fs = std::filesystem;

namespace {

fs::path home_directory() {
  const char* home = std::getenv("HOME");
  return home != nullptr && *home != '\0' ? fs::path(home) : fs::path();
}

std::uint64_t fnv1a(const std::string& text) {
  std::uint64_t hash = 14695981039346656037ull;
  for (const unsigned char c : text) {
    hash ^= c;
    hash *= 1099511628211ull;
  }
  return hash;
}

std::string hex(std::uint64_t value) {
  static const char kDigits[] = "0123456789abcdef";
  std::string text(16, '0');
  for (int i = 15; i >= 0; --i, value >>= 4) text[static_cast<std::size_t>(i)] = kDigits[value & 15];
  return text;
}

}  // namespace

fs::path state_root() {
  const char* xdg = std::getenv("XDG_STATE_HOME");
  if (xdg != nullptr && fs::path(xdg).is_absolute()) return fs::path(xdg) / "cpp-repl";
  const fs::path home = home_directory();
  return home.empty() ? fs::path() : home / ".local" / "state" / "cpp-repl";
}

fs::path find_project_directory(const fs::path& start) {
  std::error_code ec;
  const fs::path home = home_directory();
  const fs::path user = home.empty() ? fs::path() : home / ".cpp-repl";
  fs::path directory = start;
  for (;;) {
    const fs::path candidate = directory / ".cpp-repl";
    if (fs::is_directory(candidate, ec)) {
      std::error_code same_error;
      if (user.empty() || !fs::equivalent(candidate, user, same_error)) return candidate;
      return {};
    }
    const fs::path parent = directory.parent_path();
    if (parent == directory || parent.empty()) return {};
    directory = parent;
  }
}

std::optional<std::size_t> parse_history_size(const std::string& text) {
  if (text.empty() || text.size() > 9) return std::nullopt;
  std::size_t value = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') return std::nullopt;
    value = value * 10 + static_cast<std::size_t>(c - '0');
  }
  return value;
}

HistoryConfig history_config(const fs::path& working_directory,
                             std::optional<std::size_t> requested) {
  HistoryConfig config;
  config.legacy = working_directory / ".replxx_history";
  if (requested) {
    config.limit = *requested;
  } else if (const char* env = std::getenv("CPP_REPL_HISTORY_SIZE")) {
    if (const auto parsed = parse_history_size(env)) config.limit = *parsed;
  }
  const fs::path project = find_project_directory(working_directory);
  if (!project.empty()) {
    config.file = project / "history";
  } else if (const fs::path root = state_root(); !root.empty()) {
    config.file = root / "history";
  }
  return config;
}

fs::path journal_directory(const fs::path& working_directory) {
  const fs::path root = state_root();
  if (root.empty()) return {};
  std::string name = working_directory.filename().string();
  for (char& c : name) {
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
          c == '-' || c == '_' || c == '.'))
      c = '_';
  }
  if (name.empty() || name == "." || name == "..") name = "root";
  return root / "sessions" / (name + "-" + hex(fnv1a(working_directory.string())));
}

bool create_private_directory(const fs::path& directory, std::string& error) {
  std::error_code ec;
  if (fs::is_directory(directory, ec)) return true;
  // Create each missing level 0700: history and journals hold what was typed.
  std::vector<fs::path> missing;
  for (fs::path level = directory; !level.empty() && !fs::exists(level, ec);
       level = level.parent_path()) {
    missing.push_back(level);
    if (level == level.parent_path()) break;
  }
  for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
    if (::mkdir(it->c_str(), 0700) != 0 && !fs::is_directory(*it, ec)) {
      error = "cannot create " + it->string() + ": " + std::error_code(errno, std::generic_category()).message();
      return false;
    }
  }
  return true;
}

}  // namespace example
