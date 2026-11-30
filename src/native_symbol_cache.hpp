#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace example {

struct NativeModule;

// Export table and demangled names of one loaded native image. Reading an ELF
// or Mach-O export table and demangling every name costs far more than any
// command that needs them, so the result is kept until the image is unloaded
// or its file changes. Tables are immutable once built.
class NativeExportTable {
 public:
  std::size_t size() const { return rows_.size(); }
  std::string_view mangled(std::size_t row) const;
  std::string_view readable(std::size_t row) const;
  std::uintptr_t address(std::size_t row) const { return rows_[row].address; }
  bool function(std::size_t row) const { return rows_[row].function; }
  // True when some name holds a control character, which listings blank out.
  bool has_control_characters() const { return control_characters_; }
  // Row numbers ordered by readable name; built on first use.
  const std::vector<std::uint32_t>& by_readable() const;
  // Memory held by the table, including the sorted index when built.
  std::size_t memory_bytes() const;

 private:
  friend class NativeExportCache;
  struct Row {
    std::uint32_t mangled, mangled_size, readable, readable_size;
    std::uintptr_t address;
    bool function;
  };
  std::vector<Row> rows_;
  std::string text_;
  bool control_characters_ = false;
  mutable std::once_flag sorted_once_;
  mutable std::vector<std::uint32_t> sorted_;
};

struct NativeExportCacheStats {
  std::size_t tables = 0;  // images currently cached
  std::size_t builds = 0;  // tables built since the process started
  std::size_t hits = 0;    // lookups served without a build
  std::size_t bytes = 0;   // memory held by cached tables
};

// The table for a loaded module, built on first use. A table is rebuilt when
// the image's file (device, inode, size or modification time) or its load
// address changed.
std::shared_ptr<const NativeExportTable> native_export_table(const NativeModule& module);
// Forget tables of images that are no longer loaded.
void prune_native_export_tables(const std::vector<NativeModule>& loaded);
NativeExportCacheStats native_export_cache_stats();
void clear_native_export_cache();

// A substring every string matched by this ECMAScript pattern must contain, or
// an empty string when none can be proven. Used to skip the regex engine for
// names that cannot match; never changes which names match.
std::string required_literal(const std::string& pattern);

// Qualified names of native exports (not system libraries) that start with the
// typed text, for command operand completion. Scope levels below the typed
// text collapse to "scope::" when more than `limit` names would match.
std::vector<std::string> native_export_completions(const std::string& typed, std::size_t limit);

}  // namespace example
