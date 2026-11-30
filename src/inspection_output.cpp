#include "inspection_output.hpp"

#include <cstdlib>
#include <sstream>

#include <unistd.h>

#include "editor_theme.hpp"

namespace example {

bool inspection_colors_enabled() {
  const auto* term = std::getenv("TERM");
  // NO_COLOR and TERM=dumb are folded into the initial theme; an explicit
  // `%set theme = dark` overrides them, a non-terminal stdout never colors.
  return isatty(STDOUT_FILENO) && current_theme() != Theme::None &&
         (!term || std::string_view(term) != "dumb");
}

std::string color_inspection(std::string_view text, bool enabled, bool names_only) {
  if (!enabled) {
    return std::string(text);
  }
  const Palette& colors = palette();
  const std::string reset = colors.out_reset;
  std::istringstream input{std::string(text)};
  std::string result, line;
  while (std::getline(input, line)) {
    if (line.empty()) {
      result += '\n';
      continue;
    }
    if (line.rfind("error:", 0) == 0) {
      result += colors.out_error + line + reset + '\n';
    } else if (names_only) {
      result += colors.out_name + line + reset + '\n';
    } else if (const auto split = line.find(" : "); split != std::string::npos) {
      result += colors.out_name + line.substr(0, split) + reset + " : ";
      const auto value = line.substr(split + 3);
      const char* color = value.rfind("0x", 0) == 0 ? colors.out_warn
                          : value.rfind("no ", 0) == 0 || value.rfind("undefined", 0) == 0
                              ? colors.out_warn
                          : value.rfind("yes", 0) == 0 || value == "defined" ? colors.out_ok
                                                                             : colors.out_value;
      result += std::string(color) + value + reset + '\n';
    } else {
      result += colors.out_heading + line + reset + '\n';
    }
  }
  return result;
}

} // namespace example
