#include "editor_background.hpp"

#include <pthread.h>
#include <signal.h>

#include <utility>

namespace example {

// Importing a declaration recurses through everything it refers to. Secondary
// threads get a much smaller default stack than the main thread on some
// systems, so the worker asks for a generous one (reserved, not committed).
constexpr std::size_t kWorkerStackBytes = std::size_t(128) << 20;

struct EditorBackground::Thread {
  pthread_t handle;
};

EditorBackground::EditorBackground() = default;

EditorBackground::~EditorBackground() {
  std::unique_lock<std::mutex> lock(mutex_);
  stop_ = true;
  queue_.clear();
  cancel_running_locked();
  wake_.notify_all();
  lock.unlock();
  if (thread_) {
    pthread_join(thread_->handle, nullptr);
  }
}

void EditorBackground::set_notify(Notify notify) {
  std::lock_guard<std::mutex> lock(mutex_);
  notify_ = std::move(notify);
}

void EditorBackground::cancel_running_locked() {
  if (running_cancel_) {
    running_cancel_->store(true);
  }
}

void EditorBackground::resume() {
  std::lock_guard<std::mutex> lock(mutex_);
  suspended_ = false;
  produced_ = false;
  wake_.notify_all();
}

void EditorBackground::suspend() {
  std::unique_lock<std::mutex> lock(mutex_);
  suspended_ = true;
  produced_ = false;
  queue_.clear();
  cancel_running_locked();
  wake_.wait(lock, [&] { return !running_; });
  // Ending the thread as well means that while the session executes input, forks,
  // restarts itself or is torn down, no second thread exists that could hold a
  // lock or run in the middle of any of that. The next request starts a new one.
  if (thread_) {
    stop_ = true;
    wake_.notify_all();
    lock.unlock();
    pthread_join(thread_->handle, nullptr);
    lock.lock();
    thread_.reset();
    stop_ = false;
  }
}

void EditorBackground::cancel() {
  std::lock_guard<std::mutex> lock(mutex_);
  queue_.clear();
  cancel_running_locked();
}

bool EditorBackground::running() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return running_;
}

bool EditorBackground::active() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return !suspended_;
}

void EditorBackground::submit(const std::string& key, Job job) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (suspended_ || stop_) {
    return;
  }
  for (auto& entry : queue_) {
    if (entry.key == key) {
      entry.job = std::move(job);
      return;
    }
  }
  queue_.push_back({key, std::move(job)});
  start_thread_locked();
  wake_.notify_all();
}

void EditorBackground::start_thread_locked() {
  if (thread_) {
    return;
  }
  auto thread = std::make_unique<Thread>();
  pthread_attr_t attributes;
  pthread_attr_init(&attributes);
  pthread_attr_setstacksize(&attributes, kWorkerStackBytes);
  const int status = pthread_create(
      &thread->handle, &attributes,
      [](void* self) -> void* {
        static_cast<EditorBackground*>(self)->work();
        return nullptr;
      },
      this);
  pthread_attr_destroy(&attributes);
  if (status == 0) {
    thread_ = std::move(thread);
  } else {
    // No thread: the editor keeps working, without background results.
    queue_.clear();
  }
}

void EditorBackground::work() {
  // Interrupts, hang-ups and the like are for the thread that runs the REPL;
  // synchronous faults (SIGSEGV...) stay deliverable here so a crash inside an
  // analysis can still be recovered.
  sigset_t asynchronous;
  sigemptyset(&asynchronous);
  for (const int signal_number : {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGUSR1, SIGUSR2, SIGALRM,
                                  SIGCHLD, SIGWINCH, SIGTSTP, SIGCONT}) {
    sigaddset(&asynchronous, signal_number);
  }
  pthread_sigmask(SIG_BLOCK, &asynchronous, nullptr);
  std::unique_lock<std::mutex> lock(mutex_);
  for (;;) {
    wake_.wait(lock, [&] {
      return stop_ || (!suspended_ && exclusive_ == 0 && !queue_.empty());
    });
    if (stop_) {
      return;
    }
    Entry entry = std::move(queue_.front());
    queue_.pop_front();
    running_ = true;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    running_cancel_ = cancel;
    lock.unlock();
    bool produced = false;
    try {
      produced = entry.job(*cancel);
    } catch (...) {
      // An analysis must never take the editor down.
    }
    lock.lock();
    produced_ = produced_ || (produced && !cancel->load());
    if (queue_.empty() && produced_ && notify_ && !suspended_ && exclusive_ == 0) {
      produced_ = false;
      const auto notify = notify_;
      lock.unlock();
      notify();
      lock.lock();
    }
    running_cancel_.reset();
    running_ = false;
    wake_.notify_all();
  }
}

EditorBackground::Exclusive::Exclusive(EditorBackground* owner)
    : owner_(owner) {
  std::unique_lock<std::mutex> lock(owner_->mutex_);
  ++owner_->exclusive_;
  owner_->queue_.clear();
  owner_->cancel_running_locked();
  owner_->wake_.wait(lock, [&] { return !owner_->running_; });
}

EditorBackground::Exclusive::Exclusive(Exclusive&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)) {}

EditorBackground::Exclusive::~Exclusive() {
  if (!owner_) {
    return;
  }
  std::lock_guard<std::mutex> lock(owner_->mutex_);
  --owner_->exclusive_;
  owner_->wake_.notify_all();
}

} // namespace example
