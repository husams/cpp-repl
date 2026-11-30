#include "loaded_symbols.hpp"

#include <dlfcn.h>

#include <algorithm>
#include <cctype>
#include <functional>
#include <iomanip>
#include <sstream>
#include <tuple>

#include "llvm/Demangle/Demangle.h"
#include "native_symbol_cache.hpp"

#ifdef CPP_REPL_RUNTIME_SYMBOLS
#include "native_runtime.hpp"
#endif

namespace example {
namespace {

std::string one_line(const std::string& text) {
  std::string result;
  for (const unsigned char c : text) {
    if (std::iscntrl(c)) {
      result += ' ';
    } else {
      result += static_cast<char>(c);
    }
  }
  return result;
}

// Directories of the running C runtime and dynamic loader. A custom toolchain
// may ship them outside the standard host locations.
const std::vector<std::string>& runtime_directories() {
  static const std::vector<std::string> directories = [] {
    std::vector<std::string> result;
    for (const auto* symbol : {"malloc", "_r_debug"}) {
      Dl_info info{};
      void* address = dlsym(RTLD_DEFAULT, symbol);
      if (!address || !dladdr(address, &info) || !info.dli_fname) continue;
      const std::string path = info.dli_fname;
      const auto slash = path.rfind('/');
      if (slash == std::string::npos || slash == 0) continue;
      const auto directory = path.substr(0, slash + 1);
      if (std::find(result.begin(), result.end(), directory) == result.end())
        result.push_back(directory);
    }
    return result;
  }();
  return directories;
}

}  // namespace

std::string readable_symbol_name(const std::string& mangled) {
  // Some Mach-O symbol sources retain the extra platform underscore.
  const auto name = mangled.rfind("__Z", 0) == 0 ? mangled.substr(1) : mangled;
  return llvm::demangle(name);
}

bool is_system_library(const std::string& path) {
  // Include platform runtimes and system-wide Homebrew toolchain libraries.
  for (const auto* root :
       {"/System/", "/Library/Apple/", "/usr/lib/", "/usr/lib64/", "/lib/",
        "/lib64/", "/opt/homebrew/", "/usr/local/Cellar/", "/usr/local/opt/"}) {
    if (path.rfind(root, 0) == 0) return true;
  }
  for (const auto& directory : runtime_directories()) {
    if (path.rfind(directory, 0) == 0) return true;
  }
  return path == "linux-vdso.so.1" || path == "linux-gate.so.1" ||
         path == "[vdso]";
}

void native_loaded_symbols(const std::regex& library, const std::regex& name,
                           std::vector<LoadedSymbol>& result,
                           bool include_system,
                           const std::string& name_literal) {
#ifdef CPP_REPL_RUNTIME_SYMBOLS
  const auto modules = native_modules();
  prune_native_export_tables(modules);
  for (const auto& module : modules) {
    if ((!include_system && is_system_library(module.path)) ||
        !std::regex_search(module.path, library))
      continue;
    const auto table = native_export_table(module);
    for (std::size_t row = 0; row < table->size(); ++row) {
      const auto readable = table->readable(row);
      if (!name_literal.empty() && readable.find(name_literal) == std::string_view::npos)
        continue;
      if (!std::regex_search(readable.data(), readable.data() + readable.size(), name)) continue;
      std::string kind = table->function(row) ? "function" : "variable";
      for (const auto* prefix : {"vtable for ", "VTT for ", "typeinfo for ",
                                 "typeinfo name for ", "guard variable for "}) {
        if (readable.rfind(prefix, 0) == 0) {
          kind =
              std::string(prefix).substr(0, std::string(prefix).find(" for "));
          break;
        }
      }
      result.push_back({module.path, kind, std::string(readable),
                        std::string(table->mangled(row)), table->address(row)});
    }
  }
#else
  (void)library;
  (void)name;
  (void)result;
  (void)include_system;
  (void)name_literal;
#endif
}

std::size_t native_export_count(const std::string& library_path) {
#ifdef CPP_REPL_RUNTIME_SYMBOLS
  for (const auto& module : native_modules())
    if (module.path == library_path) return native_export_table(module)->size();
#else
  (void)library_path;
#endif
  return 0;
}

void SymbolNames::add(std::string name) {
  owned.push_back(one_line(name));
  names.push_back(owned.back());
}

void native_symbol_names(const std::regex& library, const std::string& name_pattern,
                         bool include_system, SymbolNames& result) {
#ifdef CPP_REPL_RUNTIME_SYMBOLS
  std::regex name;
  const bool every_name = name_pattern.empty();
  if (!every_name) name.assign(name_pattern, std::regex::ECMAScript);
  const auto literal = required_literal(name_pattern);
  const auto modules = native_modules();
  prune_native_export_tables(modules);
  for (const auto& module : modules) {
    if ((!include_system && is_system_library(module.path)) ||
        !std::regex_search(module.path, library))
      continue;
    auto table = native_export_table(module);
    for (std::size_t row = 0; row < table->size(); ++row) {
      const auto readable = table->readable(row);
      if (!literal.empty() && readable.find(literal) == std::string_view::npos) continue;
      if (!every_name &&
          !std::regex_search(readable.data(), readable.data() + readable.size(), name))
        continue;
      if (table->has_control_characters()) {
        result.add(std::string(readable));
      } else {
        result.names.push_back(readable);
      }
    }
    result.tables.push_back(std::move(table));
  }
#else
  (void)library;
  (void)name_pattern;
  (void)include_system;
  (void)result;
#endif
}

void native_undefined_symbols(const std::regex& library, const std::regex& name,
                              std::vector<LoadedSymbol>& result,
                              bool include_system) {
#ifdef CPP_REPL_RUNTIME_SYMBOLS
  for (const auto& module : native_modules()) {
    if ((!include_system && is_system_library(module.path)) ||
        !std::regex_search(module.path, library))
      continue;
    for (const auto& symbol :
         native_imports(module, [&](const std::string& mangled) {
           return std::regex_search(readable_symbol_name(mangled), name);
         })) {
      if (!symbol.address)
        result.push_back({module.path, symbol.kind,
                          readable_symbol_name(symbol.name), symbol.name});
    }
  }
#else
  (void)library;
  (void)name;
  (void)result;
  (void)include_system;
#endif
}

std::string format_symbol_names(std::vector<std::string_view> names, std::size_t limit) {
  // Open addressing over name positions: listing hundreds of thousands of
  // names must not allocate a node for each.
  std::vector<std::uint32_t> slots;
  std::size_t capacity = 16;
  while (capacity < names.size() * 2) capacity *= 2;
  slots.assign(capacity, 0);
  const std::hash<std::string_view> hash;
  std::size_t kept = 0;
  for (std::size_t i = 0; i < names.size(); ++i) {
    const auto name = names[i];
    std::size_t slot = hash(name) & (capacity - 1);
    bool duplicate = false;
    while (slots[slot]) {
      if (names[slots[slot] - 1] == name) {
        duplicate = true;
        break;
      }
      slot = (slot + 1) & (capacity - 1);
    }
    if (duplicate) continue;
    names[kept] = name;
    slots[slot] = static_cast<std::uint32_t>(++kept);
  }
  names.resize(kept);
  const auto shown = limit && kept > limit ? limit : kept;
  if (shown < kept) {
    std::partial_sort(names.begin(), names.begin() + shown, names.end());
  } else {
    std::sort(names.begin(), names.end());
  }
  std::string result;
  for (std::size_t i = 0; i < shown; ++i) {
    result.append(names[i]);
    result += '\n';
  }
  if (shown < kept)
    result += "... " + std::to_string(kept - shown) + " more (add \"max all\" to list every name)\n";
  return result;
}

std::string format_loaded_symbols(std::vector<LoadedSymbol> symbols) {
  std::vector<std::string> names;
  for (const auto& symbol : symbols) names.push_back(one_line(symbol.name));
  return format_symbol_names(std::vector<std::string_view>(names.begin(), names.end()));
}

}  // namespace example
