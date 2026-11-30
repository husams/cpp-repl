#pragma once

#include <iosfwd>
#include <string>
#include <string_view>
#include <vector>

namespace example {

// Help text derived from command_table(): the table owns every name, synopsis
// and description. help.cpp adds only a topic group and an example per command,
// and any command it does not know lands in the "Other" group, so help cannot
// lose a command that the parser accepts.

// The overview (topic empty) or the page for one command, written within 80
// columns. A topic may be written with or without the leading '%'. Returns
// false after writing "error: ..." for an unknown topic.
bool write_help(std::ostream& out, std::string_view topic);

// "%name" of the command closest to `typed` (a typo such as %hlep, or a unique
// prefix), or "" when nothing is close.
std::string suggest_command(std::string_view typed);

// The candidate closest to `typed` by edit distance (adjacent transpositions
// count as one edit) or the only candidate it is a prefix of; "" when none is
// close. Candidates are compared case-sensitively.
std::string suggest_name(std::string_view typed, const std::vector<std::string>& candidates);

// "unknown command '%hlep' (did you mean '%help'?; try %help)": the suggestion
// is omitted when there is none.
std::string unknown_command_message(std::string_view name);

// "unknown option 'print_value' (did you mean 'print_values'?)".
std::string unknown_option_message(std::string_view name);

// Greedy word wrap of `text` to `width` columns; continuation lines start
// with `indent` blanks. Words longer than the width stay whole.
std::vector<std::string> wrap_text(std::string_view text, std::size_t width, std::size_t indent = 0);

}  // namespace example
