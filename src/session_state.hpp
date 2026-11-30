#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>

namespace example {

// Where cpp-repl keeps per-user state. Nothing here creates a file.

// $XDG_STATE_HOME/cpp-repl, else ~/.local/state/cpp-repl; empty when neither
// a usable XDG_STATE_HOME (an absolute path, as the XDG specification requires)
// nor HOME is set.
std::filesystem::path state_root();

// The nearest .cpp-repl directory in `start` or its ancestors that is not the
// user's ~/.cpp-repl (the same rule the startup scripts use); empty when none.
std::filesystem::path find_project_directory(const std::filesystem::path& start);

struct HistoryConfig {
  std::filesystem::path file;    // empty: keep no history file
  std::filesystem::path legacy;  // ./.replxx_history, read once when `file` does not exist yet
  std::size_t limit = 1000;
};

// <project>/.cpp-repl/history when the working directory is inside a project
// with a .cpp-repl directory, else <state root>/history. The limit is
// `requested` when given, else $CPP_REPL_HISTORY_SIZE, else 1000.
HistoryConfig history_config(const std::filesystem::path& working_directory,
                             std::optional<std::size_t> requested);

// The directory holding the session journal of one working directory:
// <state root>/sessions/<name>-<hash of the absolute path>; empty without a
// state root.
std::filesystem::path journal_directory(const std::filesystem::path& working_directory);

// Creates `directory` (and parents) readable by the owner only. Returns false
// with `error` set on failure.
bool create_private_directory(const std::filesystem::path& directory, std::string& error);

// Parses a history size ("0" means no history); nullopt when not a number.
std::optional<std::size_t> parse_history_size(const std::string& text);

}  // namespace example
