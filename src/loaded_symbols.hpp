#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

namespace example {

class NativeExportTable;

struct LoadedSymbol {
  std::string library;
  std::string kind;
  std::string name;
  std::string mangled;
  std::uintptr_t address = 0;
};

std::string readable_symbol_name(const std::string& mangled);
bool is_system_library(const std::string& path);

// Enumerate defined exports of images currently loaded in the process. Filters
// use regex_search; library filtering happens before symbol enumeration. A
// name_literal that every match of the name regex must contain (see
// required_literal) lets names without it skip the regex engine.
void native_loaded_symbols(const std::regex& library, const std::regex& name,
                           std::vector<LoadedSymbol>& result,
                           bool include_system = true,
                           const std::string& name_literal = {});
// Unresolved imports only; imports bound to existing storage are omitted.
// Number of defined exports of the loaded image with this path (0 if none).
std::size_t native_export_count(const std::string& library_path);
void native_undefined_symbols(const std::regex& library, const std::regex& name,
                              std::vector<LoadedSymbol>& result,
                              bool include_system = false);
std::string format_loaded_symbols(std::vector<LoadedSymbol> symbols);

// Names of matching native exports, without copying them: the views point into
// cached export tables kept alive by `tables`, or into `owned`.
struct SymbolNames {
  std::vector<std::shared_ptr<const NativeExportTable>> tables;
  std::deque<std::string> owned;
  std::vector<std::string_view> names;
  void add(std::string name);  // copies the name into `owned`
};
// The name pattern is an ECMAScript regex; an empty one matches every name.
void native_symbol_names(const std::regex& library, const std::string& name_pattern,
                         bool include_system, SymbolNames& result);
// Sorted, unique, one line per name. With a nonzero limit only the first
// `limit` names are listed, followed by a line saying how many were left out.
std::string format_symbol_names(std::vector<std::string_view> names, std::size_t limit = 0);

}  // namespace example
