#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>

namespace example {

// Bounds for the directory of startup-header PCH files (one PCH and one
// manifest per working directory and header set).
struct PchCachePolicy {
  // Total size of all cached entries; 0 means no size limit.
  std::uintmax_t max_bytes = std::uintmax_t(1024) * 1024 * 1024;
  // An entry unused for this long is removed; 0 means no age limit.
  std::chrono::seconds max_age = std::chrono::hours(24 * 30);
  // Entries used this recently are never removed, so another running session's
  // PCH is not taken from under it.
  std::chrono::seconds grace = std::chrono::minutes(10);
};

// Defaults, overridden by CPP_REPL_PCH_CACHE_MAX_MB and
// CPP_REPL_PCH_CACHE_MAX_AGE_DAYS (0 disables a limit).
PchCachePolicy pch_cache_policy_from_environment();

struct PchEviction {
  std::size_t entries = 0;        // PCH/manifest pairs removed
  std::uintmax_t bytes = 0;       // bytes freed, including leftover temporary files
};

// Remove entries beyond the limits, oldest use first. The use time of an entry
// is the modification time of its manifest, which every start refreshes. The
// entry named by keep_key is never removed. `now` is seconds since the epoch.
PchEviction evict_pch_cache(const std::filesystem::path& directory, const std::string& keep_key,
                            const PchCachePolicy& policy, std::int64_t now);

// Set the modification time of a file to the current time.
void touch_file(const std::string& path);

}  // namespace example
