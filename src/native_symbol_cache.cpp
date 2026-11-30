#include "native_symbol_cache.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <set>

#include "file_stamp.hpp"
#include "loaded_symbols.hpp"
#ifdef CPP_REPL_RUNTIME_SYMBOLS
#include "native_runtime.hpp"
#endif

namespace example {

std::string_view NativeExportTable::mangled(std::size_t row) const {
  const auto& entry = rows_[row];
  return std::string_view(text_).substr(entry.mangled, entry.mangled_size);
}

std::string_view NativeExportTable::readable(std::size_t row) const {
  const auto& entry = rows_[row];
  return std::string_view(text_).substr(entry.readable, entry.readable_size);
}

const std::vector<std::uint32_t>& NativeExportTable::by_readable() const {
  std::call_once(sorted_once_, [this] {
    sorted_.resize(rows_.size());
    for (std::size_t i = 0; i < sorted_.size(); ++i) sorted_[i] = static_cast<std::uint32_t>(i);
    std::sort(sorted_.begin(), sorted_.end(), [this](std::uint32_t a, std::uint32_t b) {
      const auto left = readable(a), right = readable(b);
      return left != right ? left < right : a < b;
    });
  });
  return sorted_;
}

std::size_t NativeExportTable::memory_bytes() const {
  return sizeof(*this) + rows_.capacity() * sizeof(Row) + text_.capacity() +
         sorted_.capacity() * sizeof(std::uint32_t);
}

#ifdef CPP_REPL_RUNTIME_SYMBOLS
class NativeExportCache {
 public:
  static NativeExportCache& instance() {
    static NativeExportCache cache;
    return cache;
  }

  std::shared_ptr<const NativeExportTable> table(const NativeModule& module) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto stamp = stat_file(module.path);
    auto found = entries_.find(module.path);
    if (found != entries_.end() && found->second.stamp == stamp &&
        found->second.base == module.base && found->second.bias == module.bias) {
      ++hits_;
      return found->second.table;
    }
    auto built = build(module);
    entries_[module.path] = {stamp, module.base, module.bias, built};
    ++builds_;
    return built;
  }

  void prune(const std::vector<NativeModule>& loaded) {
    std::set<std::string> paths;
    for (const auto& module : loaded) paths.insert(module.path);
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto entry = entries_.begin(); entry != entries_.end();)
      entry = paths.count(entry->first) ? std::next(entry) : entries_.erase(entry);
  }

  NativeExportCacheStats stats() {
    std::lock_guard<std::mutex> lock(mutex_);
    NativeExportCacheStats result;
    result.tables = entries_.size();
    result.builds = builds_;
    result.hits = hits_;
    for (const auto& entry : entries_) result.bytes += entry.second.table->memory_bytes();
    return result;
  }

  void clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
  }

 private:
  struct Entry {
    std::optional<FileStamp> stamp;
    std::uintptr_t base = 0, bias = 0;
    std::shared_ptr<const NativeExportTable> table;
  };

  static std::shared_ptr<const NativeExportTable> build(const NativeModule& module) {
    auto table = std::make_shared<NativeExportTable>();
    const auto exports = native_exports(module);
    table->rows_.reserve(exports.size());
    for (const auto& item : exports) {
      const auto readable = readable_symbol_name(item.name);
      // Offsets are 32 bits wide; a module with 4 GB of names is cut short.
      if (table->text_.size() + item.name.size() + readable.size() >= UINT32_MAX) break;
      NativeExportTable::Row row{};
      row.mangled = static_cast<std::uint32_t>(table->text_.size());
      row.mangled_size = static_cast<std::uint32_t>(item.name.size());
      table->text_ += item.name;
      row.readable = static_cast<std::uint32_t>(table->text_.size());
      row.readable_size = static_cast<std::uint32_t>(readable.size());
      table->text_ += readable;
      row.address = item.address;
      row.function = item.function;
      if (!table->control_characters_)
        table->control_characters_ =
            std::any_of(readable.begin(), readable.end(),
                        [](unsigned char c) { return std::iscntrl(c) != 0; });
      table->rows_.push_back(row);
    }
    table->rows_.shrink_to_fit();
    table->text_.shrink_to_fit();
    return table;
  }

  std::mutex mutex_;
  std::map<std::string, Entry> entries_;
  std::size_t builds_ = 0, hits_ = 0;
};

std::shared_ptr<const NativeExportTable> native_export_table(const NativeModule& module) {
  return NativeExportCache::instance().table(module);
}

void prune_native_export_tables(const std::vector<NativeModule>& loaded) {
  NativeExportCache::instance().prune(loaded);
}

NativeExportCacheStats native_export_cache_stats() { return NativeExportCache::instance().stats(); }
void clear_native_export_cache() { NativeExportCache::instance().clear(); }
#else
std::shared_ptr<const NativeExportTable> native_export_table(const NativeModule&) {
  return std::make_shared<NativeExportTable>();
}
void prune_native_export_tables(const std::vector<NativeModule>&) {}
NativeExportCacheStats native_export_cache_stats() { return {}; }
void clear_native_export_cache() {}
#endif

