#include "file_stamp.hpp"

#include <sys/stat.h>

#include <cstdio>

namespace example {

bool FileStamp::operator==(const FileStamp& other) const {
  return device == other.device && inode == other.inode && size == other.size &&
         mtime_seconds == other.mtime_seconds && mtime_nanoseconds == other.mtime_nanoseconds &&
         ctime_seconds == other.ctime_seconds && ctime_nanoseconds == other.ctime_nanoseconds;
}

std::int64_t FileStamp::last_change_seconds() const {
  return mtime_seconds > ctime_seconds ? mtime_seconds : ctime_seconds;
}

std::string FileStamp::to_string() const {
  return std::to_string(device) + ":" + std::to_string(inode) + ":" + std::to_string(size) + ":" +
         std::to_string(mtime_seconds) + ":" + std::to_string(mtime_nanoseconds) + ":" +
         std::to_string(ctime_seconds) + ":" + std::to_string(ctime_nanoseconds);
}

std::optional<FileStamp> FileStamp::parse(const std::string& text) {
  unsigned long long device = 0, inode = 0, size = 0;
  long long mtime_s = 0, mtime_ns = 0, ctime_s = 0, ctime_ns = 0;
  int consumed = 0;
  if (std::sscanf(text.c_str(), "%llu:%llu:%llu:%lld:%lld:%lld:%lld%n", &device, &inode, &size,
                  &mtime_s, &mtime_ns, &ctime_s, &ctime_ns, &consumed) != 7 ||
      static_cast<std::size_t>(consumed) != text.size())
    return std::nullopt;
  FileStamp stamp;
  stamp.device = device;
  stamp.inode = inode;
  stamp.size = size;
  stamp.mtime_seconds = mtime_s;
  stamp.mtime_nanoseconds = mtime_ns;
  stamp.ctime_seconds = ctime_s;
  stamp.ctime_nanoseconds = ctime_ns;
  return stamp;
}

std::optional<FileStamp> stat_file(const std::string& path) {
  struct stat info{};
  if (::stat(path.c_str(), &info) != 0) return std::nullopt;
  FileStamp stamp;
  stamp.device = static_cast<std::uint64_t>(info.st_dev);
  stamp.inode = static_cast<std::uint64_t>(info.st_ino);
  stamp.size = static_cast<std::uint64_t>(info.st_size);
#if defined(__APPLE__)
  stamp.mtime_seconds = info.st_mtimespec.tv_sec;
  stamp.mtime_nanoseconds = info.st_mtimespec.tv_nsec;
  stamp.ctime_seconds = info.st_ctimespec.tv_sec;
  stamp.ctime_nanoseconds = info.st_ctimespec.tv_nsec;
#else
  stamp.mtime_seconds = info.st_mtim.tv_sec;
  stamp.mtime_nanoseconds = info.st_mtim.tv_nsec;
  stamp.ctime_seconds = info.st_ctim.tv_sec;
  stamp.ctime_nanoseconds = info.st_ctim.tv_nsec;
#endif
  return stamp;
}

bool stamp_settled(const FileStamp& stamp, std::chrono::system_clock::time_point checked_at,
                   std::chrono::seconds margin) {
  const auto checked = std::chrono::duration_cast<std::chrono::seconds>(
                           checked_at.time_since_epoch())
                           .count();
  return stamp.last_change_seconds() + margin.count() <= checked;
}

}  // namespace example
