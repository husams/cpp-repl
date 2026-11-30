#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "cpp_interpreter.hpp"

namespace example {
namespace {

namespace fs = std::filesystem;

class TemporaryProject {
 public:
  TemporaryProject() {
    static std::atomic<unsigned> next{0};
    root_ = fs::temp_directory_path() /
            ("cpp_repl_langopt_" + std::to_string(::getpid()) + "_" +
             std::to_string(next++));
    fs::create_directories(root_);
  }
  ~TemporaryProject() {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }
  const fs::path& root() const { return root_; }
  fs::path write(const fs::path& relative, const std::string& contents) const {
    const fs::path file = root_ / relative;
    fs::create_directories(file.parent_path());
    std::ofstream out(file);
    out << contents;
    return file;
  }

 private:
  fs::path root_;
};

class CurrentDirectory {
 public:
  explicit CurrentDirectory(const fs::path& path) : old_(fs::current_path()) {
    fs::current_path(path);
  }
  ~CurrentDirectory() {
    std::error_code ec;
    fs::current_path(old_, ec);
  }

 private:
  fs::path old_;
};

std::string quote_json(const std::string& value) {
  std::string out = "\"";
  for (char c : value) {
    if (c == '\\' || c == '"') out += '\\';
    out += c;
  }
  return out + '"';
}

void write_database(const TemporaryProject& project, const fs::path& file,
                    const std::vector<std::string>& arguments) {
  std::string entry = "[{\"directory\":" + quote_json(project.root().string()) +
                      ",\"file\":" + quote_json(file.string()) +
                      ",\"arguments\":[";
  for (std::size_t i = 0; i < arguments.size(); ++i)
    entry += (i ? "," : "") + quote_json(arguments[i]);
  project.write("compile_commands.json", entry + "]}]\n");
}

// Flags that change language options the live session was not built with.
const std::vector<std::vector<std::string>> kFixedFlags = {
    {"-fopenmp"},
    {"-fopenmp-simd"},
    {"-x", "objective-c++"},
    {"-x", "c"},
    {"-fsanitize=address"},
    {"-fmodules"},
    {"-fno-builtin"},
    {"-fms-compatibility"},
    {"-funsigned-char"},
    {"-fshort-wchar"},
    {"-mlong-double-64"},
    {"-fsjlj-exceptions"},
    {"-std=c++98"},
    {"-std=c++03"},
};

// Flags that change options read for each input.
const std::vector<std::vector<std::string>> kLiveFlags = {
    {"-std=c++20"},      {"-std=c++17"},         {"-std=c++11"},
    {"-fno-exceptions"}, {"-fno-rtti"},          {"-fms-extensions"},
    {"-fshort-enums"},   {"-fpack-struct=2"},    {"-ffast-math"},
    {"-fvisibility=hidden"}, {"-fchar8_t"},      {"-Wall"},
    {"-O2"},             {"-fno-builtin-printf"}, {"-fblocks"},
};

TEST(LanguageCompat, GlobalOptionsRejectOptionsFixedAtStartup) {
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  for (const auto& flags : kFixedFlags) {
    error.clear();
    EXPECT_FALSE(cpp->set_compile_options(flags, error)) << flags.back();
    EXPECT_NE(error.find("cpp-repl"), std::string::npos)
        << flags.back() << ": " << error;
    // The rejected flags were not stored: the session keeps working.
    EXPECT_EQ(cpp->evaluate("1 + 1"), "(int) 2\n") << flags.back();
  }
}

TEST(LanguageCompat, FileOptionsRejectOptionsFixedAtStartup) {
  TemporaryProject project;
  const auto source = project.write("c.cpp", "int c_value() { return 3; }\n");
  CurrentDirectory directory(project.root());
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  for (const auto& flags : kFixedFlags) {
    error.clear();
    EXPECT_FALSE(cpp->set_compile_options(flags, error, source.string()))
        << flags.back();
    EXPECT_FALSE(error.empty()) << flags.back();
  }
  // Nothing was stored for the file, so it adds with the session's options.
  ASSERT_TRUE(cpp->add_source(source.string()).ok);
  EXPECT_EQ(cpp->evaluate("c_value()"), "(int) 3\n");
}

TEST(LanguageCompat, GlobalOptionsAcceptOptionsReadForEachInput) {
  for (const auto& flags : kLiveFlags) {
    std::string error;
    auto cpp = CppInterpreter::create({}, error);
    ASSERT_NE(cpp, nullptr) << error;
    ASSERT_TRUE(cpp->set_compile_options(flags, error))
        << flags.back() << ": " << error;
    EXPECT_EQ(cpp->evaluate("int accepted_value = 7; accepted_value"),
              "(int) 7\n")
        << flags.back();
  }
}

TEST(LanguageCompat, DatabaseEntryWithFixedOptionFailsOnlyThatFile) {
  TemporaryProject project;
  const auto bad = project.write("bad.cpp", "int bad_value() { return 1; }\n");
  const auto good = project.write("other/good.cpp", "int good_value() { return 2; }\n");
  write_database(project, bad, {"clang++", "-fopenmp", "-c", "bad.cpp"});
  CurrentDirectory directory(project.root());
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  const auto added = cpp->add_source(bad.string());
  EXPECT_FALSE(added.ok);
  EXPECT_NE(added.message.find("OpenMP"), std::string::npos) << added.message;
  EXPECT_TRUE(cpp->sources().empty());
  EXPECT_EQ(cpp->evaluate("1 + 1"), "(int) 2\n");
  ASSERT_TRUE(cpp->add_source(good.string()).ok);
  EXPECT_EQ(cpp->evaluate("good_value()"), "(int) 2\n");
}

TEST(LanguageCompat, OptionFixedAtStartupIsAcceptedWhenSessionStartedWithIt) {
  std::string error;
  auto cpp = CppInterpreter::create({"-funsigned-char", "-fshort-wchar"}, error);
  ASSERT_NE(cpp, nullptr) << error;
  EXPECT_EQ(cpp->evaluate("(int)(char)200"), "(int) 200\n");
  EXPECT_EQ(cpp->evaluate("sizeof(wchar_t)"), "(unsigned long) 2\n");
  ASSERT_TRUE(cpp->set_compile_options({"-funsigned-char", "-fshort-wchar", "-DX=1"},
                                       error))
      << error;
  // Dropping an option the session was started with is the same conflict.
  EXPECT_FALSE(cpp->set_compile_options({"-DX=1"}, error));
}

TEST(LanguageCompat, StandardCanBeRaisedButNotLoweredBelowCxx11) {
  std::string error;
  auto cpp = CppInterpreter::create({}, error);
  ASSERT_NE(cpp, nullptr) << error;
  EXPECT_FALSE(cpp->set_compile_options({"-std=c++03"}, error));
  EXPECT_NE(error.find("C++11"), std::string::npos) << error;
  ASSERT_TRUE(cpp->set_compile_options({"-std=c++20"}, error)) << error;
  EXPECT_EQ(cpp->evaluate("sizeof(char8_t)"), "(unsigned long) 1\n");
}

}  // namespace
}  // namespace example
