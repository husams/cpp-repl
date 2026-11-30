#pragma once

#include <cstddef>
#include <optional>
#include <string>

namespace example {

enum class CommandKind;

struct TerminalSize {
  std::size_t rows;
  std::size_t columns;
};

// The size of the terminal now, when both stdin and stdout are terminals of
// known size and are not "dumb"; nullopt otherwise. Read at each call, so a
// resized window is honoured.
std::optional<TerminalSize> terminal_size();

// Screen rows `text` takes at `columns`: long lines wrap, escape sequences take
// no room and a UTF-8 character is one column.
std::size_t screen_rows(const std::string& text, std::size_t columns);

// Commands whose output is a listing or a report that can outgrow the screen.
// Actions, setters and anything that runs user code are not pageable: their
// output is progress or program output and must appear as it happens.
bool is_pageable(CommandKind kind);

// $PAGER, or "less -FRX" when it is unset; empty when PAGER is empty or names
// a program that is not on PATH, which means "do not page".
std::string pager_command();

// Shows `text` through the pager when it does not fit the terminal. Returns
// false, having printed nothing, when it fits, when there is no terminal or
// pager, or when the pager could not be started; the caller then prints it.
// Quitting the pager early, Ctrl+C inside it and a missing terminal state are
// handled here; the session is never ended by them.
bool page_if_long(const std::string& text);

}  // namespace example
