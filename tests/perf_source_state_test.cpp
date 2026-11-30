// Per-input and per-file costs that used to grow with what the session holds:
// stamp-checked reloads, keyword tables, cached PCH validation and eviction.
#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

#include "cpp_interpreter.hpp"
#include "file_stamp.hpp"
#include "pch_cache_limits.hpp"

namespace example {
namespace {

namespace fs = std::filesystem;

struct Scratch {
  fs::path root = fs::temp_directory_path() /
                  ("cpp-repl-perf-state-" + std::to_string(getpid()) + "-" + std::to_string(next()++));
  Scratch() { fs::create_directories(root); }
  ~Scratch() {
    std::error_code ignored;
    fs::remove_all(root, ignored);
  }
  static int& next() {
    static int value = 0;
    return value;
  }
  fs::path write(const std::string& name, const std::string& text) const {
    std::ofstream(root / name, std::ios::trunc) << text;
    return root / name;
  }
};

double median_input_ms(CppInterpreter& cpp, const std::string& prefix, int count) {
  std::vector<double> samples;
  for (int i = 0; i < count; ++i) {
    const auto start = std::chrono::steady_clock::now();
    EXPECT_TRUE(cpp.execute("int " + prefix + std::to_string(i) + " = 0;"));
    samples.push_back(
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
  }
  std::sort(samples.begin(), samples.end());
  return samples[samples.size() / 2];
}

// ---- file stamps -----------------------------------------------------------

TEST(FileStampTest, RoundTripsThroughText) {
  Scratch tree;
  const auto file = tree.write("a.txt", "hello");
  const auto stamp = stat_file(file.string());
  ASSERT_TRUE(stamp);
  EXPECT_EQ(stamp->size, 5u);
  const auto parsed = FileStamp::parse(stamp->to_string());
  ASSERT_TRUE(parsed);
  EXPECT_EQ(*parsed, *stamp);
  EXPECT_FALSE(FileStamp::parse(""));
  EXPECT_FALSE(FileStamp::parse("1:2:3"));
  EXPECT_FALSE(FileStamp::parse(stamp->to_string() + ":9"));
  EXPECT_FALSE(stat_file((tree.root / "missing").string()));
}

TEST(FileStampTest, ChangesWithContentSizeAndReplacement) {
  Scratch tree;
  const auto file = tree.write("a.txt", "aaaa");
  const auto first = *stat_file(file.string());
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  tree.write("a.txt", "bbbb");  // same size, new modification and change time
  EXPECT_NE(first, *stat_file(file.string()));
  const auto second = *stat_file(file.string());
  // Restoring the old modification time cannot hide a write: the change time moves.
  struct timespec times[2] = {{first.mtime_seconds, first.mtime_nanoseconds},
                              {first.mtime_seconds, first.mtime_nanoseconds}};
  ASSERT_EQ(::utimensat(AT_FDCWD, file.c_str(), times, 0), 0);
  const auto restored = *stat_file(file.string());
  EXPECT_NE(restored, first);
  EXPECT_NE(restored, second);
}

TEST(FileStampTest, YoungFilesAreNotSettled) {
  FileStamp stamp;
  stamp.mtime_seconds = 1000;
  stamp.ctime_seconds = 1001;
  const auto at = [](std::int64_t seconds) {
    return std::chrono::system_clock::from_time_t(static_cast<std::time_t>(seconds));
  };
  EXPECT_FALSE(stamp_settled(stamp, at(1001)));
  EXPECT_FALSE(stamp_settled(stamp, at(1002)));
  EXPECT_TRUE(stamp_settled(stamp, at(1003)));
  stamp.mtime_seconds = 5000;  // a file dated in the future is never settled
  EXPECT_FALSE(stamp_settled(stamp, at(1003)));
}

// ---- reloading added sources ----------------------------------------------

TEST(SourceStampReloadTest, RapidSameSizeRewritesAreAlwaysSeen) {
  Scratch tree;
  const auto file = tree.write("rewritten.cpp", "int rewritten_value() { return 10; }\n");
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  const auto added = cpp->add_source(file.string());
  ASSERT_TRUE(added.ok) << added.message;
  // Back-to-back writes of equal length can share a coarse modification time;
  // every input must still see the newest text.
  for (int value = 11; value < 40; ++value) {
    tree.write("rewritten.cpp",
               "int rewritten_value() { return " + std::to_string(value) + "; }\n");
    EXPECT_EQ(cpp->evaluate("rewritten_value()"), "(int) " + std::to_string(value) + "\n");
  }
}

TEST(SourceStampReloadTest, EditAfterTheFileSettledIsStillReloaded) {
  Scratch tree;
  const auto file = tree.write("settled.cpp", "int settled_value() { return 1; }\n");
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->add_source(file.string()).ok);
  // Let the file age past the timestamp margin so its stamp is trusted.
  std::this_thread::sleep_for(std::chrono::milliseconds(2300));
  for (int i = 0; i < 5; ++i) EXPECT_EQ(cpp->evaluate("settled_value()"), "(int) 1\n");
  tree.write("settled.cpp", "int settled_value() { return 2; }\n");
  EXPECT_EQ(cpp->evaluate("settled_value()"), "(int) 2\n");
  // A touch that leaves the text alone is not a change.
  struct timespec now{};
  ASSERT_EQ(clock_gettime(CLOCK_REALTIME, &now), 0);
  struct timespec times[2] = {now, now};
  ASSERT_EQ(::utimensat(AT_FDCWD, file.c_str(), times, 0), 0);
  EXPECT_EQ(cpp->evaluate("settled_value()"), "(int) 2\n");
}

TEST(SourceStampReloadTest, InputCostDoesNotGrowWithAddedFiles) {
  Scratch tree;
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  const double fresh = median_input_ms(*cpp, "stamp_a_", 30);
  for (int i = 0; i < 300; ++i) {
    const auto file = tree.write("f" + std::to_string(i) + ".cpp",
                                 "int stamp_fn_" + std::to_string(i) + "() { return " +
                                     std::to_string(i) + "; }\n");
    ASSERT_TRUE(cpp->add_source(file.string()).ok);
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(2300));
  median_input_ms(*cpp, "stamp_warm_", 3);  // the first check after a commit reads each file
  const double loaded = median_input_ms(*cpp, "stamp_b_", 30);
  // Reading 300 files before every input took tens of times a fresh input.
  EXPECT_LT(loaded, std::max(fresh * 12.0, 3.0)) << "fresh " << fresh << " ms, with 300 files " << loaded << " ms";
  EXPECT_EQ(cpp->evaluate("stamp_fn_299()"), "(int) 299\n");
}

// ---- keyword tables --------------------------------------------------------

TEST(KeywordTableTest, LanguageModeOfAnAddedFileDoesNotLeakIntoTheSession) {
  Scratch tree;
  tree.write("compile_commands.json", "[{\"directory\": \"" + tree.root.string() +
                                         "\", \"file\": \"" + (tree.root / "cxx20.cpp").string() +
                                         "\", \"command\": \"clang++ -std=c++20 -c cxx20.cpp\"}]\n");
  const auto file = tree.write("cxx20.cpp",
                               "template <class T> concept Small = sizeof(T) < 8;\n"
                               "int cxx20_value() { return Small<char> ? 20 : 0; }\n");
  const auto previous = fs::current_path();
  fs::current_path(tree.root);
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  const auto added = cpp->add_source(file.string());
  fs::current_path(previous);
  ASSERT_TRUE(added.ok) << added.message;
  EXPECT_EQ(cpp->evaluate("cxx20_value()"), "(int) 20\n");
  // Back in the session's own mode, `concept` is an ordinary identifier again.
  EXPECT_TRUE(cpp->execute("int concept = 3;"));
  EXPECT_EQ(cpp->evaluate("concept + 1"), "(int) 4\n");
}

// ---- cached PCH ------------------------------------------------------------

std::unique_ptr<CppInterpreter> prepared_session(const Scratch& tree, std::string& error) {
  auto cpp = CppInterpreter::create({"-I" + tree.root.string()}, error);
  if (!cpp) return nullptr;
  EXPECT_TRUE(cpp->execute("#include \"perf_pch_header.hpp\""));
  cpp->prepare_editor();
  return cpp;
}

TEST(PchValidationTest, RecordedStampsLetALaterStartSkipHashing) {
  Scratch tree;
  tree.write("perf_pch_header.hpp", "#pragma once\nstruct PerfPchType { int perf_pch_member; };\n");
  std::string error;
  std::size_t cold_reads = 0;
  {
    auto cold = prepared_session(tree, error);
    ASSERT_NE(cold, nullptr) << error;
    ASSERT_FALSE(cold->editor_pch_path().empty()) << cold->editor_pch_status();
    cold_reads = cold->editor_pch_validation_reads();
  }
  (void)cold_reads;
  // The stamps of files younger than the margin are not trusted.
  std::this_thread::sleep_for(std::chrono::milliseconds(2300));
  {
    auto warm = prepared_session(tree, error);
    ASSERT_NE(warm, nullptr) << error;
    ASSERT_FALSE(warm->editor_pch_path().empty()) << warm->editor_pch_status();
    // The manifest of a fresh build has no stamps: the PCH and the header are hashed.
    EXPECT_GE(warm->editor_pch_validation_reads(), 2u);
  }
  {
    auto trusted = prepared_session(tree, error);
    ASSERT_NE(trusted, nullptr) << error;
    ASSERT_FALSE(trusted->editor_pch_path().empty()) << trusted->editor_pch_status();
    EXPECT_EQ(trusted->editor_pch_validation_reads(), 0u);
    const auto names = trusted->complete("PerfPchType").names;
    EXPECT_NE(std::find(names.begin(), names.end(), "PerfPchType"), names.end());
  }
}

TEST(PchValidationTest, ChangedPchFileIsHashedAndRebuilt) {
  Scratch tree;
  tree.write("perf_pch_header.hpp", "#pragma once\nstruct PerfPchType { int perf_pch_member; };\n");
  std::string error;
  std::string path;
  {
    auto cold = prepared_session(tree, error);
    ASSERT_NE(cold, nullptr) << error;
    path = cold->editor_pch_path();
    ASSERT_FALSE(path.empty()) << cold->editor_pch_status();
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(2300));
  {
    auto warm = prepared_session(tree, error);  // records stamps
    ASSERT_NE(warm, nullptr) << error;
  }
  // Damage one byte in place; the size does not change.
  {
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    ASSERT_TRUE(file);
    file.seekp(100);
    file.put('\x7f');
  }
  auto rebuilt = prepared_session(tree, error);
  ASSERT_NE(rebuilt, nullptr) << error;
  EXPECT_FALSE(rebuilt->editor_pch_path().empty()) << rebuilt->editor_pch_status();
  EXPECT_GE(rebuilt->editor_pch_validation_reads(), 1u);
  const auto names = rebuilt->complete("PerfPchType").names;
  EXPECT_NE(std::find(names.begin(), names.end(), "PerfPchType"), names.end());
}

// ---- PCH cache eviction ------------------------------------------------------

std::string key_of(char digit) { return std::string(64, digit); }

void make_entry(const fs::path& directory, char digit, std::size_t pch_bytes, std::int64_t age) {
  const auto key = key_of(digit);
  std::ofstream(directory / (key + ".pch")) << std::string(pch_bytes, 'p');
  std::ofstream(directory / (key + ".deps")) << "pch\tabc\n";
  const auto when = static_cast<time_t>(std::time(nullptr) - age);
  struct timespec times[2] = {{when, 0}, {when, 0}};
  for (const auto* extension : {".pch", ".deps"})
    ASSERT_EQ(::utimensat(AT_FDCWD, (directory / (key + extension)).c_str(), times, 0), 0);
}

bool exists(const fs::path& directory, char digit) {
  return fs::exists(directory / (key_of(digit) + ".pch")) ||
         fs::exists(directory / (key_of(digit) + ".deps"));
}

constexpr std::int64_t kHour = 3600, kDay = 24 * kHour;

TEST(PchEvictionTest, RemovesEntriesUnusedForLongerThanTheAgeLimit) {
  Scratch tree;
  make_entry(tree.root, '1', 1000, 40 * kDay);
  make_entry(tree.root, '2', 1000, 2 * kDay);
  PchCachePolicy policy;
  policy.max_bytes = 0;
  const auto result = evict_pch_cache(tree.root, key_of('9'), policy, std::time(nullptr));
  EXPECT_EQ(result.entries, 1u);
  EXPECT_FALSE(exists(tree.root, '1'));
  EXPECT_TRUE(exists(tree.root, '2'));
}

TEST(PchEvictionTest, RemovesOldestEntriesUntilTheSizeLimitHolds) {
  Scratch tree;
  for (int i = 0; i < 4; ++i) make_entry(tree.root, static_cast<char>('a' + i), 10000, (i + 1) * kHour);
  PchCachePolicy policy;
  policy.max_age = std::chrono::seconds(0);
  policy.max_bytes = 25000;
  const auto result = evict_pch_cache(tree.root, key_of('9'), policy, std::time(nullptr));
  EXPECT_EQ(result.entries, 2u);
  EXPECT_TRUE(exists(tree.root, 'a'));  // newest
  EXPECT_TRUE(exists(tree.root, 'b'));
  EXPECT_FALSE(exists(tree.root, 'c'));
  EXPECT_FALSE(exists(tree.root, 'd'));  // oldest
}

TEST(PchEvictionTest, NeverRemovesTheCurrentOrARecentlyUsedEntry) {
  Scratch tree;
  make_entry(tree.root, 'a', 10000, 90 * kDay);  // the entry this process uses
  make_entry(tree.root, 'b', 10000, 300);        // another session started it minutes ago
  make_entry(tree.root, 'c', 10000, 50 * kDay);
  PchCachePolicy policy;
  policy.max_bytes = 1;
  const auto result = evict_pch_cache(tree.root, key_of('a'), policy, std::time(nullptr));
  EXPECT_EQ(result.entries, 1u);
  EXPECT_TRUE(exists(tree.root, 'a'));
  EXPECT_TRUE(exists(tree.root, 'b'));
  EXPECT_FALSE(exists(tree.root, 'c'));
}

TEST(PchEvictionTest, LeavesForeignFilesAndFreshTemporariesAlone) {
  Scratch tree;
  make_entry(tree.root, 'a', 100, 60 * kDay);
  tree.write("notes.txt", "keep me");
  tree.write(key_of('f') + ".other", "keep me too");
  tree.write("short.pch", "not a key");
  const auto stale = tree.write(key_of('b') + ".1.2.tmp.pch", "left by a crashed build");
  const auto fresh = tree.write(key_of('c') + ".3.4.tmp.pch", "being written now");
  const auto when = static_cast<time_t>(std::time(nullptr) - 2 * kHour);
  struct timespec times[2] = {{when, 0}, {when, 0}};
  ASSERT_EQ(::utimensat(AT_FDCWD, stale.c_str(), times, 0), 0);
  PchCachePolicy policy;
  evict_pch_cache(tree.root, key_of('9'), policy, std::time(nullptr));
  EXPECT_FALSE(exists(tree.root, 'a'));
  EXPECT_TRUE(fs::exists(tree.root / "notes.txt"));
  EXPECT_TRUE(fs::exists(tree.root / (key_of('f') + ".other")));
  EXPECT_TRUE(fs::exists(tree.root / "short.pch"));
  EXPECT_FALSE(fs::exists(stale));
  EXPECT_TRUE(fs::exists(fresh));
}

TEST(PchEvictionTest, PolicyComesFromTheEnvironment) {
  ::setenv("CPP_REPL_PCH_CACHE_MAX_MB", "50", 1);
  ::setenv("CPP_REPL_PCH_CACHE_MAX_AGE_DAYS", "3", 1);
  auto policy = pch_cache_policy_from_environment();
  EXPECT_EQ(policy.max_bytes, std::uintmax_t(50) << 20);
  EXPECT_EQ(policy.max_age, std::chrono::hours(72));
  ::setenv("CPP_REPL_PCH_CACHE_MAX_MB", "0", 1);
  ::setenv("CPP_REPL_PCH_CACHE_MAX_AGE_DAYS", "oops", 1);
  policy = pch_cache_policy_from_environment();
  EXPECT_EQ(policy.max_bytes, 0u);
  EXPECT_EQ(policy.max_age, std::chrono::hours(24 * 30));
  ::unsetenv("CPP_REPL_PCH_CACHE_MAX_MB");
  ::unsetenv("CPP_REPL_PCH_CACHE_MAX_AGE_DAYS");
  policy = pch_cache_policy_from_environment();
  EXPECT_EQ(policy.max_bytes, std::uintmax_t(1024) << 20);
}

}  // namespace
}  // namespace example
