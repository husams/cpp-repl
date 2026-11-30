#include "block_add.hpp"

#include <glob.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <regex>
#include <set>
#include <sstream>

#include "cpp_lexer.hpp"
#include "library_manager.hpp"
#include "project_compilation_database.hpp"

namespace example {
namespace {

namespace fs = std::filesystem;

bool has_wildcard(const std::string& text) {
  return text.find_first_of("*?[") != std::string::npos;
}

bool cpp_extension(const fs::path& path) {
  const std::string extension = path.extension().string();
  return extension == ".cpp" || extension == ".cc" || extension == ".cxx" ||
         extension == ".c++" || extension == ".cp" || extension == ".C";
}

bool hidden_directory(const fs::path& path) {
  const std::string name = path.filename().string();
  return name.size() > 1 && name[0] == '.';
}

std::string canonical_name(const fs::path& path) {
  std::error_code ec;
  const auto canonical = fs::canonical(path, ec);
  return ec ? std::string() : canonical.string();
}

std::vector<std::string> directory_sources(const fs::path& directory, bool recursive) {
  std::vector<std::string> found;
  std::error_code ec;
  if (recursive) {
    fs::recursive_directory_iterator it(directory, fs::directory_options::skip_permission_denied,
                                        ec);
    for (const fs::recursive_directory_iterator end; !ec && it != end; it.increment(ec)) {
      std::error_code status;
      if (it->is_directory(status) && hidden_directory(it->path())) {
        it.disable_recursion_pending();
        continue;
      }
      if (it->is_regular_file(status) && cpp_extension(it->path()))
        found.push_back(it->path().string());
    }
  } else {
    for (fs::directory_iterator it(directory, fs::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
      std::error_code status;
      if (it->is_regular_file(status) && cpp_extension(it->path()))
        found.push_back(it->path().string());
    }
  }
  return found;
}

}  // namespace

bool is_block_add(const std::vector<std::string>& operands, const BlockAddOptions& options) {
  if (options.recursive || options.from_db || options.dry_run || options.keep_going ||
      options.verbose || options.with_main || options.no_probe || !options.exclude.empty())
    return true;
  if (operands.size() > 1) return true;
  if (operands.empty()) return false;
  std::error_code ec;
  const fs::path path = expand_home(operands.front());
  if (fs::is_directory(path, ec)) return true;
  return has_wildcard(operands.front()) && !fs::exists(path, ec);
}

bool defines_main(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  std::ostringstream text;
  text << in.rdbuf();
  const std::string source = text.str();
  const LexResult lexed = lex_cpp(source);
  const auto& tokens = lexed.tokens;
  const auto spelling = [&](const Token& token) {
    return std::string_view(source).substr(token.begin, token.end - token.begin);
  };
  int braces = 0;
  for (std::size_t i = 0; i < tokens.size(); ++i) {
    const Token& token = tokens[i];
    if (token.kind == TokenKind::Bracket || token.kind == TokenKind::UnmatchedBracket) {
      const char c = source[token.begin];
      braces += c == '{' ? 1 : c == '}' ? -1 : 0;
      continue;
    }
    // A function named main at namespace scope (braces of namespaces and
    // extern "C" blocks are not tracked, so only plain top-level code counts).
    if (braces != 0 || token.kind != TokenKind::Identifier || spelling(token) != "main" || i == 0 ||
        i + 1 >= tokens.size() || spelling(tokens[i + 1]) != "(")
      continue;
    const std::string_view before = spelling(tokens[i - 1]);
    if (before == "::" || before == "." || before == "->" || before == "~" || before == "=" ||
        before == "," || before == "(" || before == "return")
      continue;
    // A definition has a body after the parameter list; a prototype ends in ';'.
    std::size_t j = i + 1;
    int parens = 0;
    for (; j < tokens.size(); ++j) {
      const char c = source[tokens[j].begin];
      if (tokens[j].kind == TokenKind::Bracket) {
        parens += c == '(' ? 1 : c == ')' ? -1 : 0;
        if (parens == 0) break;
      }
    }
    for (++j; j < tokens.size(); ++j) {
      const std::string_view next = spelling(tokens[j]);
      if (next == "{") return true;
      if (next == ";" || next == "=" || next == ",") break;
    }
  }
  return false;
}

namespace {
BlockAddSelection select_block_sources_impl(const std::vector<std::string>& operands,
                                            const BlockAddOptions& options,
                                            const ProjectCompilationDatabase* database,
                                            std::size_t& excluded,
                                            std::vector<std::string>& skipped_main);
}  // namespace

BlockAddSelection select_block_sources(const std::vector<std::string>& operands,
                                       const BlockAddOptions& options,
                                       const ProjectCompilationDatabase* database) {
  std::size_t excluded = 0;
  std::vector<std::string> skipped_main;
  BlockAddSelection selection =
      select_block_sources_impl(operands, options, database, excluded, skipped_main);
  if (excluded)
    selection.notes.insert(selection.notes.begin(), "excluded " + std::to_string(excluded) +
                                                        " files that match --exclude");
  const std::size_t shown = std::min<std::size_t>(skipped_main.size(), 5);
  for (std::size_t i = 0; i < shown; ++i)
    selection.notes.push_back("skipped, defines main: " + skipped_main[i]);
  if (skipped_main.size() > shown)
    selection.notes.push_back("skipped, defines main: " + std::to_string(skipped_main.size() - shown) +
                              " more files (--with-main keeps them)");
  return selection;
}

namespace {
BlockAddSelection select_block_sources_impl(const std::vector<std::string>& operands,
                                            const BlockAddOptions& options,
                                            const ProjectCompilationDatabase* database,
                                            std::size_t& excluded,
                                            std::vector<std::string>& skipped_main) {
  BlockAddSelection selection;
  std::optional<std::regex> exclude;
  if (!options.exclude.empty()) {
    try {
      exclude.emplace(options.exclude, std::regex::ECMAScript);
    } catch (const std::regex_error& failure) {
      selection.errors.push_back("invalid --exclude regex: " + std::string(failure.what()));
      return selection;
    }
  }
  std::set<std::string> seen;
  const auto take = [&](const std::string& name, bool expanded) {
    if (name.empty() || name.find_first_of("\"\n") != std::string::npos) {
      selection.errors.push_back("cannot #include a file name with '\"' or a newline: " + name);
      return;
    }
    if (exclude && std::regex_search(name, *exclude)) {
      ++excluded;
      return;
    }
    if (!seen.insert(name).second) return;
    if (expanded && !options.with_main && defines_main(name)) {
      skipped_main.push_back(name);
      return;
    }
    selection.files.push_back(name);
  };

  if (options.from_db) {
    if (!database || database->path().empty()) {
      selection.errors.push_back("--from-db: no compilation database was loaded");
      return selection;
    }
    std::vector<std::string> directories;
    for (const auto& operand : operands) {
      std::error_code ec;
      const auto canonical = canonical_name(expand_home(operand));
      if (canonical.empty() || !fs::is_directory(canonical, ec))
        selection.errors.push_back("--from-db expects directories: " + operand);
      else
        directories.push_back(canonical);
    }
    if (!selection.errors.empty()) return selection;
    if (directories.empty()) directories.push_back("");
    for (const auto& directory : directories) {
      auto files = database->files_under(directory);
      std::sort(files.begin(), files.end());
      if (files.empty())
        selection.errors.push_back("no translation units in the compilation database under " +
                                   (directory.empty() ? std::string("the project") : directory));
      for (const auto& file : files) {
        std::error_code ec;
        if (!fs::is_regular_file(file, ec)) {
          selection.notes.push_back("missing on disk: " + file);
          continue;
        }
        take(canonical_name(file), true);
      }
    }
    return selection;
  }

  for (const auto& operand : operands) {
    const fs::path path = expand_home(operand);
    std::error_code ec;
    if (fs::is_directory(path, ec)) {
      auto files = directory_sources(path, options.recursive);
      std::sort(files.begin(), files.end());
      if (files.empty()) selection.errors.push_back("no C++ source files in " + operand);
      for (const auto& file : files) take(canonical_name(file), true);
    } else if (has_wildcard(operand) && !fs::exists(path, ec)) {
      glob_t matches{};
      const int rc = glob(path.string().c_str(), GLOB_NOSORT, nullptr, &matches);
      std::vector<std::string> files;
      if (rc == 0)
        for (std::size_t i = 0; i < matches.gl_pathc; ++i) {
          const fs::path match = matches.gl_pathv[i];
          std::error_code status;
          if (fs::is_regular_file(match, status) && cpp_extension(match))
            files.push_back(match.string());
          else if (options.recursive && fs::is_directory(match, status))
            for (auto& file : directory_sources(match, true)) files.push_back(std::move(file));
        }
      globfree(&matches);
      std::sort(files.begin(), files.end());
      if (files.empty()) selection.errors.push_back("no C++ source files match " + operand);
      for (const auto& file : files) take(canonical_name(file), true);
    } else {
      const std::string name = canonical_name(path);
      if (name.empty())
        selection.errors.push_back("no such file: " + operand);
      else if (!fs::is_regular_file(name, ec))
        selection.errors.push_back("not a regular file: " + operand);
      else
        take(name, false);
    }
  }
  return selection;
}

}  // namespace

std::vector<std::string> format_block_add_report(const BlockAddReport& report,
                                                 const BlockAddOptions& options) {
  std::vector<std::string> lines;
  for (const auto& error : report.errors) lines.push_back("error: " + error);
  for (const auto& note : report.notes) lines.push_back("note: " + note);
  for (const auto& line : report.plan) lines.push_back(line);
  if (options.dry_run) return lines;
  // Paths below the working directory are shown relative to it.
  std::error_code ec;
  const std::string prefix = fs::current_path(ec).string() + "/";
  const auto shorten = [&](std::string text) {
    if (ec) return text;
    for (std::size_t at = 0; (at = text.find(prefix, at)) != std::string::npos;)
      text.erase(at, prefix.size());
    return text;
  };
  // Files that could not be parsed first; files that only lack a symbol come
  // after them, because they are usually the fallout.
  std::vector<const BlockAddReport::Failure*> ordered;
  const auto lacks_symbol = [](const BlockAddReport::Failure& failure) {
    return failure.message.rfind("undefined symbol", 0) == 0;
  };
  for (const auto& failure : report.failures)
    if (!lacks_symbol(failure)) ordered.push_back(&failure);
  for (const auto& failure : report.failures)
    if (lacks_symbol(failure)) ordered.push_back(&failure);
  constexpr std::size_t shown_failures = 40;
  std::size_t listed = 0;
  for (const auto* failure : ordered) {
    if (++listed > shown_failures) break;
    lines.push_back(shorten("error: " + (failure->message.compare(0, failure->file.size(),
                                                                  failure->file) == 0
                                             ? failure->message
                                             : failure->file + ": " + failure->message)));
  }
  if (report.failures.size() > shown_failures)
    lines.push_back("error: and " + std::to_string(report.failures.size() - shown_failures) +
                    " more failed files; add one alone to see its full diagnostics");
  if (report.total == 0) {
    if (report.errors.empty()) lines.push_back("no files to add");
    return lines;
  }
  std::ostringstream summary;
  if (report.rolled_back && report.failures.empty())
    summary << "error: added 0 of " << report.total << " files; the batch was undone";
  else if (report.rolled_back)
    summary << "error: added 0 of " << report.total << " files (" << report.failures.size()
            << " failed); nothing was changed (--keep-going adds the files that load)";
  else if (report.failures.empty())
    summary << "added " << report.added.size() << " of " << report.total << " files";
  else
    summary << "added " << report.added.size() << " of " << report.total << " files ("
            << report.failures.size() << " failed)";
  lines.push_back(summary.str());
  return lines;
}

}  // namespace example
