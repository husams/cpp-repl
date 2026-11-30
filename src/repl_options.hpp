#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace example {

inline constexpr std::array<std::string_view, 8> repl_option_names = {
    "print_values", "keep_hints", "theme", "hint_delay", "print_depth", "print_elements",
    "pager", "history_size"};

struct ReplOptions {
  bool print_values = true;
  bool keep_hints = true;
  std::size_t print_depth = 3;      // nesting levels of a printed value
  std::size_t print_elements = 100;  // elements of an array or container
  bool pager = true;                 // "auto": long listings go through $PAGER; false: "off"
  std::size_t history_size = 1000;   // lines of line history; 0 keeps none
};

inline std::optional<bool> get_repl_option(const ReplOptions& options, std::string_view name) {
  if (name == "print_values") {
    return options.print_values;
  }
  if (name == "keep_hints") {
    return options.keep_hints;
  }
  return std::nullopt;
}

inline bool set_repl_option(ReplOptions& options, std::string_view name, bool value) {
  if (name == "print_values") {
    options.print_values = value;
  } else if (name == "keep_hints") {
    options.keep_hints = value;
  } else {
    return false;
  }
  return true;
}

} // namespace example
