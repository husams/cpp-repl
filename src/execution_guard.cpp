#include "execution_guard.hpp"

#include <cxxabi.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <exception>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "open_block_guard.hpp"
#include "clang/Interpreter/Interpreter.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/IR/DiagnosticHandler.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/DiagnosticInfo.h"
#include "llvm/IR/DiagnosticPrinter.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"

namespace example {
namespace {

constexpr int kSignals[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP, SIGABRT, SIGINT};
constexpr std::size_t kSignalCount = sizeof(kSignals) / sizeof(kSignals[0]);
constexpr std::size_t kAlternateStackSize = 256 * 1024;

// One active guarded region. Lives on the stack of run_guarded().
struct Frame {
  sigjmp_buf jump;
  Frame* previous = nullptr;
  GuardScope scope = GuardScope::Execute;
  int signal = 0;
  bool has_address = false;
  const void* address = nullptr;
  bool fatal = false;
  std::string fatal_reason;
};

// The innermost region of this thread. Plain pointer, trivially constructed:
// safe to read from a signal handler.
thread_local Frame* t_top = nullptr;
thread_local bool t_alternate_stack_ready = false;

std::atomic<int> g_depth{0};
std::mutex g_install_mutex;
struct sigaction g_saved[kSignalCount];
// The thread that runs the outermost region, to forward SIGINT to.
std::atomic<bool> g_owner_set{false};
std::atomic<pthread_t> g_owner{};
std::atomic<bool> g_degraded{false};
std::atomic<bool> g_degraded_announced{false};

// Messages the LLVM diagnostic handler captured during code generation.
std::mutex g_compile_error_mutex;
std::string g_compile_error;

int saved_index(int sig) {
  for (std::size_t i = 0; i < kSignalCount; ++i)
    if (kSignals[i] == sig) return static_cast<int>(i);
  return -1;
}

bool is_fault_signal(int sig) { return sig != SIGINT && sig != SIGABRT; }

// A signal the CPU raised (rather than kill(), raise() or the terminal).
bool raised_by_hardware(const siginfo_t* info) {
  if (info == nullptr || info->si_code <= 0) return false;
#ifdef SI_KERNEL
  return info->si_code != SI_KERNEL;
#else
  return true;
#endif
}

// A fault outside any region, or on another thread, keeps its old behaviour:
// hand it to whatever handler was installed before, or let it kill us.
void chain_to_previous(int sig, siginfo_t* info, void* context) {
  const int index = saved_index(sig);
  if (index >= 0) {
    const struct sigaction& previous = g_saved[index];
    if (previous.sa_flags & SA_SIGINFO) {
      if (previous.sa_sigaction != nullptr) {
        previous.sa_sigaction(sig, info, context);
        return;
      }
    } else if (previous.sa_handler == SIG_IGN) {
      return;
    } else if (previous.sa_handler != SIG_DFL && previous.sa_handler != nullptr) {
      previous.sa_handler(sig);
      return;
    }
  }
  struct sigaction restore {};
  restore.sa_handler = SIG_DFL;
  sigemptyset(&restore.sa_mask);
  sigaction(sig, &restore, nullptr);
  // A fault the CPU raised re-executes the instruction and dies with the real
  // fault address; anything sent by a process (kill, raise, abort) is re-sent.
  if (!(is_fault_signal(sig) && raised_by_hardware(info))) raise(sig);
}

void fault_handler(int sig, siginfo_t* info, void* context) {
  if (Frame* frame = t_top) {
    frame->signal = sig;
    frame->has_address = is_fault_signal(sig) && raised_by_hardware(info);
    frame->address = frame->has_address ? info->si_addr : nullptr;
    siglongjmp(frame->jump, 1);
  }
  if (sig == SIGINT && g_owner_set.load()) {
    const pthread_t owner = g_owner.load();
    if (!pthread_equal(owner, pthread_self())) {
      pthread_kill(owner, SIGINT);
      return;
    }
  }
  chain_to_previous(sig, info, context);
}

void fatal_error_handler(void*, const char* reason, bool generate_crash_diagnostics) {
  if (Frame* frame = t_top) {
    frame->fatal = true;
    frame->fatal_reason = reason != nullptr ? reason : "";
    siglongjmp(frame->jump, 1);
  }
  // Not inside a region (or on another thread): behave like LLVM's default.
  llvm::errs() << "LLVM ERROR: " << (reason != nullptr ? reason : "") << '\n';
  if (generate_crash_diagnostics)
    std::abort();
  std::exit(1);
}

// Handlers must run on their own stack to survive stack overflow. Another
// component's alternate stack is kept when it is big enough.
void ensure_alternate_stack() {
  if (t_alternate_stack_ready) return;
  stack_t current{};
  if (sigaltstack(nullptr, &current) == 0 && !(current.ss_flags & SS_DISABLE) &&
      current.ss_size >= 64 * 1024) {
    t_alternate_stack_ready = true;
    return;
  }
  void* memory = mmap(nullptr, kAlternateStackSize, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (memory == MAP_FAILED) return;
  stack_t stack{};
  stack.ss_sp = memory;
  stack.ss_size = kAlternateStackSize;
  if (sigaltstack(&stack, nullptr) == 0) t_alternate_stack_ready = true;
  // The stack is intentionally never freed: the thread may fault at any time.
}

void install_handlers() {
  struct sigaction action {};
  action.sa_sigaction = fault_handler;
  sigemptyset(&action.sa_mask);
  action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
  for (std::size_t i = 0; i < kSignalCount; ++i) sigaction(kSignals[i], &action, &g_saved[i]);
  llvm::install_fatal_error_handler(fatal_error_handler, nullptr);
}

void restore_handlers() {
  llvm::remove_fatal_error_handler();
  for (std::size_t i = 0; i < kSignalCount; ++i) sigaction(kSignals[i], &g_saved[i], nullptr);
}

// Installs the process-wide handlers while at least one region is active.
class HandlerScope {
 public:
  HandlerScope() {
    ensure_alternate_stack();
    std::lock_guard<std::mutex> lock(g_install_mutex);
    if (g_depth.fetch_add(1) == 0) {
      g_owner.store(pthread_self());
      g_owner_set.store(true);
      install_handlers();
    }
  }
  ~HandlerScope() {
    std::lock_guard<std::mutex> lock(g_install_mutex);
    if (g_depth.fetch_sub(1) == 1) {
      restore_handlers();
      g_owner_set.store(false);
    }
  }
  HandlerScope(const HandlerScope&) = delete;
  HandlerScope& operator=(const HandlerScope&) = delete;
};

std::string current_exception_type() {
  const std::type_info* type = abi::__cxa_current_exception_type();
  if (type == nullptr) return "unknown type";
  int status = 0;
  char* demangled = abi::__cxa_demangle(type->name(), nullptr, nullptr, &status);
  std::string name = (status == 0 && demangled != nullptr) ? demangled : type->name();
  std::free(demangled);
  return name;
}

std::string address_text(const void* address) {
  char text[32];
  std::snprintf(text, sizeof text, "0x%llx",
                static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(address)));
  return text;
}

// Reports invalid inline assembly (and other errors LLVM raises through the
// context) instead of letting LLVMContext::diagnose() call exit(1).
class CapturingDiagnosticHandler : public llvm::DiagnosticHandler {
 public:
  bool handleDiagnostics(const llvm::DiagnosticInfo& info) override {
    if (info.getSeverity() != llvm::DS_Error) return false;
    std::string text;
    llvm::raw_string_ostream stream(text);
    llvm::DiagnosticPrinterRawOStream printer(stream);
    info.print(printer);
    stream.flush();
    std::lock_guard<std::mutex> lock(g_compile_error_mutex);
    if (!g_compile_error.empty()) g_compile_error += '\n';
    g_compile_error += text;
    return true;
  }
};

// The name of a symbol that the module defines, when it contains inline
// assembly (empty otherwise): code generation of such a module can fail.
std::string inline_asm_probe(const llvm::Module& module) {
  bool has_asm = !module.getModuleInlineAsm().empty();
  for (const llvm::Function& function : module) {
    for (const llvm::BasicBlock& block : function) {
      for (const llvm::Instruction& instruction : block) {
        const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (call != nullptr && call->isInlineAsm()) has_asm = true;
      }
    }
  }
  if (!has_asm) return "";
  for (const llvm::GlobalValue& global : module.global_values()) {
    if (!global.isDeclaration() && !global.hasLocalLinkage() && global.hasName())
      return global.getName().str();
  }
  return "";
}

std::string take_compile_error() {
  std::lock_guard<std::mutex> lock(g_compile_error_mutex);
  std::string text;
  text.swap(g_compile_error);
  return text;
}

// The first compiler-layer fault tells the user about the degraded session;
// later ones do not repeat it.
std::string note_degraded() {
  g_degraded.store(true);
  if (g_degraded_announced.exchange(true)) return "";
  return "; the session is degraded: Clang's state may be damaged, so it will not be torn down at exit";
}

llvm::Error fault_error(const GuardOutcome& outcome) {
  std::string message = outcome.message();
  if (outcome.scope == GuardScope::Compile || outcome.kind == GuardOutcome::Kind::Fatal)
    message += note_degraded();
  return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s", message.c_str());
}

}  // namespace

std::string GuardOutcome::message() const {
  const bool compile = scope == GuardScope::Compile;
  switch (kind) {
    case Kind::Completed:
      return "";
    case Kind::Exception:
      return compile ? "the compiler raised an uncaught exception: " + detail +
                           "; the input was dropped"
                     : "uncaught exception: " + detail;
    case Kind::ForeignException:
      return compile ? "the compiler raised an uncaught exception of type '" + detail +
                           "'; the input was dropped"
                     : "uncaught exception of type '" + detail + "'";
    case Kind::Fatal:
      return (compile ? "the compiler reported a fatal error: " : "fatal error while running the input: ") +
             detail + (compile ? "; the input was dropped" : "");
    case Kind::Signal:
      break;
  }
  const char* name = strsignal(signal);
  std::string described = name != nullptr ? name : "unknown signal";
  if (compile && signal == SIGINT) return "compilation interrupted by Ctrl+C; the input was dropped";
  if (compile) {
    return "the compiler crashed on this input (signal " + std::to_string(signal) + ", " +
           described + "); the input was dropped";
  }
  const std::string consequence =
      "; destructors were skipped, so session state may be inconsistent";
  if (signal == SIGINT) return "execution interrupted by Ctrl+C" + consequence;
  std::string text = "execution stopped by signal " + std::to_string(signal) + " (" + described + ")";
  if (has_address)
    text += (signal == SIGSEGV || signal == SIGBUS ? " at address " : " at instruction ") +
            address_text(address);
  return text + consequence;
}

GuardOutcome run_guarded(GuardScope scope, llvm::function_ref<void()> body) {
  HandlerScope handlers;
  Frame frame;
  frame.previous = t_top;
  frame.scope = scope;
  GuardOutcome outcome;
  outcome.scope = scope;
  // Returns here after a fault. The mask is restored by the jump (savemask).
  if (sigsetjmp(frame.jump, 1) != 0) {
    t_top = frame.previous;
    GuardOutcome faulted;
    faulted.scope = scope;
    if (frame.fatal) {
      faulted.kind = GuardOutcome::Kind::Fatal;
      faulted.detail = frame.fatal_reason;
    } else {
      faulted.kind = GuardOutcome::Kind::Signal;
      faulted.signal = frame.signal;
      faulted.has_address = frame.has_address;
      faulted.address = frame.address;
    }
    return faulted;
  }
  t_top = &frame;
  try {
    body();
  } catch (const std::exception& failure) {
    outcome.kind = GuardOutcome::Kind::Exception;
    outcome.detail = failure.what();
  } catch (...) {
    outcome.kind = GuardOutcome::Kind::ForeignException;
    outcome.detail = current_exception_type();
  }
  t_top = frame.previous;
  return outcome;
}

llvm::Error guarded_call(GuardScope scope, llvm::function_ref<llvm::Error()> body,
                         GuardOutcome* observed) {
  llvm::Error result = llvm::Error::success();
  const GuardOutcome outcome = run_guarded(scope, [&] { result = body(); });
  if (observed != nullptr) *observed = outcome;
  if (!outcome.faulted()) return result;
  llvm::consumeError(std::move(result));
  return fault_error(outcome);
}

llvm::Error guarded_execute(clang::Interpreter& interpreter, clang::PartialTranslationUnit& unit,
                            GuardOutcome* outcome) {
  std::string probe;
  if (unit.TheModule) {
    unit.TheModule->getContext().setDiagnosticHandler(
        std::make_unique<CapturingDiagnosticHandler>(), false);
    probe = inline_asm_probe(*unit.TheModule);
  }
  // Code generation is lazy: an error captured now belongs to an earlier
  // input and cannot be attributed to this one.
  if (const std::string stale = take_compile_error(); !stale.empty())
    llvm::errs() << "warning: code generation reported an error for earlier input: " << stale
                 << '\n';
  llvm::Error result =
      guarded_call(GuardScope::Execute, [&] { return interpreter.Execute(unit); }, outcome);
  if (!result && !probe.empty()) {
    // Looking up a symbol of the module compiles all of it now, so an error
    // in its inline assembly is reported for this input instead of surfacing
    // at the first call.
    result = guarded_call(GuardScope::Compile, [&]() -> llvm::Error {
      auto address = interpreter.getSymbolAddress(probe);
      return address ? llvm::Error::success() : address.takeError();
    });
  }
  const std::string compile_error = take_compile_error();
  if (compile_error.empty()) return result;
  // The code may have been generated without the offending construct: never
  // report success for it.
  llvm::consumeError(std::move(result));
  std::string text = compile_error;
  while (!text.empty() && text.back() == '\n') text.pop_back();
  return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s", text.c_str());
}

llvm::Expected<clang::PartialTranslationUnit&> guarded_parse(clang::Interpreter& interpreter,
                                                             llvm::StringRef code) {
  std::optional<llvm::Expected<clang::PartialTranslationUnit&>> result;
  // Outside run_guarded: a fault abandons the frames below it without running
  // their destructors, and the watcher must still be removed.
  OpenBlockGuard open_blocks(interpreter);
  const GuardOutcome outcome =
      run_guarded(GuardScope::Compile, [&] { result.emplace(interpreter.Parse(code)); });
  if (outcome.faulted()) {
    open_blocks.repair_after_fault();
    return fault_error(outcome);
  }
  open_blocks.finish();
  return std::move(*result);
}

bool session_degraded() { return g_degraded.load(); }

void reset_guard_in_forked_child() {
  t_top = nullptr;
  std::lock_guard<std::mutex> lock(g_install_mutex);
  if (g_depth.exchange(0) > 0) restore_handlers();
  g_owner_set.store(false);
}

namespace {

std::function<void()>& exit_hook() {
  static std::function<void()> hook;
  return hook;
}

void run_exit_hook() {
  static std::atomic<bool> done{false};
  if (done.exchange(true) || !exit_hook()) return;
  const GuardOutcome outcome = run_guarded(GuardScope::Execute, [] { exit_hook()(); });
  if (outcome.faulted()) llvm::errs() << "error: " << outcome.message() << " (while saving history)\n";
}

void flush_streams() {
  std::cout.flush();
  std::cerr.flush();
  std::fflush(nullptr);
  llvm::outs().flush();
  llvm::errs().flush();
}

// What JIT-compiled calls to exit() reach.
extern "C" [[noreturn]] void cpp_repl_exit(int status) { exit_process(status); }

// thread_local objects with destructors, created by user code on the thread
// that runs the session. glibc would run their destructors during exit(), when
// the JIT's memory is already gone, so they are collected here and run while
// the session is still alive.
struct ThreadExit {
  void (*function)(void*);
  void* object;
};
std::mutex g_thread_exit_mutex;
std::vector<ThreadExit> g_thread_exits;
pthread_t g_session_thread;
bool g_session_thread_known = false;
using ThreadAtExit = int (*)(void (*)(void*), void*, void*);
ThreadAtExit g_native_thread_atexit = nullptr;

extern "C" int cpp_repl_thread_atexit(void (*function)(void*), void* object, void* dso_handle) {
  if (g_session_thread_known && pthread_equal(pthread_self(), g_session_thread)) {
    std::lock_guard<std::mutex> lock(g_thread_exit_mutex);
    g_thread_exits.push_back({function, object});
    return 0;
  }
  return g_native_thread_atexit != nullptr ? g_native_thread_atexit(function, object, dso_handle) : -1;
}

void run_thread_exits() {
  std::vector<ThreadExit> pending;
  {
    std::lock_guard<std::mutex> lock(g_thread_exit_mutex);
    pending.swap(g_thread_exits);
  }
  for (auto entry = pending.rbegin(); entry != pending.rend(); ++entry) {
    const GuardOutcome outcome = run_guarded(GuardScope::Execute, [&] { entry->function(entry->object); });
    if (outcome.faulted())
      llvm::errs() << "error: " << outcome.message() << " (in a thread_local destructor)\n";
  }
}

extern "C" [[noreturn]] void cpp_repl_fast_exit(int status) {
  run_exit_hook();
  flush_streams();
  _exit(status);
}

}  // namespace

void set_exit_hook(std::function<void()> hook) { exit_hook() = std::move(hook); }

void exit_process(int status) {
  static std::atomic<bool> entered{false};
  // Re-entered from an exit handler: nothing sane is left to run.
  if (entered.exchange(true)) _exit(status);
  run_exit_hook();
  flush_streams();
  // Clang's state is damaged: skip every destructor.
  if (g_degraded.load()) _exit(status);
  run_thread_exits();
  const GuardOutcome outcome = run_guarded(GuardScope::Execute, [&] { std::exit(status); });
  llvm::errs() << "error: " << outcome.message() << " (while running exit handlers)\n";
  flush_streams();
  _exit(status);
}

void shutdown_process(const std::function<void()>& teardown, int status) {
  run_exit_hook();
  flush_streams();
  if (!g_degraded.load()) {
    run_thread_exits();
    const GuardOutcome outcome = run_guarded(GuardScope::Execute, teardown);
    if (outcome.faulted()) {
      llvm::errs() << "error: " << outcome.message() << " (while destroying the session)\n";
      flush_streams();
      _exit(status);
    }
  }
  exit_process(status);
}

void intercept_process_exit(llvm::orc::LLJIT& jit) {
  llvm::orc::SymbolMap symbols;
  const auto flags = llvm::JITSymbolFlags::Exported | llvm::JITSymbolFlags::Callable;
  const auto add = [&](const char* name, void (*function)(int)) {
    symbols[jit.mangleAndIntern(name)] =
        llvm::orc::ExecutorSymbolDef(llvm::orc::ExecutorAddr::fromPtr(function), flags);
  };
  g_session_thread = pthread_self();
  g_session_thread_known = true;
  g_native_thread_atexit = reinterpret_cast<ThreadAtExit>(dlsym(RTLD_DEFAULT, "__cxa_thread_atexit"));
  if (g_native_thread_atexit != nullptr) {
    symbols[jit.mangleAndIntern("__cxa_thread_atexit")] = llvm::orc::ExecutorSymbolDef(
        llvm::orc::ExecutorAddr::fromPtr(&cpp_repl_thread_atexit), flags);
  }
  add("exit", &cpp_repl_exit);
  add("_exit", &cpp_repl_fast_exit);
  add("_Exit", &cpp_repl_fast_exit);
  if (auto error = jit.getMainJITDylib().define(llvm::orc::absoluteSymbols(std::move(symbols))))
    llvm::consumeError(std::move(error));
}

}  // namespace example
