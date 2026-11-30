#pragma once

#include <string>

#include "llvm/ADT/STLFunctionalExtras.h"
#include "process_shutdown.hpp"
#include "llvm/Support/Error.h"

namespace clang {
class Interpreter;
struct PartialTranslationUnit;
}  // namespace clang
namespace llvm::orc {
class LLJIT;
}  // namespace llvm::orc

namespace example {

// Which part of cpp-repl a guarded region belongs to. A fault while running
// the user's code leaves the compiler intact; a fault in the compiler layer
// (parsing, code generation) can leave Clang's own state damaged.
enum class GuardScope { Execute, Compile };

// What happened inside a guarded region.
struct GuardOutcome {
  enum class Kind {
    Completed,
    Signal,     // SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP, SIGABRT or SIGINT
    Exception,         // an uncaught std::exception
    ForeignException,  // an uncaught exception of another type; `detail` names it
    Fatal,      // llvm::report_fatal_error
  };
  Kind kind = Kind::Completed;
  GuardScope scope = GuardScope::Execute;
  int signal = 0;
  bool has_address = false;
  const void* address = nullptr;  // SIGSEGV/SIGBUS: data address; SIGFPE/SIGILL: instruction
  std::string detail;             // exception text or fatal error reason

  bool faulted() const { return kind != Kind::Completed; }
  // User-facing text without an "error: " prefix; empty when completed.
  std::string message() const;
};

// Runs `body`. Uncaught C++ exceptions, the fault signals above and LLVM
// fatal errors raised on the calling thread are turned into the returned
// outcome instead of ending the process. A fault abandons the frames below
// `body` without running their destructors, so locks they held stay held and
// objects they owned are leaked: callers must treat the session as possibly
// inconsistent. Faults raised while no guarded region is active, or on
// another thread, keep their default behaviour. Regions may nest; the
// innermost one receives the fault. Signal handlers are installed for the
// duration of the outermost region and the previous ones are restored when it
// ends, so they coexist with llvm::CrashRecoveryContext (which saves and
// restores whatever it finds) and with handlers installed by LLVM or replxx.
//
// SIGINT (Ctrl+C) is delivered to any thread by the kernel; one that arrives
// on another thread is forwarded to the thread running the region.
GuardOutcome run_guarded(GuardScope scope, llvm::function_ref<void()> body);

// Runs `body` as above and converts a fault into an llvm::Error carrying
// GuardOutcome::message(). A Compile-scope fault also marks the session
// degraded.
llvm::Error guarded_call(GuardScope scope, llvm::function_ref<llvm::Error()> body,
                         GuardOutcome* outcome = nullptr);

// Call in the child after fork() from inside a guarded region: forgets the
// regions of the parent (jumping to them would resume the parent's code in the
// child) and restores the signal dispositions that were active outside them.
void reset_guard_in_forked_child();

// clang::Interpreter::Execute with the guard. Also turns an error that LLVM
// reports through the context's diagnostic handler during code generation
// (invalid inline assembly) into an error instead of exit(1). `outcome`, when
// given, receives what the guard saw.
llvm::Error guarded_execute(clang::Interpreter& interpreter, clang::PartialTranslationUnit& unit,
                            GuardOutcome* outcome = nullptr);

// clang::Interpreter::Parse with the guard (Compile scope).
llvm::Expected<clang::PartialTranslationUnit&> guarded_parse(clang::Interpreter& interpreter,
                                                             llvm::StringRef code);

// True after a crash inside the compiler layer was recovered. Clang's state
// may be damaged from then on, so teardown is skipped at exit.
bool session_degraded();

// Makes `exit`, `_exit` and `_Exit` called by JIT-compiled code go through
// exit_process() so the exit hook runs and nothing is lost silently.
void intercept_process_exit(llvm::orc::LLJIT& jit);

}  // namespace example
