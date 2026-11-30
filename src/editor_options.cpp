#include "editor_options.hpp"

#include <algorithm>
#include <cctype>

#include "editor_theme.hpp"
#include "session_state.hpp"

namespace example {

namespace {

bool is_boolean_option(std::string_view name) {
  return name == "print_values" || name == "keep_hints";
}

std::optional<int> parse_milliseconds(std::string_view text) {
  if (text.empty() || text.size() > 5 ||
      !std::all_of(text.begin(), text.end(),
                   [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; })) {
    return std::nullopt;
  }
  int value = 0;
  for (const char c : text) value = value * 10 + (c - '0');
  if (value > kMaxHintDelayMs) return std::nullopt;
  return value;
}

// print_depth and print_elements: decimal digits only, 1 to 100000.
std::optional<std::size_t> parse_count(std::string_view text) {
  if (text.empty() || text.size() > 6) return std::nullopt;
  std::size_t value = 0;
  for (const char digit : text) {
    if (digit < '0' || digit > '9') return std::nullopt;
    value = value * 10 + static_cast<std::size_t>(digit - '0');
  }
  if (value < 1 || value > 100000) return std::nullopt;
  return value;
}

bool is_count_option(std::string_view name) {
  return name == "print_depth" || name == "print_elements";
}

}  // namespace

std::optional<std::string> get_option_text(const ReplOptions& options, std::string_view name) {
  if (name == "theme") return std::string(theme_name(current_theme()));
  if (name == "hint_delay") return std::to_string(hint_delay_ms());
  if (name == "print_depth") return std::to_string(options.print_depth);
  if (name == "print_elements") return std::to_string(options.print_elements);
  if (name == "pager") return std::string(options.pager ? "auto" : "off");
  if (name == "history_size") return std::to_string(options.history_size);
  if (const auto value = get_repl_option(options, name)) return *value ? "true" : "false";
  return std::nullopt;
}

std::string option_value_error(std::string_view name, std::string_view value) {
  if (is_boolean_option(name)) {
    return value == "true" || value == "false" ? std::string() : "expected true or false";
  }
  if (name == "theme") {
    return parse_theme(value) ? std::string() : "expected dark, light or none";
  }
  if (name == "hint_delay") {
    return parse_milliseconds(value)
               ? std::string()
               : "expected a delay in milliseconds from 0 to " + std::to_string(kMaxHintDelayMs);
  }
  if (is_count_option(name)) {
    return parse_count(value) ? std::string() : "expected a number from 1 to 100000";
  }
  if (name == "pager") {
    return value == "auto" || value == "off" ? std::string() : "expected auto or off";
  }
  if (name == "history_size") {
    return parse_history_size(std::string(value))
               ? std::string()
               : "expected a number of lines from 0 to 999999999";
  }
  return "unknown option";
}

bool set_option_text(ReplOptions& options, std::string_view name, std::string_view value) {
  if (!option_value_error(name, value).empty()) return false;
  if (name == "theme") {
    set_theme(*parse_theme(value));
    return true;
  }
  if (name == "hint_delay") {
    set_hint_delay_ms(*parse_milliseconds(value));
    return true;
  }
  if (is_count_option(name)) {
    (name == "print_depth" ? options.print_depth : options.print_elements) = *parse_count(value);
    return true;
  }
  if (name == "pager") {
    options.pager = value == "auto";
    return true;
  }
  if (name == "history_size") {
    options.history_size = *parse_history_size(std::string(value));
    return true;
  }
  return set_repl_option(options, name, value == "true");
}

std::vector<std::string> option_value_candidates(std::string_view name) {
  if (name == "theme") return {"dark", "light", "none"};
  if (name == "pager") return {"auto", "off"};
  if (name == "hint_delay" || name == "history_size" || is_count_option(name)) return {};
  return {"true", "false"};
}

}  // namespace example
