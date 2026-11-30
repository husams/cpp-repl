#include "execution_guard.hpp"

#include <gtest/gtest.h>
#include <signal.h>

#include <cstdlib>
#include <stdexcept>
#include <string>

#include "llvm/Support/CrashRecoveryContext.h"
#include "llvm/Support/ErrorHandling.h"

namespace example {
namespace {

// Recursion the optimiser cannot turn into a loop; overflows the stack.
int overflow(int depth) {
  volatile char padding[512];
  padding[0] = static_cast<char>(depth);
  return overflow(depth + 1) + padding[0];
}

GuardOutcome run(llvm::function_ref<void()> body) { return run_guarded(GuardScope::Execute, body); }

TEST(ExecutionGuard, CompletedRegionReportsNoFault) {
  bool ran = false;
  const GuardOutcome outcome = run([&] { ran = true; });
  EXPECT_TRUE(ran);
  EXPECT_FALSE(outcome.faulted());
  EXPECT_EQ(outcome.message(), "");
}

TEST(ExecutionGuard, UncaughtExceptionBecomesAnError) {
  const GuardOutcome outcome = run([] { throw std::runtime_error("boom"); });
  EXPECT_EQ(outcome.kind, GuardOutcome::Kind::Exception);
  EXPECT_EQ(outcome.message(), "uncaught exception: boom");
}

TEST(ExecutionGuard, ForeignExceptionNamesItsType) {
  const GuardOutcome outcome = run([] { throw 42; });
  EXPECT_EQ(outcome.kind, GuardOutcome::Kind::ForeignException);
  EXPECT_EQ(outcome.message(), "uncaught exception of type 'int'");
}

TEST(ExecutionGuard, NullDereferenceIsRecoveredWithItsAddress) {
  const GuardOutcome outcome = run([] { *static_cast<volatile int*>(nullptr) = 1; });
  ASSERT_EQ(outcome.kind, GuardOutcome::Kind::Signal);
  EXPECT_EQ(outcome.signal, SIGSEGV);
  EXPECT_NE(outcome.message().find("signal 11 (Segmentation fault) at address 0x0"),
            std::string::npos)
      << outcome.message();
  EXPECT_NE(outcome.message().find("destructors were skipped"), std::string::npos);
}

TEST(ExecutionGuard, EveryFaultSignalIsRecovered) {
  for (const int sig : {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP, SIGABRT, SIGINT}) {
    const GuardOutcome outcome = run([sig] { raise(sig); });
    ASSERT_EQ(outcome.kind, GuardOutcome::Kind::Signal) << sig;
    EXPECT_EQ(outcome.signal, sig);
  }
}

TEST(ExecutionGuard, AbortAndIntegerDivisionAreRecovered) {
  EXPECT_EQ(run([] { std::abort(); }).signal, SIGABRT);
  volatile int zero = 0;
  EXPECT_EQ(run([&] { zero = 10 / zero; }).signal, SIGFPE);
}

TEST(ExecutionGuard, StackOverflowIsRecoverableRepeatedly) {
  for (int round = 0; round < 3; ++round) {
    const GuardOutcome outcome = run([] { overflow(0); });
    ASSERT_EQ(outcome.kind, GuardOutcome::Kind::Signal) << round;
    EXPECT_EQ(outcome.signal, SIGSEGV);
  }
  EXPECT_FALSE(run([] {}).faulted());
}

TEST(ExecutionGuard, SecondFaultInTheSameProcessIsRecovered) {
  EXPECT_TRUE(run([] { *static_cast<volatile int*>(nullptr) = 1; }).faulted());
  EXPECT_TRUE(run([] { throw std::runtime_error("again"); }).faulted());
  EXPECT_TRUE(run([] { *static_cast<volatile int*>(nullptr) = 1; }).faulted());
  EXPECT_FALSE(run([] {}).faulted());
}

TEST(ExecutionGuard, InnermostRegionReceivesTheFault) {
  bool outer_continued = false;
  GuardOutcome inner;
  const GuardOutcome outer = run([&] {
    inner = run([] { *static_cast<volatile int*>(nullptr) = 1; });
    outer_continued = true;
  });
  EXPECT_FALSE(outer.faulted());
  EXPECT_TRUE(outer_continued);
  EXPECT_EQ(inner.signal, SIGSEGV);
}

TEST(ExecutionGuard, FaultAfterAnInnerRegionEndsStillReachesTheOuterRegion) {
  const GuardOutcome outer = run([] {
    EXPECT_FALSE(run([] {}).faulted());
    raise(SIGABRT);
  });
  EXPECT_EQ(outer.signal, SIGABRT);
}

TEST(ExecutionGuard, CompileScopeDescribesACompilerCrash) {
  const GuardOutcome outcome =
      run_guarded(GuardScope::Compile, [] { *static_cast<volatile int*>(nullptr) = 1; });
  EXPECT_NE(outcome.message().find("the compiler crashed on this input"), std::string::npos)
      << outcome.message();
}

TEST(ExecutionGuard, HandlersAreRestoredAfterTheOutermostRegion) {
  struct sigaction before[3];
  const int sigs[] = {SIGSEGV, SIGABRT, SIGINT};
  for (int i = 0; i < 3; ++i) sigaction(sigs[i], nullptr, &before[i]);
  run([] { raise(SIGSEGV); });
  for (int i = 0; i < 3; ++i) {
    struct sigaction after {};
    sigaction(sigs[i], nullptr, &after);
    EXPECT_EQ(after.sa_sigaction, before[i].sa_sigaction) << sigs[i];
    // glibc adds SA_RESTORER to whatever it installs; compare the flags we set.
    const int ours = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    EXPECT_EQ(after.sa_flags & ours, before[i].sa_flags & ours) << sigs[i];
  }
}

TEST(ExecutionGuard, SignalMaskIsRestoredAfterAFault) {
  sigset_t before;
  sigprocmask(SIG_BLOCK, nullptr, &before);
  run([] { raise(SIGSEGV); });
  sigset_t after;
  sigprocmask(SIG_BLOCK, nullptr, &after);
  for (const int sig : {SIGSEGV, SIGABRT, SIGINT})
    EXPECT_EQ(sigismember(&before, sig), sigismember(&after, sig)) << sig;
}

TEST(ExecutionGuard, LlvmFatalErrorBecomesAnOutcome) {
  const GuardOutcome outcome = run([] { llvm::report_fatal_error("bad thing", false); });
  EXPECT_EQ(outcome.kind, GuardOutcome::Kind::Fatal);
  EXPECT_EQ(outcome.detail, "bad thing");
}

TEST(ExecutionGuard, GuardedCallTurnsAFaultIntoAnError) {
  llvm::Error error = guarded_call(GuardScope::Execute, []() -> llvm::Error {
    throw std::runtime_error("inside");
  });
  ASSERT_TRUE(static_cast<bool>(error));
  EXPECT_EQ(llvm::toString(std::move(error)), "uncaught exception: inside");
  EXPECT_FALSE(static_cast<bool>(guarded_call(GuardScope::Execute, [] { return llvm::Error::success(); })));
}

TEST(ExecutionGuard, CrashRecoveryContextInsideARegionHandlesItsOwnCrash) {
  bool recovered = false;
  const GuardOutcome outcome = run([&] {
    llvm::CrashRecoveryContext::Enable();
    llvm::CrashRecoveryContext context;
    recovered = !context.RunSafely([] { *static_cast<volatile int*>(nullptr) = 1; });
    llvm::CrashRecoveryContext::Disable();
  });
  EXPECT_FALSE(outcome.faulted());
  EXPECT_TRUE(recovered);
  EXPECT_EQ(run([] { raise(SIGSEGV); }).signal, SIGSEGV);
}

TEST(ExecutionGuard, RegionInsideACrashRecoveryContextReceivesItsOwnFault) {
  GuardOutcome outcome;
  llvm::CrashRecoveryContext::Enable();
  llvm::CrashRecoveryContext context;
  const bool completed = context.RunSafely(
      [&] { outcome = run([] { *static_cast<volatile int*>(nullptr) = 1; }); });
  EXPECT_TRUE(completed);
  EXPECT_EQ(outcome.signal, SIGSEGV);
  // The context's own handlers are back and still work.
  EXPECT_FALSE(context.RunSafely([] { *static_cast<volatile int*>(nullptr) = 1; }));
  llvm::CrashRecoveryContext::Disable();
}

TEST(ExecutionGuardDeathTest, FaultOutsideAnyRegionKeepsDefaultBehaviour) {
  EXPECT_EXIT(*static_cast<volatile int*>(nullptr) = 1, testing::KilledBySignal(SIGSEGV), "");
  // And after a recovered region the default is back, not the guard's handler.
  EXPECT_EXIT(
      {
        run([] { raise(SIGSEGV); });
        *static_cast<volatile int*>(nullptr) = 1;
      },
      testing::KilledBySignal(SIGSEGV), "");
}

}  // namespace
}  // namespace example
