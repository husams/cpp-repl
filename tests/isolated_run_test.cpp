#include "isolated_run.hpp"

#include <gtest/gtest.h>
#include <signal.h>
#include <unistd.h>

#include <cstdlib>

#include "commands.hpp"
#include "execution_guard.hpp"

namespace example {
namespace {

TEST(IsolatedRun, SuccessAndFailureAreExitStatuses) {
  const IsolatedResult ok = run_isolated([] { return true; }, 30);
  EXPECT_TRUE(ok.exited);
  EXPECT_EQ(ok.status, 0);
  EXPECT_EQ(describe_isolated(ok), "");
  const IsolatedResult failed = run_isolated([] { return false; }, 30);
  EXPECT_EQ(failed.status, 1);
  EXPECT_EQ(describe_isolated(failed), "the child exited with status 1");
}

TEST(IsolatedRun, ChildChangesNeverReachTheCaller) {
  static int value = 1;
  run_isolated([] { value = 2; return true; }, 30);
  EXPECT_EQ(value, 1);
}

TEST(IsolatedRun, ACrashInTheChildIsReported) {
  const IsolatedResult result = run_isolated(
      [] {
        *static_cast<volatile int*>(nullptr) = 1;
        return true;
      },
      30);
  EXPECT_FALSE(result.exited);
  EXPECT_EQ(result.signal, SIGSEGV);
  EXPECT_EQ(describe_isolated(result), "the child was killed by signal 11 (Segmentation fault)");
}

TEST(IsolatedRun, AnExceptionInTheChildIsAnErrorStatus) {
  const IsolatedResult result = run_isolated([]() -> bool { throw 5; }, 30);
  EXPECT_EQ(result.status, 1);
}

TEST(IsolatedRun, AFaultInTheChildDoesNotResumeTheCallersGuardedCode) {
  // The caller is inside a guarded region when it forks. A fault in the child
  // must end the child, not jump back into a copy of the caller's frames.
  int resumed_in_child = 0;
  const pid_t parent = getpid();
  IsolatedResult result;
  const GuardOutcome outcome = run_guarded(GuardScope::Execute, [&] {
    result = run_isolated(
        [&] {
          raise(SIGSEGV);
          resumed_in_child = 1;
          return true;
        },
        30);
  });
  EXPECT_FALSE(outcome.faulted());
  EXPECT_EQ(getpid(), parent);
  EXPECT_EQ(resumed_in_child, 0);
  EXPECT_EQ(result.signal, SIGSEGV);
}

TEST(IsolatedRun, ALoopThatNeverEndsIsKilledAfterTheTimeout) {
  const IsolatedResult result = run_isolated([] { for (;;) pause(); return true; }, 1);
  EXPECT_TRUE(result.timed_out);
  EXPECT_EQ(describe_isolated(result), "the child did not finish in time and was killed");
}

TEST(TryCommand, TakesTheRestOfTheLineAsCode) {
  const auto cmd = parse_command("%try int x = 1; x / 0");
  EXPECT_EQ(cmd.kind, CommandKind::Try);
  EXPECT_TRUE(cmd.error.empty());
  ASSERT_TRUE(cmd.code);
  EXPECT_EQ(cmd.code->value, "int x = 1; x / 0");
  EXPECT_FALSE(parse_command("%try").error.empty());
  EXPECT_TRUE(find_command("%try") != nullptr);
}

}  // namespace
}  // namespace example
