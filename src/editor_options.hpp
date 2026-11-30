#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "repl_options.hpp"

namespace example {

// Uniform text access to every %set option. `print_values` and `keep_hints`
// are booleans stored in ReplOptions; `theme` and `hint_delay` configure the
// line editor and live in editor_theme.hpp, because the editor callbacks have
// no interpreter to ask. `pager` (auto or off) and `history_size` (as
// --history-size) are stored in ReplOptions; the session applies them.

// "true", "dark", "160"...; nullopt for an unknown name.
std::optional<std::string> get_option_text(const ReplOptions& options, std::string_view name);

// Empty when `value` is acceptable for `name`; otherwise what was expected.
std::string option_value_error(std::string_view name, std::string_view value);

// Assigns a value that option_value_error() accepted.
bool set_option_text(ReplOptions& options, std::string_view name, std::string_view value);

// Values worth offering for completion after `%set name =`.
std::vector<std::string> option_value_candidates(std::string_view name);

}  // namespace example
