#pragma once

#include <string>

#include "replxx.hxx"

namespace example {

// replxx highlighter: '%' lines are colored by the command grammar (name,
// paths, ':' separators, class name, and the first grammar error in red);
// everything else
// is highlighted as C++.
void highlight_input(const std::string& input, replxx::Replxx::colors_t& colors);

// Marks the bracket pair that belongs to the cursor (`cursor` is a code point
// index, as replxx reports it). Works on C++ lines and on the C++ operands of
// %commands; shell text and command grammar have no brackets worth pairing.
void highlight_matching_brackets(const std::string& input, std::size_t cursor,
                                 replxx::Replxx::colors_t& colors);

}  // namespace example
