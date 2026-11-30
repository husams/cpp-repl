#pragma once

#include <functional>

namespace example {

// Registers work to do exactly once before the process ends by any route in
// these functions (history saving). Runs before the output streams are flushed.
void set_exit_hook(std::function<void()> hook);

// Ends the process with `status`. Normally this is exit(): static
// destructors and the JIT's atexit handlers run, themselves guarded, and a
// fault there is reported and ends the process with `status` anyway. In a
// degraded session the output streams are flushed and teardown is skipped.
[[noreturn]] void exit_process(int status);

// Runs `teardown` (destroying the interpreter runs the destructors of the
// session's objects) under the guard, unless the session is degraded, then
// ends the process like exit_process().
[[noreturn]] void shutdown_process(const std::function<void()>& teardown, int status);

}  // namespace example
