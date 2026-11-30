// Native export tables are cached per image, listings are bounded, and Tab
// completion knows the exports of libraries loaded without headers.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <regex>
#include <string>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

#include "commands.hpp"
#include "cpp_interpreter.hpp"
#include "loaded_symbols.hpp"
#include "native_runtime.hpp"
#include "native_symbol_cache.hpp"

namespace example {
namespace {

namespace fs = std::filesystem;

std::string library_filter(const char* path) {
  return "^.*/" + fs::path(path).filename().string() + "$";
}

std::vector<std::string> lines(const std::string& text) {
  std::vector<std::string> result;
  std::size_t begin = 0;
  while (begin < text.size()) {
    const auto end = text.find('\n', begin);
    result.push_back(text.substr(begin, end - begin));
    if (end == std::string::npos) break;
    begin = end + 1;
  }
  return result;
}

std::unique_ptr<CppInterpreter> session_with_hook_library() {
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  EXPECT_NE(cpp, nullptr) << error;
  if (cpp) EXPECT_TRUE(cpp->load_library(HOOK_TEST_LIBRARY).empty());
  return cpp;
}

TEST(NativeSymbolCacheTest, ExportTableIsBuiltOncePerImage) {
  auto cpp = session_with_hook_library();
  ASSERT_NE(cpp, nullptr);
  clear_native_export_cache();
  std::string error;
  const auto filter = library_filter(HOOK_TEST_LIBRARY);
  const auto first = cpp->symbol_list(filter, "^hook_library::add", error);
  ASSERT_TRUE(first) << error;
  const auto after_first = native_export_cache_stats();
  EXPECT_EQ(after_first.builds, 1u);
  EXPECT_EQ(after_first.tables, 1u);
  EXPECT_GT(after_first.bytes, 0u);
  const auto second = cpp->symbol_list(filter, "^hook_library::add", error);
  ASSERT_TRUE(second);
  EXPECT_EQ(*first, *second);
  const auto after_second = native_export_cache_stats();
  EXPECT_EQ(after_second.builds, 1u);
  EXPECT_GT(after_second.hits, after_first.hits);
  EXPECT_NE(first->find("hook_library::add(int, int)"), std::string::npos) << *first;
  // Other filters on the same image reuse the table too.
  ASSERT_TRUE(cpp->symbol_list(filter, "", error));
  EXPECT_EQ(native_export_cache_stats().builds, 1u);
}

TEST(NativeSymbolCacheTest, TableIsRebuiltWhenTheFileIsReplaced) {
  const auto directory = fs::temp_directory_path() / ("cpp-repl-perf-native-" + std::to_string(getpid()));
  fs::create_directories(directory);
  const auto copy = directory / "libperf_replaced.so";
  fs::copy_file(HOOK_TEST_LIBRARY, copy, fs::copy_options::overwrite_existing);
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->load_library(copy.string()).empty());
  clear_native_export_cache();
  const auto filter = library_filter(copy.c_str());
  const auto before = cpp->symbol_list(filter, "", error);
  ASSERT_TRUE(before) << error;
  ASSERT_NE(before->find("hook_library::add"), std::string::npos);
  EXPECT_EQ(native_export_cache_stats().builds, 1u);
  // Replace the path with a different library through a rename, which leaves
  // the mapped image alone. The listing reads the file, so it must notice.
  const auto other = directory / "libperf_other.so";
  fs::copy_file(UNRESOLVED_VIRTUALS_LIBRARY, other, fs::copy_options::overwrite_existing);
  fs::rename(other, copy);
  const auto after = cpp->symbol_list(filter, "", error);
  ASSERT_TRUE(after) << error;
  EXPECT_EQ(native_export_cache_stats().builds, 2u);
  EXPECT_EQ(after->find("hook_library::add"), std::string::npos) << *after;
  std::error_code ignored;
  fs::remove_all(directory, ignored);
}

TEST(NativeSymbolCacheTest, UnloadedImagesAreForgotten) {
  auto cpp = session_with_hook_library();
  ASSERT_NE(cpp, nullptr);
  std::string error;
  ASSERT_TRUE(cpp->symbol_list(library_filter(HOOK_TEST_LIBRARY), "", error));
  EXPECT_GE(native_export_cache_stats().tables, 1u);
  prune_native_export_tables({});
  EXPECT_EQ(native_export_cache_stats().tables, 0u);
}

TEST(NativeSymbolListTest, LimitCutsTheListingAndCountsWhatIsLeftOut) {
  auto cpp = session_with_hook_library();
  ASSERT_NE(cpp, nullptr);
  std::string error;
  const auto filter = library_filter(HOOK_TEST_LIBRARY);
  const auto everything = cpp->symbol_list(filter, "^hook_library::", error);
  ASSERT_TRUE(everything) << error;
  const auto all_lines = lines(*everything);
  ASSERT_GT(all_lines.size(), 6u);
  EXPECT_TRUE(std::is_sorted(all_lines.begin(), all_lines.end()));
  EXPECT_EQ(std::adjacent_find(all_lines.begin(), all_lines.end()), all_lines.end());

  const auto limited = cpp->symbol_list(filter, "^hook_library::", error, false, false, 3);
  ASSERT_TRUE(limited) << error;
  const auto limited_lines = lines(*limited);
  ASSERT_EQ(limited_lines.size(), 4u);
  EXPECT_TRUE(std::equal(limited_lines.begin(), limited_lines.begin() + 3, all_lines.begin()));
  EXPECT_EQ(limited_lines[3].rfind("... " + std::to_string(all_lines.size() - 3) + " more", 0), 0u)
      << limited_lines[3];
  // A limit at or above the number of names prints everything and no note.
  EXPECT_EQ(cpp->symbol_list(filter, "^hook_library::", error, false, false, all_lines.size()),
            everything);
  EXPECT_EQ(cpp->symbol_list(filter, "^hook_library::", error, false, false, 0), everything);
}

TEST(NativeSymbolListTest, LiteralPrefilterDoesNotChangeTheResult) {
  auto cpp = session_with_hook_library();
  ASSERT_NE(cpp, nullptr);
  std::string error;
  const auto filter = library_filter(HOOK_TEST_LIBRARY);
  for (const std::string pattern :
       {"^hook_library::add\\(int, int\\)$", "add|native_inc", "hook_library::(add|Point)",
        "Native.*::inc", "^hook_library::n?ative_inc", "ADD", "[a]dd\\(", "hook_library::add(?:\\(int)"}) {
    const auto result = cpp->symbol_list(filter, pattern, error);
    ASSERT_TRUE(result) << error;
    // The reference result runs the regex over every name, with no prefilter.
    std::vector<LoadedSymbol> symbols;
    native_loaded_symbols(std::regex(filter), std::regex(pattern), symbols, false);
    EXPECT_EQ(*result, format_loaded_symbols(symbols)) << pattern;
  }
}

TEST(RequiredLiteralTest, KnownPatterns) {
  EXPECT_EQ(required_literal(""), "");
  EXPECT_EQ(required_literal("abc"), "abc");
  EXPECT_EQ(required_literal("^ns::name\\("), "ns::name(");
  EXPECT_EQ(required_literal("^ns::name(\\(|$)"), "ns::name");
  EXPECT_EQ(required_literal("a|b"), "");
  EXPECT_EQ(required_literal("foo.*barbaz"), "barbaz");
  EXPECT_EQ(required_literal("colou?r"), "colo");
  EXPECT_EQ(required_literal("ab+c"), "ab");
  EXPECT_EQ(required_literal("ab{0,2}cd"), "cd");
  EXPECT_EQ(required_literal("ab{2}cdef"), "cdef");
  EXPECT_EQ(required_literal("[xy]zzz"), "zzz");
  EXPECT_EQ(required_literal("\\d+suffix"), "suffix");
  EXPECT_EQ(required_literal("a\\.b"), "a.b");
  EXPECT_EQ(required_literal("\\x41bc"), "");
  EXPECT_EQ(required_literal("(abc"), "");
  EXPECT_EQ(required_literal("(abc)|def"), "");
  EXPECT_EQ(required_literal("(?:optional)?required"), "required");
}

TEST(RequiredLiteralTest, EveryMatchContainsTheLiteral) {
  // Random patterns over a small alphabet of atoms, against random strings.
  std::mt19937 random(12345);
  const std::vector<std::string> atoms = {"a", "b", "ab", "c", "::", "\\(", "\\.", ".", "[ab]", "x*",
                                          "a?", "b+", "(a|b)", "(?:ab)?", "c{0,1}", "\\w", "\\d", "^",
                                          "$", "(ab)+", "a{2}", "b{1,3}", "(c)", "z"};
  const std::string alphabet = "abc:(.xz1_ ";
  int matched = 0;
  for (int round = 0; round < 3000; ++round) {
    std::string pattern;
    for (unsigned i = random() % 5 + 1; i-- > 0;) pattern += atoms[random() % atoms.size()];
    const auto literal = required_literal(pattern);
    if (literal.empty()) continue;
    std::regex regex;
    try {
      regex.assign(pattern, std::regex::ECMAScript);
    } catch (const std::regex_error&) {
      continue;
    }
    for (int sample = 0; sample < 40; ++sample) {
      std::string text;
      for (unsigned i = random() % 12; i-- > 0;) text += alphabet[random() % alphabet.size()];
      if (std::regex_search(text, regex)) {
        ++matched;
        EXPECT_NE(text.find(literal), std::string::npos)
            << "pattern '" << pattern << "' literal '" << literal << "' text '" << text << "'";
      }
    }
  }
  EXPECT_GT(matched, 200);  // the property was actually exercised
}

TEST(NativeCompletionTest, OffersExportsOfLibrariesLoadedWithoutHeaders) {
  auto cpp = session_with_hook_library();
  ASSERT_NE(cpp, nullptr);
  const auto exact = native_export_completions("hook_library::ad", 50);
  EXPECT_EQ(exact, std::vector<std::string>{"hook_library::add"});
  const auto scope = native_export_completions("hook_li", 50);
  EXPECT_EQ(scope, std::vector<std::string>{"hook_library::"});
  EXPECT_EQ(native_export_completions("::hook_library::ad", 50),
            std::vector<std::string>{"::hook_library::add"});
  const auto with_parameters = native_export_completions("hook_library::add(d", 50);
  EXPECT_EQ(with_parameters, std::vector<std::string>{"hook_library::add(double, double)"});
  EXPECT_TRUE(native_export_completions("no_such_scope::", 50).empty());
  // A mangled name is not completed.
  EXPECT_TRUE(native_export_completions("_ZN12hook_", 50).empty());
}

TEST(NativeCompletionTest, TruncatedListKeepsTheCommonPrefixHonest) {
  auto cpp = session_with_hook_library();
  ASSERT_NE(cpp, nullptr);
  const auto everything = native_export_completions("hook_library::", 10000);
  ASSERT_GT(everything.size(), 4u);
  const auto cut = native_export_completions("hook_library::", 4);
  ASSERT_EQ(cut.size(), 4u);
  EXPECT_EQ(cut.front(), everything.front());
  EXPECT_EQ(cut.back(), everything.back());
}

// Optional scale check: CPP_REPL_PERF_BIGLIB names a library with hundreds of
// thousands of exports. Prints the memory and latency figures quoted in the
// README; skipped when the variable is not set.
TEST(NativeSymbolScaleTest, LargeLibraryMemoryAndLatency) {
  const char* path = std::getenv("CPP_REPL_PERF_BIGLIB");
  if (!path) GTEST_SKIP() << "CPP_REPL_PERF_BIGLIB is not set";
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  ASSERT_TRUE(cpp->load_library(path).empty());
  clear_native_export_cache();
  const auto filter = library_filter(path);
  const auto seconds = [](std::chrono::steady_clock::time_point since) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - since).count();
  };
  auto start = std::chrono::steady_clock::now();
  const auto first = cpp->symbol_list(filter, "", error, false, false, 1000);
  const double cold = seconds(start);
  ASSERT_TRUE(first) << error;
  const auto stats = native_export_cache_stats();
  start = std::chrono::steady_clock::now();
  ASSERT_TRUE(cpp->symbol_list(filter, "", error, false, false, 1000));
  const double warm = seconds(start);
  start = std::chrono::steady_clock::now();
  const auto completions = native_export_completions("big::module_7::component_3::fun", 200);
  const double first_tab = seconds(start);
  start = std::chrono::steady_clock::now();
  const auto again = native_export_completions("big::module_7::component_3::fun", 200);
  const double warm_tab = seconds(start);
  const auto after_index = native_export_cache_stats();
  start = std::chrono::steady_clock::now();
  const auto scopes = native_export_completions("big::", 200);
  const double scope_tab = seconds(start);
  const auto exports = native_export_count(fs::canonical(path).string());
  std::printf("exports=%zu table_bytes=%zu (%.1f B/export) with_sorted_index=%zu (%.1f B/export)\n"
              "symbols cold=%.0f ms warm=%.0f ms; Tab first=%.0f ms warm=%.1f ms scopes=%.1f ms "
              "(%zu / %zu / %zu candidates)\n",
              exports, stats.bytes, double(stats.bytes) / exports, after_index.bytes,
              double(after_index.bytes) / exports, cold, warm, first_tab, warm_tab, scope_tab,
              completions.size(), again.size(), scopes.size());
  EXPECT_GT(exports, 1000u);
  EXPECT_EQ(completions, again);
  EXPECT_LT(warm_tab, 500.0);
}

