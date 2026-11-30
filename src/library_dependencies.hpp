#pragma once

#include <string>
#include <utility>
#include <vector>

namespace example {

struct LibraryBinaryInfo {
  std::vector<std::string> dependencies;
  std::vector<std::pair<std::string, std::string>> search_paths;
};

// Read loader metadata without changing the file or loading its code.
LibraryBinaryInfo library_binary_info(const std::string& path);
// Empty when `path` can be handed to dlopen. Otherwise why not: an ELF file
// whose segments extend past the end of the file (a truncated copy) is mapped
// without complaint and then kills the process with SIGBUS on first touch.
std::string library_load_problem(const std::string& path);
std::string executable_path();

} // namespace example
