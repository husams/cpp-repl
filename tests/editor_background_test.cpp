#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "editor_background.hpp"
#include "execution_guard.hpp"
#include "llvm/Support/CrashRecoveryContext.h"

namespace example {
namespace {

using namespace std::chrono_literals;

// Waits for `condition`, polling, without ever sleeping the test forever.
template <typename Condition>
bool eventually(Condition condition, std::chrono::milliseconds limit = 5000ms) {
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < deadline) {
    if (condition()) {
      return true;
    }
    std::this_thread::sleep_for(2ms);
  }
  return condition();
}

// A job that holds the worker until it is cancelled or released.
struct Blocker {
  std::atomic<bool> started{false};
  std::atomic<bool> release{false};
  std::atomic<bool> saw_cancel{false};

  EditorBackground::Job job() {
    return [this](const std::atomic<bool>& cancel) {
      started = true;
      while (!release && !cancel) {
        std::this_thread::sleep_for(1ms);
      }
      saw_cancel = cancel.load();
      return !cancel;
    };
  }
};

TEST(EditorBackgroundTest, RunsJobsAndNotifiesOnceWhenTheQueueDrains) {
  EditorBackground background;
  std::atomic<int> notified{0};
  std::atomic<int> ran{0};
  background.set_notify([&] { ++notified; });
  background.resume();
  for (int i = 0; i < 3; ++i) {
    background.submit("job" + std::to_string(i), [&](const std::atomic<bool>&) {
      ++ran;
      return true;
    });
  }
  ASSERT_TRUE(eventually([&] { return ran == 3 && notified >= 1; }));
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(notified, 1) << "one repaint per batch, not one per job";
}

TEST(EditorBackgroundTest, ResultsThatWereCancelledDoNotNotify) {
  EditorBackground background;
  std::atomic<int> notified{0};
  Blocker blocker;
  background.set_notify([&] { ++notified; });
  background.resume();
  background.submit("slow", blocker.job());
  ASSERT_TRUE(eventually([&] { return blocker.started.load(); }));
  background.cancel();
  ASSERT_TRUE(eventually([&] { return !background.running(); }));
  EXPECT_TRUE(blocker.saw_cancel);
  EXPECT_EQ(notified, 0);
}

TEST(EditorBackgroundTest, SubmitWithTheSameKeyReplacesTheQueuedJob) {
  EditorBackground background;
  Blocker blocker;
  std::atomic<int> ran_old{0};
  std::atomic<int> ran_new{0};
  background.resume();
  background.submit("first", blocker.job());
  ASSERT_TRUE(eventually([&] { return blocker.started.load(); }));
  background.submit("same", [&](const std::atomic<bool>&) { ++ran_old; return true; });
  background.submit("same", [&](const std::atomic<bool>&) { ++ran_new; return true; });
  blocker.release = true;
  ASSERT_TRUE(eventually([&] { return ran_new == 1; }));
  EXPECT_EQ(ran_old, 0);
}

TEST(EditorBackgroundTest, NothingRunsBeforeResumeOrAfterSuspend) {
  EditorBackground background;
  std::atomic<int> ran{0};
  const auto count = [&](const std::atomic<bool>&) { ++ran; return true; };
  background.submit("early", count);
  std::this_thread::sleep_for(30ms);
  EXPECT_EQ(ran, 0);
  background.resume();
  background.submit("running", count);
  ASSERT_TRUE(eventually([&] { return ran == 1; }));
  background.suspend();
  background.submit("late", count);
  std::this_thread::sleep_for(30ms);
  EXPECT_EQ(ran, 1);
  background.resume();
  background.submit("again", count);
  EXPECT_TRUE(eventually([&] { return ran == 2; }));
}

TEST(EditorBackgroundTest, SuspendCancelsTheRunningJobAndWaitsForIt) {
  EditorBackground background;
  Blocker blocker;
  std::atomic<int> ran_after{0};
  background.resume();
  background.submit("slow", blocker.job());
  background.submit("queued", [&](const std::atomic<bool>&) { ++ran_after; return true; });
  ASSERT_TRUE(eventually([&] { return blocker.started.load(); }));
  background.suspend();
  // suspend() returns only once the worker has left the job.
  EXPECT_FALSE(background.running());
  EXPECT_TRUE(blocker.saw_cancel);
  std::this_thread::sleep_for(30ms);
  EXPECT_EQ(ran_after, 0);
}

TEST(EditorBackgroundTest, ExclusiveStopsTheWorkerUntilItIsReleased) {
  EditorBackground background;
  Blocker blocker;
  std::atomic<int> ran{0};
  background.resume();
  background.submit("slow", blocker.job());
  ASSERT_TRUE(eventually([&] { return blocker.started.load(); }));
  {
    const auto exclusive = background.exclusive();
    EXPECT_FALSE(background.running()) << "the session is the caller's from here";
    EXPECT_TRUE(blocker.saw_cancel);
    background.submit("during", [&](const std::atomic<bool>&) { ++ran; return true; });
    std::this_thread::sleep_for(30ms);
    EXPECT_EQ(ran, 0);
  }
  // The job that waited runs once the caller let go of the session.
  EXPECT_TRUE(eventually([&] { return ran == 1; }));
}

TEST(EditorBackgroundTest, NestedExclusiveHandlesAreCounted) {
  EditorBackground background;
  std::atomic<int> ran{0};
  background.resume();
  {
    auto outer = background.exclusive();
    {
      auto inner = background.exclusive();
    }
    background.submit("blocked", [&](const std::atomic<bool>&) { ++ran; return true; });
    std::this_thread::sleep_for(30ms);
    EXPECT_EQ(ran, 0) << "the inner handle must not release the outer one";
  }
  EXPECT_TRUE(eventually([&] { return ran == 1; }));
}

TEST(EditorBackgroundTest, ThrowingJobDoesNotStopTheWorker) {
  EditorBackground background;
  std::atomic<int> ran{0};
  background.resume();
  background.submit("throws", [](const std::atomic<bool>&) -> bool {
    throw std::runtime_error("analysis failed");
  });
  background.submit("next", [&](const std::atomic<bool>&) { ++ran; return true; });
  EXPECT_TRUE(eventually([&] { return ran == 1; }));
}

TEST(EditorBackgroundTest, DestroyingTheWorkerCancelsAndJoinsTheRunningJob) {
  Blocker blocker;
  {
    EditorBackground background;
    background.resume();
    background.submit("slow", blocker.job());
    ASSERT_TRUE(eventually([&] { return blocker.started.load(); }));
  }
  EXPECT_TRUE(blocker.saw_cancel);
}

// A fault inside an analysis is recovered by the CrashRecoveryContext around it,
// on the worker, whether or not the session thread is inside a guarded region.
bool fault_in_job(EditorBackground& background, std::atomic<bool>& recovered,
                  std::atomic<bool>& finished) {
  background.submit("fault", [&](const std::atomic<bool>&) {
    llvm::CrashRecoveryContext::Enable();
    llvm::CrashRecoveryContext recovery;
    recovered = !recovery.RunSafely([] {
      volatile int* nowhere = nullptr;
      *nowhere = 1;
    });
    llvm::CrashRecoveryContext::Disable();
    finished = true;
    return false;
  });
  return true;
}

TEST(EditorBackgroundTest, FaultOnTheWorkerIsRecoveredThere) {
  EditorBackground background;
  std::atomic<bool> recovered{false};
  std::atomic<bool> finished{false};
  background.resume();
  fault_in_job(background, recovered, finished);
  ASSERT_TRUE(eventually([&] { return finished.load(); }));
  EXPECT_TRUE(recovered);
  std::atomic<int> ran{0};
  background.submit("after", [&](const std::atomic<bool>&) { ++ran; return true; });
  EXPECT_TRUE(eventually([&] { return ran == 1; })) << "the worker survived";
}

TEST(EditorBackgroundTest, FaultOnTheWorkerDoesNotReachAGuardedSessionThread) {
  EditorBackground background;
  std::atomic<bool> recovered{false};
  std::atomic<bool> finished{false};
  background.resume();
  const auto outcome = run_guarded(GuardScope::Execute, [&] {
    fault_in_job(background, recovered, finished);
    ASSERT_TRUE(eventually([&] { return finished.load(); }));
  });
  EXPECT_FALSE(outcome.faulted()) << outcome.message();
  EXPECT_TRUE(recovered);
}

TEST(EditorBackgroundTest, SuspendEndsTheWorkerThreadAndANewRequestStartsAnother) {
  EditorBackground background;
  std::atomic<std::thread::id> first;
  std::atomic<std::thread::id> second;
  std::atomic<int> ran{0};
  background.resume();
  background.submit("one", [&](const std::atomic<bool>&) {
    first = std::this_thread::get_id();
    ++ran;
    return true;
  });
  ASSERT_TRUE(eventually([&] { return ran == 1; }));
  background.suspend();
  background.resume();
  background.submit("two", [&](const std::atomic<bool>&) {
    second = std::this_thread::get_id();
    ++ran;
    return true;
  });
  ASSERT_TRUE(eventually([&] { return ran == 2; }));
  EXPECT_NE(first.load(), std::this_thread::get_id());
  EXPECT_NE(second.load(), std::this_thread::get_id());
}

TEST(EditorBackgroundTest, WorkerThreadHasRoomForDeepRecursion) {
  // Importing declarations recurses deeply; the worker needs a big stack.
  EditorBackground background;
  std::atomic<bool> done{false};
  background.resume();
  background.submit("deep", [&](const std::atomic<bool>&) {
    struct Recurse {
      static std::size_t down(std::size_t depth, volatile char* sink) {
        volatile char frame[1024];
        frame[0] = static_cast<char>(depth);
        *sink = frame[0];
        return depth == 0 ? 0 : 1 + down(depth - 1, sink);
      }
    };
    volatile char sink = 0;
    // 16 MiB of stack: more than a default secondary thread has on macOS.
    done = Recurse::down(16 * 1024, &sink) == 16 * 1024;
    return true;
  });
  EXPECT_TRUE(eventually([&] { return done.load(); }));
}

} // namespace
} // namespace example
