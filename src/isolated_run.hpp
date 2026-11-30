#pragma once

#include <functional>
#include <string>

namespace example {

// How a run in a forked child ended.
struct IsolatedResult {
  bool started = false;    // fork() succeeded
  bool exited = false;     // normal exit; `status` holds the exit status
  int status = 0;
  int signal = 0;          // terminating signal, when it did not exit
  bool timed_out = false;  // killed after `timeout_seconds`
  std::string error;       // why it could not start
};

// Runs `body` in a forked copy of the process, so that nothing it does to
// memory, and no crash, reaches the caller. The body's return value becomes
// exit status 0 (true) or 1 (false). The child shares the terminal: its output
// appears as usual and Ctrl+C stops it while the caller keeps waiting. Output
// buffers are flushed before the fork. The child inherits every thread-owned
// lock state of the caller's thread only, so code that depends on other threads
// of the parent can hang; the timeout ends that.
IsolatedResult run_isolated(const std::function<bool()>& body, int timeout_seconds);

// One line describing a result that was not a clean success, or "" for exit 0.
std::string describe_isolated(const IsolatedResult& result);

}  // namespace example