std::string required_literal(const std::string& pattern) {
  std::string best, run;
  const auto flush = [&] {
    if (run.size() > best.size()) best = run;
    run.clear();
  };
  int depth = 0;
  const auto size = pattern.size();
  for (std::size_t i = 0; i < size; ++i) {
    const char c = pattern[i];
    if (c == '\\') {
      if (i + 1 == size) return {};
      const char escaped = pattern[++i];
      if (std::strchr("^$\\.*+?()[]{}|/-", escaped)) {
        if (depth == 0) run.push_back(escaped);
      } else if (std::strchr("dDwWsSbB", escaped)) {
        if (depth == 0) flush();
      } else {
        // Hex, unicode and control escapes consume more characters, and a
        // back reference depends on a group; give up rather than guess.
        return {};
      }
      continue;
    }
    if (c == '[') {
      if (depth == 0) flush();
      std::size_t end = i + 1;
      while (end < size && pattern[end] != ']') end += pattern[end] == '\\' ? 2 : 1;
      if (end >= size) return {};
      i = end;
      continue;
    }
    if (c == '(') {
      if (depth == 0) flush();
      ++depth;
      continue;
    }
    if (c == ')') {
      if (--depth < 0) return {};
      if (depth == 0) flush();
      continue;
    }
    if (depth > 0) continue;
    switch (c) {
      case '|':
        return {};
      case '^':
      case '$':
      case '.':
        flush();
        break;
      case '*':
      case '?':
        if (!run.empty()) run.pop_back();
        flush();
        break;
      case '+':
        flush();
        break;
      case '{': {
        // A bounded repeat may allow zero occurrences of the previous atom.
        const auto end = pattern.find('}', i);
        if (end == std::string::npos) return {};
        if (!run.empty()) run.pop_back();
        flush();
        i = end;
        break;
      }
      default:
        run.push_back(c);
    }
  }
  if (depth != 0) return {};
  flush();
  return best;
}

#ifdef CPP_REPL_RUNTIME_SYMBOLS
namespace {

// Offset of the parameter list in a demangled name, or npos. Template
// arguments and the "()" of operator() are skipped.
std::size_t parameter_list(std::string_view name) {
  int depth = 0;
  for (std::size_t i = 0; i < name.size(); ++i) {
    const char c = name[i];
    if (name.compare(i, 8, "operator") == 0 && (i == 0 || name[i - 1] == ':')) {
      i += 8;
      while (i < name.size() && name[i] == ' ') ++i;
      if (name.compare(i, 2, "()") == 0) {
        i += 1;
      } else {
        while (i < name.size() && std::strchr("<>=!&|+-*/%^~,[]", name[i])) ++i;
        --i;
      }
      continue;
    }
    if (c == '<') {
      ++depth;
    } else if (c == '>') {
      if (depth > 0) --depth;
    } else if (c == '(' && depth == 0) {
      return i;
    }
  }
  return std::string_view::npos;
}

}  // namespace

std::vector<std::string> native_export_completions(const std::string& typed_text,
                                                   std::size_t limit) {
  std::vector<std::string> result;
  const bool global = typed_text.rfind("::", 0) == 0;
  const std::string typed = global ? typed_text.substr(2) : typed_text;
  if (typed.rfind("_Z", 0) == 0 || typed.rfind("__Z", 0) == 0 || limit == 0) return result;
  const bool with_parameters = typed.find('(') != std::string::npos;
  const auto modules = native_modules();
  prune_native_export_tables(modules);
  std::set<std::string> found;
  const std::string_view prefix = typed;
  for (const auto& module : modules) {
    if (module.main || is_system_library(module.path)) continue;
    const auto table = native_export_table(module);
    const auto& order = table->by_readable();
    const auto starts = [&](std::string_view text, std::string_view with) {
      return text.compare(0, with.size(), with) == 0;
    };
    // Rows sharing a prefix are contiguous, so a scope is skipped in one step.
    const auto first_after = [&](std::size_t from, std::string_view with) {
      return static_cast<std::size_t>(
          std::partition_point(order.begin() + from, order.end(),
                               [&](std::uint32_t row) {
                                 const auto text = table->readable(row);
                                 return text.compare(0, with.size(), with) <= 0;
                               }) -
          order.begin());
    };
    std::size_t at = std::partition_point(order.begin(), order.end(), [&](std::uint32_t row) {
                       return table->readable(row) < prefix;
                     }) - order.begin();
    std::size_t visited = 0;
    while (at < order.size() && starts(table->readable(order[at]), prefix)) {
      const auto text = table->readable(order[at]);
      std::string candidate;
      std::size_t next = at + 1;
      if (with_parameters) {
        candidate = std::string(text);
      } else {
        const auto tail_scope = text.find("::", prefix.size());
        const auto template_or_call = text.find_first_of("<(", prefix.size());
        if (tail_scope != std::string_view::npos && tail_scope < template_or_call) {
          candidate = std::string(text.substr(0, tail_scope + 2));
          next = std::max(next, first_after(at, candidate));
        } else {
          const auto end = parameter_list(text);
          candidate = std::string(text.substr(0, end));
        }
      }
      // A name with a space ("operator new", "vtable for X") cannot be completed
      // as one word, unless the user is already typing its parameter list.
      if (with_parameters || candidate.find(' ') == std::string::npos)
        found.insert(std::move(candidate));
      at = next;
      if (++visited > 50000) break;
    }
  }
  result.assign(found.begin(), found.end());
  if (result.size() > limit) {
    // Keep the first and last names so the common prefix of the whole set is
    // what the editor inserts, then fill from the front.
    std::string last = result.back();
    result.resize(limit - 1);
    result.push_back(std::move(last));
  }
  if (global)
    for (auto& name : result) name.insert(0, "::");
  return result;
}
#else
std::vector<std::string> native_export_completions(const std::string&, std::size_t) { return {}; }
#endif

}  // namespace example
