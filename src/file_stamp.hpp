#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

namespace example {

// What stat() says about a file. A file whose stamp is unchanged is taken to
// have unchanged contents, so callers can skip reading it. The stamp holds the
// device, inode, size, and modification and change times to the nanosecond; the
// change time cannot be set from user space, so restoring an old modification
// time (cp -p, rsync -t, git checkout) still shows.
struct FileStamp {
  std::uint64_t device = 0, inode = 0, size = 0;
  std::int64_t mtime_seconds = 0, mtime_nanoseconds = 0;
  std::int64_t ctime_seconds = 0, ctime_nanoseconds = 0;

  bool operator==(const FileStamp& other) const;
  bool operator!=(const FileStamp& other) const { return !(*this == other); }
  // Seconds since the epoch of the later of the two times.
  std::int64_t last_change_seconds() const;
  // Compact text form, for manifests; parse() reverses it.
  std::string to_string() const;
  static std::optional<FileStamp> parse(const std::string& text);
};

// The stamp of a file, or nullopt when it cannot be stat'ed.
std::optional<FileStamp> stat_file(const std::string& path);

// A coarse timestamp (a one- or two-second filesystem, a cached network
// clock) can leave a second write with the same stamp as the first. A stamp
// seen at `checked_at` is therefore trusted only when the file last changed at
// least `margin` earlier; a younger file is compared by content until it ages.
bool stamp_settled(const FileStamp& stamp, std::chrono::system_clock::time_point checked_at,
                   std::chrono::seconds margin = std::chrono::seconds(2));

}  // namespace example