TEST(SymbolsCommandTest, ParsesTheMaxOption) {
  auto limited = parse_command("%symbols name foo max 25", false);
  EXPECT_TRUE(limited.error.empty()) << limited.error;
  ASSERT_TRUE(limited.symbol_limit);
  EXPECT_EQ(limited.symbol_limit->value, "25");
  ASSERT_TRUE(limited.name_regex);
  EXPECT_EQ(limited.name_regex->value, "foo");
  auto unlimited = parse_command("%symbols max all", false);
  EXPECT_TRUE(unlimited.error.empty()) << unlimited.error;
  ASSERT_TRUE(unlimited.symbol_limit);
  EXPECT_EQ(unlimited.symbol_limit->value, "all");
  // A regex may itself be called "max".
  auto regex_named_limit = parse_command("%symbols name max", false);
  EXPECT_TRUE(regex_named_limit.error.empty());
  EXPECT_FALSE(regex_named_limit.symbol_limit);
  EXPECT_FALSE(parse_command("%symbols max", false).error.empty());
  EXPECT_FALSE(parse_command("%symbols max many", false).error.empty());
  EXPECT_FALSE(parse_command("%symbols max 3 max 4", false).error.empty());
  EXPECT_FALSE(parse_command("%symbols max -1", false).error.empty());
}

}  // namespace
}  // namespace example
