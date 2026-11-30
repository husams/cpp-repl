#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace example {

// One worker thread that runs editor analysis jobs, so a key press never waits
// for Clang. The jobs read the live interpreter session, which is not
// thread-safe, so the worker only runs while the input thread is idle in the
// line editor (between resume() and suspend()), and gives way at once whenever
// the input thread needs the session itself (Exclusive).
class EditorBackground {
public:
  // Runs on the worker with the session to itself. `cancel` turns true when the
  // result is no longer wanted; the job should then return quickly. Returns
  // whether it left a result worth repainting for.
  using Job = std::function<bool(const std::atomic<bool>& cancel)>;
  // Called on the worker after the queue drained with new results. It must not
  // touch the session.
  using Notify = std::function<void()>;

  EditorBackground();
  ~EditorBackground();
  EditorBackground(const EditorBackground&) = delete;
  EditorBackground& operator=(const EditorBackground&) = delete;

  void set_notify(Notify notify);

  // Input thread: jobs may run from now on.
  void resume();
  // Input thread: cancels the running job, drops queued ones, waits until the
  // worker is idle, ends the worker thread (a later request starts a new one),
  // and refuses jobs until the next resume().
  void suspend();
  // Queues `job`, replacing a queued job with the same key. Ignored while
  // suspended. Never blocks.
  void submit(const std::string& key, Job job);
  // Drops queued jobs and cancels the running one without waiting (a key arrived).
  void cancel();

  // Exclusive use of the session for the input thread: cancels the running job,
  // waits for it, and keeps the worker from starting another until destroyed.
  class Exclusive {
  public:
    explicit Exclusive(EditorBackground* owner);
    Exclusive(Exclusive&& other) noexcept;
    Exclusive(const Exclusive&) = delete;
    Exclusive& operator=(const Exclusive&) = delete;
    Exclusive& operator=(Exclusive&&) = delete;
    ~Exclusive();

  private:
    EditorBackground* owner_;
  };
  Exclusive exclusive() { return Exclusive(this); }

  bool running() const;
  // Between resume() and suspend().
  bool active() const;

private:
  struct Entry {
    std::string key;
    Job job;
  };
  struct Thread;

  void work();
  void start_thread_locked();
  void cancel_running_locked();

  mutable std::mutex mutex_;
  std::condition_variable wake_;
  std::deque<Entry> queue_;
  std::shared_ptr<std::atomic<bool>> running_cancel_;
  Notify notify_;
  std::unique_ptr<Thread> thread_;
  unsigned exclusive_ = 0;
  bool suspended_ = true;
  bool running_ = false;
  bool stop_ = false;
  bool produced_ = false;
};

} // namespace example
