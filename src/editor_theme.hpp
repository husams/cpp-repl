#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "replxx.hxx"

namespace example {

// The colour scheme of everything cpp-repl itself draws. `dark` is the
// historical 16-colour palette; `light` uses fixed 256-colour entries chosen for
// contrast on a white background; `none` produces no colour escapes at all.
enum class Theme { Dark, Light, None };

std::string_view theme_name(Theme theme);
std::optional<Theme> parse_theme(std::string_view name);

// One entry per thing that is coloured. Every colour cpp-repl produces comes
// from here, so a theme switch is complete by construction.
struct Palette {
  using Color = replxx::Replxx::Color;

  // Lexical C++ colours.
  Color keyword, type, string, escape, number, comment, op, attribute;
  Color preprocessor;      // the directive: "#include", "#define"
  Color preprocessor_path; // "<vector>" or "\"a.h\"" after #include
  Color preprocessor_name; // the macro being defined or tested
  Color bracket[3];        // by nesting depth
  Color unmatched_bracket;
  Color matching_bracket;  // partner of the bracket at the cursor

  // Semantic (Clang-resolved) identifier colours.
  Color sem_type, sem_namespace, sem_function, sem_method, sem_field, sem_parameter,
      sem_enum_constant, sem_macro, sem_keyword, sem_variable;

  // %command grammar.
  Color command, command_error, path, separator, class_name;

  // Editor chrome.
  Color hint;               // hint text and signature rows
  Color ghost;              // inline annotations after the cursor
  Color menu, menu_selected;
  Color completion_prefix;

  // Raw SGR sequences for text printed outside replxx (prompt, %info output).
  const char* prompt_begin;
  const char* prompt_end;
  const char* out_error;
  const char* out_name;
  const char* out_heading;
  const char* out_warn;
  const char* out_ok;
  const char* out_value;
  const char* out_reset;
};

const Palette& palette_for(Theme theme);
const Palette& palette();  // the active theme

// The active theme is process-wide. It starts as `dark` so library users and
// tests get the historical colours; the program calls apply_initial_theme().
Theme current_theme();
void set_theme(Theme theme);
unsigned theme_generation();  // bumped by every set_theme()

// NO_COLOR (any non-empty value), TERM=dumb or a stdout that is not a terminal
// select `none`; otherwise `dark`.
Theme detect_initial_theme();
void apply_initial_theme();
bool no_color_requested();

// "cpp-repl> " in the active theme.
std::string prompt_text();

// Colours handed to replxx for the parts it draws itself (patch: set_ui_colors).
replxx::Replxx::UiColors ui_colors(const Palette& palette);

// Idle time before hints and semantic colours appear, in milliseconds.
inline constexpr int kDefaultHintDelayMs = 160;
inline constexpr int kMaxHintDelayMs = 5000;
int hint_delay_ms();
void set_hint_delay_ms(int milliseconds);

}  // namespace example
