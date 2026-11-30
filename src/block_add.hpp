#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace example {

class ProjectCompilationDatabase;

// %add <file|dir|glob>... [--recursive] [--exclude <regex>] [--from-db]
//      [--dry-run] [--keep-going] [--verbose] [--with-main] [--no-probe]
struct BlockAddOptions {
  bool recursive = false;   // descend into subdirectories
  bool from_db = false;     // take the translation units the database lists
  bool dry_run = false;     // print the file list and grouping, add nothing
  bool keep_going = false;  // keep the sound files when others fail
  bool verbose = false;     // print every diagnostic as it happens
  bool with_main = false;   // do not skip files that define main
  bool no_probe = false;    // parse in this session only, without a trial pass in a child process
  std::string exclude;      // ECMAScript regex, searched in the full path
};

// True when %add should treat the operands as a batch: more than one operand,
// a directory or a glob, or any option. A single plain file keeps the old path.
bool is_block_add(const std::vector<std::string>& operands, const BlockAddOptions& options);

struct BlockAddSelection {
  std::vector<std::string> files;   // canonical paths: operands in order, each expansion sorted
  std::vector<std::string> notes;   // skipped files and similar, one line each
  std::vector<std::string> errors;  // operands that selected nothing or cannot be used
};

// Expand directories, globs and --from-db into C++ source files.
BlockAddSelection select_block_sources(const std::vector<std::string>& operands,
                                       const BlockAddOptions& options,
                                       const ProjectCompilationDatabase* database);

// True if the file's top level defines main().
bool defines_main(const std::string& path);

struct BlockAddReport {
  struct Failure {
    std::string file;
    std::string message;
  };
  bool ok = true;           // no file failed and no operand was rejected
  bool rolled_back = false;  // a failure undid the whole batch
  std::size_t total = 0;    // files the command tried to add
  std::vector<std::string> added;
  std::vector<Failure> failures;
  std::vector<std::string> notes;
  std::vector<std::string> errors;
  std::vector<std::string> plan;  // --dry-run: the file list and its grouping
};

// Summary lines for the console.
std::vector<std::string> format_block_add_report(const BlockAddReport& report,
                                                 const BlockAddOptions& options);

}  // namespace example
