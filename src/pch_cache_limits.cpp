#include "pch_cache_limits.hpp"

#include <fcntl.h>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <vector>

#include "file_stamp.hpp"

namespace fs = std::filesystem;

namespace example {
namespace {

// PCH keys are SHA-256 hex digests; leave any other file in the directory alone.
bool is_key(const std::string& text) {
  return text.size() == 64 &&
         std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
}

std::uintmax_t read_limit(const char* name, std::uintmax_t fallback) {
  const char* value = std::getenv(name);
  if (!value || !*value) return fallback;
  char* end = nullptr;
  const auto parsed = std::strtoull(value, &end, 10);
  return *end ? fallback : parsed;
}

struct Entry {
  std::uintmax_t bytes = 0;
  std::int64_t last_use = 0;
  std::vector<fs::path> files;  // manifest first
};

std::uintmax_t remove_file(const fs::path& path) {
  std::error_code error;
  const auto size = fs::file_size(path, error);
  fs::remove(path, error);
  return error ? 0 : (size == static_cast<std::uintmax_t>(-1) ? 0 : size);
}

}  // namespace

PchCachePolicy pch_cache_policy_from_environment() {
  PchCachePolicy policy;
  const auto megabytes = read_limit("CPP_REPL_PCH_CACHE_MAX_MB", policy.max_bytes >> 20);
  policy.max_bytes = megabytes << 20;
  policy.max_age = std::chrono::hours(
      24 * static_cast<long>(read_limit("CPP_REPL_PCH_CACHE_MAX_AGE_DAYS", 30)));
  return policy;
}

PchEviction evict_pch_cache(const fs::path& directory, const std::string& keep_key,
                            const PchCachePolicy& policy, std::int64_t now) {
  PchEviction result;
  std::map<std::string, Entry> entries;
  std::error_code error;
  for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
    std::error_code file_error;
    if (!it->is_regular_file(file_error) || file_error) continue;
    const auto name = it->path().filename().string();
    const auto dot = name.find('.');
    if (dot == std::string::npos || !is_key(name.substr(0, dot))) continue;
    const auto stamp = stat_file(it->path().string());
    if (!stamp) continue;
    // A build that died leaves its temporary files behind.
    if (name.find(".tmp.") != std::string::npos) {
      if (now - stamp->mtime_seconds > 3600) result.bytes += remove_file(it->path());
      continue;
    }
    const auto extension = name.substr(dot);
    if (extension != ".pch" && extension != ".deps") continue;
    auto& entry = entries[name.substr(0, dot)];
    entry.bytes += stamp->size;
    // The manifest's time is the use time; a lone PCH counts by its own.
    if (extension == ".deps") {
      entry.files.insert(entry.files.begin(), it->path());
      entry.last_use = stamp->mtime_seconds;
    } else {
      entry.files.push_back(it->path());
      if (entry.files.size() == 1) entry.last_use = stamp->mtime_seconds;
    }
  }
  std::uintmax_t total = 0;
  std::vector<std::pair<std::int64_t, std::string>> removable;
  for (const auto& [key, entry] : entries) {
    total += entry.bytes;
    if (key != keep_key && now - entry.last_use > policy.grace.count())
      removable.emplace_back(entry.last_use, key);
  }
  std::sort(removable.begin(), removable.end());
  const auto drop = [&](const std::string& key) {
    auto& entry = entries[key];
    for (const auto& path : entry.files) remove_file(path);
    result.bytes += entry.bytes;
    total -= entry.bytes;
    ++result.entries;
  };
  std::vector<std::string> kept;
  for (const auto& [last_use, key] : removable) {
    if (policy.max_age.count() > 0 && now - last_use > policy.max_age.count())
      drop(key);
    else
      kept.push_back(key);
  }
  for (const auto& key : kept) {
    if (policy.max_bytes == 0 || total <= policy.max_bytes) break;
    drop(key);
  }
  return result;
}

void touch_file(const std::string& path) {
  ::utimensat(AT_FDCWD, path.c_str(), nullptr, 0);
}

}  // namespace example
