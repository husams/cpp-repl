#pragma once

#include <iosfwd>
#include <string>
#include <vector>

namespace example {

class CppInterpreter;
class LibraryManager;

// `cpp-repl --json`: runs inputs and writes one JSON object per input, one per
// line, to `result_fd`:
//   {"index":1,"input":"int x = 6;","ok":true,"stdout":"","stderr":"","ms":4.2}
// stdout and stderr hold what the input printed (the REPL's own value print,
// the program's output, compiler diagnostics). A failed input does not stop
// the run; the exit status is 1 when any input failed.
struct JsonBatchInput {
  std::string text;
};

// Splits `text` (a script or piped stdin) into inputs the way %source does: a
// line continues while the C++ or command block is open.
std::vector<std::string> split_inputs(std::istream& stream, bool& incomplete_tail);

// Runs the inputs, including the startup scripts when `startup` is set, and
// returns the process exit status.
int run_json_batch(LibraryManager& libs, CppInterpreter& cpp, const std::vector<std::string>& inputs,
                   bool incomplete_tail, bool startup, int result_fd);

// JSON string escaping: quotes, backslashes and control characters, and bytes
// that are not valid UTF-8 become U+FFFD.
std::string json_escape(const std::string& text);

}  // namespace example
