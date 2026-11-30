#include "isolated_run.hpp"

#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <exception>
#include <iostream>

#include "execution_guard.hpp"
#include "llvm/Support/raw_ostream.h"

namespace example {
namespace {

void flush_all() {
  std::cout.flush();
  std::cerr.flush();
  std::fflush(nullptr);
  llvm::outs().flush();
  llvm::errs().flush();
}

}  // namespace

IsolatedResult run_isolated(const std::function<bool()>& body, int timeout_seconds) {
  IsolatedResult result;
  flush_all();
  // Ctrl+C reaches the child through the terminal; the caller only waits. A
  // SIGINT left pending in the caller is discarded below, not delivered later.
  sigset_t interrupt, previous;
  sigemptyset(&interrupt);
  sigaddset(&interrupt, SIGINT);
  pthread_sigmask(SIG_BLOCK, &interrupt, &previous);
  const pid_t child = fork();
  if (child < 0) {
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    result.error = std::string("fork failed: ") + std::strerror(errno);
    return result;
  }
  if (child == 0) {
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    reset_guard_in_forked_child();
    const rlimit no_core{0, 0};
    setrlimit(RLIMIT_CORE, &no_core);
    int status = 1;
    try {
      status = body() ? 0 : 1;
    } catch (const std::exception& failure) {
      llvm::errs() << "error: uncaught exception: " << failure.what() << '\n';
    } catch (...) {
      llvm::errs() << "error: uncaught exception\n";
    }
    flush_all();
    _exit(status);
  }

  result.started = true;
  int wait_status = 0;
  int waited_ms = 0;
  for (;;) {
    const pid_t done = waitpid(child, &wait_status, WNOHANG);
    if (done == child) break;
    if (done < 0 && errno != EINTR) {
      result.error = std::string("waitpid failed: ") + std::strerror(errno);
      break;
    }
    if (timeout_seconds > 0 && waited_ms >= timeout_seconds * 1000) {
      kill(child, SIGKILL);
      waitpid(child, &wait_status, 0);
      result.timed_out = true;
      break;
    }
    const timespec pause{0, 5 * 1000 * 1000};
    nanosleep(&pause, nullptr);
    waited_ms += 5;
  }
  const timespec none{0, 0};
  while (sigtimedwait(&interrupt, nullptr, &none) == SIGINT) {
  }
  pthread_sigmask(SIG_SETMASK, &previous, nullptr);
  if (WIFEXITED(wait_status)) {
    result.exited = true;
    result.status = WEXITSTATUS(wait_status);
  } else if (WIFSIGNALED(wait_status)) {
    result.signal = WTERMSIG(wait_status);
  }
  return result;
}

std::string describe_isolated(const IsolatedResult& result) {
  if (!result.started || !result.error.empty()) return "could not run in a child: " + result.error;
  if (result.timed_out) return "the child did not finish in time and was killed";
  if (result.exited) return result.status == 0 ? "" : "the child exited with status " + std::to_string(result.status);
  if (result.signal == SIGINT) return "the child was interrupted by Ctrl+C";
  const char* name = strsignal(result.signal);
  return "the child was killed by signal " + std::to_string(result.signal) + " (" +
         (name != nullptr ? name : "unknown") + ")";
}

}  // namespace example
