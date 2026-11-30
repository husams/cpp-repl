#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include "cpp_lexer.hpp"
#include "editor_theme.hpp"
#include "replxx.hxx"

namespace example {

// Color used for a token kind (`depth` selects the bracket color), taken from
// the active theme or from an explicit palette.
replxx::Replxx::Color token_color(TokenKind kind, int depth, const Palette& palette);
replxx::Replxx::Color token_color(TokenKind kind, int depth = 0);

// replxx highlighter callback: colors a whole (possibly multi-line) buffer.
// replxx indexes `colors` by code point, so UTF-8 input is handled. A
// preprocessor line is colored in parts: directive, include path or macro name,
// and the rest as code.
void highlight_cpp(const std::string& input, replxx::Replxx::colors_t& colors);

// Byte offsets of two brackets that match each other.
struct BracketPair {
  std::size_t first;
  std::size_t second;
};

// The matched bracket pair that belongs to the cursor: the bracket under the
// cursor, or failing that the one just before it. Brackets inside strings,
// characters and comments do not count; unmatched ones have no pair.
std::optional<BracketPair> bracket_partner(std::string_view src, std::size_t cursor_byte);

}  // namespace example
