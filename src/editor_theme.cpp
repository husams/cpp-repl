#include "editor_theme.hpp"

#include <unistd.h>

#include <atomic>
#include <cstdlib>

namespace example {

namespace {

using replxx::Replxx;
using Color = Replxx::Color;

// A fixed entry of the xterm 256-colour cube (16..231) or gray ramp (232..255).
// Unlike the 16 named colours, these do not depend on the terminal's scheme, so
// their contrast against a white background can be computed (see the tests).
constexpr Color xterm(int index) { return static_cast<Color>(index); }

Palette make_dark() {
  Palette p{};
  p.keyword = Color::MAGENTA;
  p.type = Color::BRIGHTCYAN;
  p.string = Color::GREEN;
  p.escape = Color::YELLOW;
  p.number = Color::CYAN;
  p.comment = Color::GRAY;
  p.op = Color::LIGHTGRAY;
  p.attribute = Color::MAGENTA;
  p.preprocessor = Color::BROWN;
  p.preprocessor_path = Color::GREEN;
  p.preprocessor_name = Color::YELLOW;
  p.bracket[0] = Color::YELLOW;
  p.bracket[1] = Color::BRIGHTMAGENTA;
  p.bracket[2] = Color::BRIGHTBLUE;
  p.unmatched_bracket = Color::BRIGHTRED;
  p.matching_bracket = replxx::color::underline(replxx::color::bold(Color::BRIGHTRED));
  p.sem_type = Color::BRIGHTCYAN;
  p.sem_namespace = Color::BRIGHTBLUE;
  p.sem_function = Color::BRIGHTGREEN;
  p.sem_method = Color::GREEN;
  p.sem_field = Color::CYAN;
  p.sem_parameter = Color::YELLOW;
  p.sem_enum_constant = Color::BRIGHTMAGENTA;
  p.sem_macro = Color::BROWN;
  p.sem_keyword = Color::MAGENTA;
  p.sem_variable = Color::LIGHTGRAY;
  p.command = Color::BRIGHTGREEN;
  p.command_error = Color::BRIGHTRED;
  p.path = Color::BRIGHTBLUE;
  p.separator = Color::YELLOW;
  p.class_name = Color::BRIGHTCYAN;
  p.hint = Color::GRAY;
  p.ghost = Color::GRAY;
  p.menu = Color::GRAY;
  p.menu_selected = Color::BRIGHTGREEN;
  p.completion_prefix = Color::BRIGHTMAGENTA;
  p.prompt_begin = "\033[1;32m";
  p.prompt_end = "\033[0m";
  p.out_error = "\033[1;31m";
  p.out_name = "\033[36m";
  p.out_heading = "\033[1;36m";
  p.out_warn = "\033[33m";
  p.out_ok = "\033[32m";
  p.out_value = "\033[37m";
  p.out_reset = "\033[0m";
  return p;
}

// Every colour here is an xterm 256-colour entry with a contrast ratio of at
// least 4.5:1 against #ffffff (WCAG AA for normal text), or the terminal's own
// default foreground.
Palette make_light() {
  Palette p{};
  p.keyword = xterm(91);   // #8700af
  p.type = xterm(24);      // #005f87
  p.string = xterm(28);    // #008700
  p.escape = xterm(130);   // #af5f00
  p.number = xterm(29);    // #00875f
  p.comment = xterm(240);  // #585858
  p.op = xterm(238);       // #444444
  p.attribute = xterm(55); // #5f00af
  p.preprocessor = xterm(94);       // #875f00
  p.preprocessor_path = xterm(28);
  p.preprocessor_name = xterm(125); // #af005f
  p.bracket[0] = xterm(130);
  p.bracket[1] = xterm(90);  // #870087
  p.bracket[2] = xterm(25);  // #005faf
  p.unmatched_bracket = xterm(124);  // #af0000
  p.matching_bracket = replxx::color::underline(replxx::color::bold(xterm(124)));
  p.sem_type = xterm(24);
  p.sem_namespace = xterm(25);
  p.sem_function = xterm(22);  // #005f00
  p.sem_method = xterm(58);    // #5f5f00
  p.sem_field = xterm(23);     // #005f5f
  p.sem_parameter = xterm(130);
  p.sem_enum_constant = xterm(127);  // #af00af
  p.sem_macro = xterm(125);
  p.sem_keyword = xterm(91);
  p.sem_variable = Color::DEFAULT;
  p.command = xterm(22);
  p.command_error = xterm(124);
  p.path = xterm(25);
  p.separator = xterm(130);
  p.class_name = xterm(24);
  p.hint = xterm(240);
  p.ghost = xterm(240);
  p.menu = xterm(240);
  p.menu_selected = replxx::color::bold(xterm(22));
  p.completion_prefix = xterm(127);
  p.prompt_begin = "\033[1;38;5;22m";
  p.prompt_end = "\033[0m";
  p.out_error = "\033[1;38;5;124m";
  p.out_name = "\033[38;5;24m";
  p.out_heading = "\033[1;38;5;24m";
  p.out_warn = "\033[38;5;94m";
  p.out_ok = "\033[38;5;22m";
  p.out_value = "\033[39m";
  p.out_reset = "\033[0m";
  return p;
}

// No colour at all. Attributes (dim, bold, underline) are not colour, and keep
// the cues that would otherwise be lost: ghost text and hints stay recognisable
// as not-yet-typed, the selected menu row and the matching bracket stay visible.
Palette make_none() {
  Palette p{};
  const Color plain = Color::DEFAULT;
  p.keyword = p.type = p.string = p.escape = p.number = p.comment = p.op = p.attribute = plain;
  p.preprocessor = p.preprocessor_path = p.preprocessor_name = plain;
  p.bracket[0] = p.bracket[1] = p.bracket[2] = plain;
  p.unmatched_bracket = replxx::color::underline(plain);
  p.matching_bracket = replxx::color::underline(replxx::color::bold(plain));
  p.sem_type = p.sem_namespace = p.sem_function = p.sem_method = p.sem_field = plain;
  p.sem_parameter = p.sem_enum_constant = p.sem_macro = p.sem_keyword = p.sem_variable = plain;
  p.command = p.path = p.separator = p.class_name = plain;
  p.command_error = replxx::color::underline(plain);
  p.hint = p.ghost = p.menu = replxx::color::dim(plain);
  p.menu_selected = replxx::color::bold(plain);
  p.completion_prefix = plain;
  p.prompt_begin = p.prompt_end = "";
  p.out_error = p.out_name = p.out_heading = p.out_warn = p.out_ok = p.out_value = "";
  p.out_reset = "";
  return p;
}

std::atomic<Theme> g_theme{Theme::Dark};
std::atomic<unsigned> g_generation{0};
std::atomic<int> g_hint_delay_ms{kDefaultHintDelayMs};

}  // namespace

std::string_view theme_name(Theme theme) {
  switch (theme) {
    case Theme::Dark:
      return "dark";
    case Theme::Light:
      return "light";
    case Theme::None:
      return "none";
  }
  return "dark";
}

std::optional<Theme> parse_theme(std::string_view name) {
  if (name == "dark") return Theme::Dark;
  if (name == "light") return Theme::Light;
  if (name == "none") return Theme::None;
  return std::nullopt;
}

const Palette& palette_for(Theme theme) {
  static const Palette dark = make_dark();
  static const Palette light = make_light();
  static const Palette none = make_none();
  switch (theme) {
    case Theme::Dark:
      return dark;
    case Theme::Light:
      return light;
    case Theme::None:
      return none;
  }
  return dark;
}

const Palette& palette() { return palette_for(g_theme.load()); }

Theme current_theme() { return g_theme.load(); }

void set_theme(Theme theme) {
  g_theme.store(theme);
  g_generation.fetch_add(1);
}

unsigned theme_generation() { return g_generation.load(); }

bool no_color_requested() {
  const char* value = std::getenv("NO_COLOR");
  return value != nullptr && *value != '\0';
}

Theme detect_initial_theme() {
  const char* term = std::getenv("TERM");
  if (no_color_requested() || (term != nullptr && std::string_view(term) == "dumb") ||
      !isatty(STDOUT_FILENO)) {
    return Theme::None;
  }
  return Theme::Dark;
}

void apply_initial_theme() { set_theme(detect_initial_theme()); }

std::string prompt_text() {
  const Palette& p = palette();
  return std::string(p.prompt_begin) + "cpp-repl" + p.prompt_end + "> ";
}

Replxx::UiColors ui_colors(const Palette& p) {
  Replxx::UiColors colors;
  colors.ghost = p.ghost;
  colors.menu = p.menu;
  colors.menu_selected = p.menu_selected;
  colors.completion_prefix = p.completion_prefix;
  colors.matching_paren = false;  // highlight_cpp's own, string-aware version
  return colors;
}

int hint_delay_ms() { return g_hint_delay_ms.load(); }

void set_hint_delay_ms(int milliseconds) { g_hint_delay_ms.store(milliseconds); }

}  // namespace example
