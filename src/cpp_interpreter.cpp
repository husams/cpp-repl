#include "cpp_interpreter.hpp"
#include "assembly.hpp"

#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <tuple>
#include <utility>

#ifdef __linux__
#include <sys/uio.h>
#endif

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclBase.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/TargetOptions.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Interpreter/Interpreter.h"
#include "clang/Interpreter/PartialTranslationUnit.h"
#include "clang/Interpreter/Value.h"
#include "clang/Lex/PreprocessorOptions.h"
#include "cpp_inspect.hpp"
#include "cpp_lexer.hpp"
#include "cpp_symbols.hpp"
#include "definition_generation.hpp"
#include "definition_shadowing.hpp"
#include "diagnostic_scope.hpp"
#include "editor_background.hpp"
#include "editor_pch.hpp"
#include "editor_theme.hpp"
#include "execution_guard.hpp"
#include "input_preparation.hpp"
#include "interpreter_symbols.hpp"
#include "interpreter_undo.hpp"
#include "library_manager.hpp"
#include "llvm/Config/llvm-config.h"
#if LLVM_VERSION_MAJOR >= 22
#include "clang/Interpreter/IncrementalExecutor.h"
#endif
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Demangle/Demangle.h"
#include "llvm/ExecutionEngine/Orc/Debugging/DebuggerSupport.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Module.h"
#include "llvm/Linker/Linker.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/SaveAndRestore.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "loaded_symbols.hpp"
#include "native_symbol_exports.hpp"
#include "project_compilation_database.hpp"
#include "runtime_inspection.hpp"
#include "source_compile_options.hpp"
#include "source_reload.hpp"
#include "toolchain_defaults.hpp"
#include "value_format.hpp"

namespace example {

namespace {

class SourceSetupDiagnostics : public clang::ForwardingDiagnosticConsumer {
  const std::string& source_;  // follows the file a block add is parsing
  std::size_t prefix_size_;
 public:
  bool failed = false;
  SourceSetupDiagnostics(clang::DiagnosticConsumer& client, const std::string& source,
                         std::size_t prefix_size)
      : clang::ForwardingDiagnosticConsumer(client), source_(source),
        prefix_size_(prefix_size) {}
  void HandleDiagnostic(clang::DiagnosticsEngine::Level level,
                        const clang::Diagnostic& diagnostic) override {
    clang::ForwardingDiagnosticConsumer::HandleDiagnostic(level, diagnostic);
    if (level < clang::DiagnosticsEngine::Error || source_.empty() ||
        !prefix_size_ || diagnostic.getLocation().isInvalid())
      return;
    auto& manager = diagnostic.getSourceManager();
    auto location = manager.getExpansionLoc(diagnostic.getLocation());
    if (manager.getBufferName(location).starts_with("input_line_") &&
        manager.getFileOffset(location) < prefix_size_) {
      failed = true;
      return;
    }
    bool header = false;
    for (; location.isValid(); location = manager.getIncludeLoc(manager.getFileID(location))) {
      const auto file = manager.getFilename(location);
      if (file == source_)
        return; // An error in the source or a header it includes.
      header |= !file.empty() && !file.starts_with("input_line_") && !file.starts_with("<");
    }
    failed |= header;
  }
};

void print_value(const clang::Value& value, llvm::raw_ostream& out, ValueRuntime& values) {
  // Objects are read by their AST type: records, and the types the capture
  // rewrite does not leave to Clang.
  if (value.hasValue() && value.getKind() == clang::Value::K_PtrOrObj &&
      ValueRuntime::formats(value.getType())) {
    out << values.format(value.getType(), value.getPtr());
    return;
  }
#if LLVM_VERSION_MAJOR >= 22
  // Clang 22 reads a character pointer's text without checking the address.
  if (value.hasValue() && value.getKind() == clang::Value::K_PtrOrObj) {
    const auto type = value.getType().getNonReferenceType().getCanonicalType();
    if (type->isPointerType() && type->getPointeeType()->isAnyCharacterType()) {
      const void* pointer = value.getPtr();
      out << values.format(value.getType(), &pointer);
      return;
    }
  }
  std::string printed;
  llvm::raw_string_ostream stream(printed);
  value.print(stream);
  out << unversioned_name(std::move(printed));
#else
  // Clang 21 captures values but its Value::print() is still a placeholder.
  if (!value.hasValue()) return;
  const auto type = value.getType().getCanonicalType();
  out << "(" << unversioned_name(type.getAsString(value.getASTContext().getPrintingPolicy())) << ") ";
  auto floating = [&](auto number) {
    std::ostringstream text;
    text.precision(std::numeric_limits<decltype(number)>::max_digits10);
    text << number;
    std::string data = text.str();
    if (data.find_first_of(".eEinfNaINF") == std::string::npos) data += ".0";
    out << data;
  };
  switch (value.getKind()) {
    case clang::Value::K_Bool: out << (value.getBool() ? "true" : "false"); break;
#define REPL_INTEGER(Name) case clang::Value::K_##Name: out << +value.get##Name(); break
    REPL_INTEGER(Char_S); REPL_INTEGER(Char_U); REPL_INTEGER(SChar); REPL_INTEGER(UChar);
    REPL_INTEGER(Short); REPL_INTEGER(UShort); REPL_INTEGER(Int); REPL_INTEGER(UInt);
    REPL_INTEGER(Long); REPL_INTEGER(ULong); REPL_INTEGER(LongLong); REPL_INTEGER(ULongLong);
#undef REPL_INTEGER
    case clang::Value::K_Float: floating(value.getFloat()); break;
    case clang::Value::K_Double: floating(value.getDouble()); break;
    case clang::Value::K_LongDouble: floating(value.getLongDouble()); break;
    case clang::Value::K_PtrOrObj: {
      const auto* pointer = value.getPtr();
      if (!pointer) { out << "nullptr"; break; }
#ifdef __linux__
      if (type->isPointerType() && type->getPointeeType()->isCharType()) {
        char buffer[4096];
        const iovec local{buffer, sizeof(buffer)};
        const iovec remote{const_cast<void*>(pointer), sizeof(buffer)};
        const auto count = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
        if (count > 0) {
          const auto* end = static_cast<const char*>(std::memchr(buffer, 0, count));
          if (end) {
            out << '"'; out.write_escaped(llvm::StringRef(buffer, end - buffer)); out << '"';
            break;
          }
        }
      }
#endif
      out << pointer;
      break;
    }
    default: out << "<unavailable>"; break;
  }
  out << '\n';
#endif
}

bool report(llvm::Error error) {
  llvm::logAllUnhandledErrors(std::move(error), llvm::errs(), "error: ");
  return false;
}

#ifdef __APPLE__
std::string sdk_path() {
  // xcrun's default SDK is stable for a process under the same toolchain
  // environment. Key by every environment variable that can change its
  // result; successful entries live for this process, while failures are
  // retried on the next compiler construction.
  using EnvironmentValue = std::optional<std::string>;
  using SdkEnvironment = std::tuple<EnvironmentValue, EnvironmentValue,
                                    EnvironmentValue, EnvironmentValue,
                                    std::string>;
  const auto environment_value = [](const char* name) {
    const char* value = std::getenv(name);
    return value ? EnvironmentValue(std::string(value)) : std::nullopt;
  };
  std::error_code cwd_error;
  const std::string working_directory =
      std::filesystem::current_path(cwd_error).string();
  const SdkEnvironment key{environment_value("DEVELOPER_DIR"),
                           environment_value("SDKROOT"),
                           environment_value("TOOLCHAINS"),
                           environment_value("PATH"),
                           cwd_error ? std::string() : working_directory};
  static std::mutex cache_mutex;
  static std::map<SdkEnvironment, std::string> cache;
  const std::lock_guard<std::mutex> lock(cache_mutex);
  const auto found = cache.find(key);
  if (found != cache.end()) return found->second;

  std::string out;
  if (FILE* p = popen("xcrun --show-sdk-path 2>/dev/null", "r")) {
    char buf[1024];
    while (fgets(buf, sizeof buf, p) != nullptr) out += buf;
    const int status = pclose(p);
    if (status != 0) out.clear();
  }
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
  if (!out.empty()) return cache.emplace(key, std::move(out)).first->second;
  return out;
}
#endif

// clang-repl derives these from its own location in the LLVM install; an
// embedding executable has to name them: Clang's builtin headers, and on macOS
// LLVM's libc++ headers plus the SDK for the C library headers.
std::vector<std::string> platform_args(
    const std::vector<std::string>& user_args) {
  std::vector<std::string> args = {"-resource-dir", CPP_REPL_RESOURCE_DIR};
  const auto has_config = [](const std::vector<std::string>& options) {
    return std::any_of(options.begin(), options.end(), [](const std::string& arg) {
        return arg == "--config" || arg.rfind("--config=", 0) == 0;
      });
  };
  const bool user_config = has_config(user_args) || has_config(default_compile_options);
  const bool skip_default_config = user_config ||
      std::find(user_args.begin(), user_args.end(), "--no-default-config") != user_args.end() ||
      std::find(default_compile_options.begin(), default_compile_options.end(), "--no-default-config") != default_compile_options.end();
  if (!skip_default_config && *default_clang_config)
    args.emplace_back(std::string("--config=") + default_clang_config);
  args.insert(args.end(), default_compile_options.begin(), default_compile_options.end());
#ifdef __APPLE__
  const bool toolchain_config = user_config || (!skip_default_config && *default_clang_config);
  const auto custom_headers = [](const std::vector<std::string>& options) {
    return std::any_of(options.begin(), options.end(), [](const std::string& arg) {
      return arg == "-stdlib=libstdc++" || arg == "-nostdinc++" ||
             arg == "-nostdinc" || arg.rfind("--config", 0) == 0;
    });
  };
  if (!toolchain_config && !custom_headers(user_args) && !custom_headers(default_compile_options))
    args.insert(args.end(), {"-nostdinc++", "-isystem", CPP_REPL_LLVM_PREFIX "/include/c++/v1"});
  const bool user_set_sysroot = std::any_of(
      args.begin(), args.end(), [](const std::string& arg) {
        return arg == "-isysroot" || arg == "--sysroot" ||
               arg.rfind("-isysroot", 0) == 0 || arg.rfind("--sysroot=", 0) == 0;
      });
  const bool session_sysroot = std::any_of(user_args.begin(), user_args.end(),
      [](const std::string& arg) {
        return arg.rfind("-isysroot", 0) == 0 || arg == "--sysroot" ||
               arg.rfind("--sysroot=", 0) == 0;
      });
  if (!user_set_sysroot && !session_sysroot && !toolchain_config) {
    const std::string sdk = sdk_path();
    if (!sdk.empty()) args.insert(args.end(), {"-isysroot", sdk});
  }
#endif
  if (isatty(STDERR_FILENO) && detect_initial_theme() != Theme::None) {
    args.emplace_back("-fcolor-diagnostics");
  }
  return args;
}

std::vector<std::string> compiler_arguments(
    const std::vector<std::string>& args) {
  auto all = platform_args(args);
  all.insert(all.end(), args.begin(), args.end());
  // Preserve call boundaries for hooks, including optimized sessions.
  all.insert(all.end(), {"-fno-inline", "-fno-inline-functions"});
#ifdef __linux__
  // JIT data can be more than 2 GiB away on x86_64; use GOT references.
  all.emplace_back("-fPIC");
#endif
#if defined(__linux__) && defined(__x86_64__) && \
    defined(CPP_REPL_NATIVE_CALL_PATCHES)
  all.emplace_back("-fcf-protection=branch");
#endif
  return all;
}

// A compiler for the interpreter: platform_args() plus the user's flags.
llvm::Expected<std::unique_ptr<clang::CompilerInstance>>
make_compiler(const std::vector<std::string>& args, bool shadow_definitions = true) {
  // Clang's real VFS applies -working-directory to the process as well. It
  // describes the build command, not where the REPL should continue running.
  struct DirectoryScope {
    std::filesystem::path original;
    DirectoryScope() {
      std::error_code error;
      original = std::filesystem::current_path(error);
    }
    ~DirectoryScope() {
      if (original.empty()) return;
      std::error_code error;
      std::filesystem::current_path(original, error);
      if (error)
        llvm::errs() << "error: cannot restore REPL directory: "
                     << error.message() << '\n';
    }
  } directory_scope;
  // The builder keeps the `const char*` pointers, so `all` must outlive
  // CreateCpp().
  const auto all = compiler_arguments(args);
  std::vector<const char*> argv;
  for (const std::string& a : all) argv.push_back(a.c_str());

  clang::IncrementalCompilerBuilder builder;
  builder.SetCompilerArgs(argv);
  auto compiler = builder.CreateCpp();
  if (compiler && shadow_definitions) {
    enable_definition_shadowing(**compiler);
  }
  return compiler;
}

std::string compile_file_path(const std::string& path, std::string& error) {
  std::error_code ec;
  const auto absolute = std::filesystem::absolute(expand_home(path), ec);
  const auto file = ec ? std::filesystem::path()
                       : std::filesystem::weakly_canonical(absolute, ec);
  if (ec) {
    error = "cannot resolve filename: " + path + ": " + ec.message();
    return "";
  }
  if (std::filesystem::is_directory(file, ec)) {
    error = "not a source file: " + path;
    return "";
  }
  if (file.string().find_first_of("\"\n\r") != std::string::npos) {
    error = "unsupported quote or newline in filename: " + path;
    return "";
  }
  return file.string();
}

std::string format_compile_flags(const std::vector<std::string>& flags) {
  if (flags.empty()) return "(none)";
  std::ostringstream result;
  for (std::size_t i = 0; i < flags.size(); ++i) {
    if (i) result << ' ';
    if (flags[i].empty() ||
        flags[i].find_first_of(" \t\n\r\"'\\") != std::string::npos)
      result << std::quoted(flags[i]);
    else
      result << flags[i];
  }
  return result.str();
}

// True if the input ends in an expression without ';', whose value the
// interpreter keeps for printing.
bool value_pending(const clang::PartialTranslationUnit& ptu) {
  for (const clang::Decl* d : ptu.TUPart->decls()) {
    const auto* stmt = llvm::dyn_cast<clang::TopLevelStmtDecl>(d);
    if (stmt != nullptr && stmt->isSemiMissing()) return true;
  }
  return false;
}

}  // namespace

void reuse_native_rtti(llvm::orc::LLJIT& jit, llvm::Module& module) {
  for (auto& global : module.globals()) {
    const auto name = global.getName();
    if ((!name.starts_with("_ZTI") && !name.starts_with("_ZTS")) ||
        !global.hasInitializer() || !global.hasDefaultVisibility() ||
        (!global.hasLinkOnceODRLinkage() && !global.hasWeakODRLinkage())) {
      continue;
    }
    auto* native = dlsym(RTLD_DEFAULT, name.str().c_str());
    if (!native) continue;
    auto existing = lookup_symbol(jit, name);
    if (!existing) {
      llvm::consumeError(existing.takeError());
      continue;
    }
    if (existing->getValue() != reinterpret_cast<std::uintptr_t>(native)) continue;

    // Let the JIT bind references to the same type info as native consumers.
    global.setInitializer(nullptr);
    global.setComdat(nullptr);
    global.setLinkage(llvm::GlobalValue::ExternalLinkage);
    global.setDSOLocal(false);
  }
}

// The external symbols `module` refers to that the JIT cannot resolve (from
// earlier inputs, loaded libraries or the process), demangled. A symbol whose
// definition exists but failed to materialize (an unsupported thread_local, a
// global too big to allocate) is not undefined: with `failures` its name and
// the JIT's reason go there instead, otherwise it is listed with the rest.
std::vector<std::string> missing_symbols(llvm::orc::LLJIT& jit,
                                         const llvm::Module& module,
                                         const llvm::StringSet<>* staged = nullptr,
                                         std::vector<std::string>* failures = nullptr) {
  std::vector<std::string> missing;
  auto check = [&](const llvm::GlobalValue& gv) {
    if (!gv.isDeclaration() || gv.hasExternalWeakLinkage() || !gv.hasName()) return;
    if (const auto* f = llvm::dyn_cast<llvm::Function>(&gv); f != nullptr && f->isIntrinsic()) {
      return;
    }
    if (staged && staged->contains(gv.getName())) return;
    auto addr = lookup_symbol(jit, gv.getName());
    if (addr) return;
    // The JIT lowers thread_local variables to emulated TLS: a definition
    // from an earlier input is known by its control variable's name.
    if (gv.isThreadLocal()) {
      auto control = lookup_symbol(jit, ("__emutls_v." + gv.getName()).str());
      if (control) {
        llvm::consumeError(addr.takeError());
        return;
      }
      llvm::consumeError(control.takeError());
    }
    const std::string reason = llvm::toString(addr.takeError());
    std::string name = unversioned_name(llvm::demangle(gv.getName()));
    if (failures != nullptr && reason.rfind("Symbols not found", 0) != 0)
      failures->push_back(std::move(name) + ": " +
                          (reason.rfind("Failed to materialize", 0) == 0
                               ? "its definition failed to materialize (see the JIT session error)"
                               : unversioned_name(reason)));
    else
      missing.push_back(std::move(name));
  };
  for (const llvm::Function& f : module) check(f);
  for (const llvm::GlobalVariable& g : module.globals()) check(g);
  return missing;
}

// Results the worker finished, keyed by the exact text analysed. They are
// dropped whenever the editor stops, since the session may change after that.
struct CppInterpreter::BackgroundState {
  static constexpr std::size_t kMaxResults = 256;
  EditorBackground editor;
  std::mutex mutex;
  std::map<std::string, SemanticAnalysis> semantic;
  std::map<std::string, Completions> signatures;

  void clear() {
    std::lock_guard<std::mutex> lock(mutex);
    semantic.clear();
    signatures.clear();
  }
};

CppInterpreter::CppInterpreter(std::unique_ptr<clang::Interpreter> interp,
                               llvm::orc::LLJIT& jit,
                               std::vector<std::string> args,
                               std::unique_ptr<ProjectCompilationDatabase> database)
    : native_exports_(std::make_unique<NativeSymbolExports>()),
      interp_(std::move(interp)), jit_(jit), hooks_(*interp_, jit_), args_(std::move(args)),
      database_(std::move(database)), background_(std::make_unique<BackgroundState>()) {
  assembly_ = AssemblyCatalog::attach(jit_);
  share_internal_variables(*interp_->getCompilerInstance(), [this](llvm::StringRef symbol) {
    // Asks for the flags only: looking the address up would compile the
    // module, and a block add leaves its files uncompiled until they are used.
    auto flags = jit_.getExecutionSession().lookupFlags(
        llvm::orc::LookupKind::Static,
        {{&jit_.getMainJITDylib(), llvm::orc::JITDylibLookupFlags::MatchAllSymbols}},
        llvm::orc::SymbolLookupSet(jit_.mangleAndIntern(symbol),
                                   llvm::orc::SymbolLookupFlags::WeaklyReferencedSymbol));
    if (flags) return !flags->empty();
    llvm::consumeError(flags.takeError());
    return false;
  });
  source_reload_ = std::make_unique<SourceReload>(*interp_->getCompilerInstance());
  editor_pch_ = std::make_unique<EditorPchCache>();
  install_value_runtime();
}

// The value formatter compiles small helper functions for standard
// containers into the session; their diagnostics are not the user's.
void CppInterpreter::install_value_runtime() {
  values_ = std::make_unique<ValueRuntime>(
      interp_->getASTContext(), *interp_->getCompilerInstance(),
      [this](const std::string& source, const std::vector<std::string>& names,
             std::vector<void*>& addresses) {
        DiagnosticClientScope diagnostics(interp_->getCompilerInstance()->getDiagnostics(),
                                          std::make_unique<clang::IgnoringDiagConsumer>(), true);
        auto parsed = parse_input(*interp_, source);
        if (!parsed) {
          llvm::consumeError(parsed.takeError());
          return false;
        }
        if (llvm::Error failure = guarded_execute(*interp_, *parsed)) {
          llvm::consumeError(std::move(failure));
          if (llvm::Error undone = undo_input(*interp_, parsed->TUPart)) llvm::consumeError(std::move(undone));
          return false;
        }
        for (const std::string& name : names) {
          auto address = lookup_symbol(jit_, name);
          if (!address || !address->getValue()) {
            if (!address) llvm::consumeError(address.takeError());
            return false;
          }
          addresses.push_back(address->toPtr<void*>());
        }
        return true;
      });
  if (llvm::Error failure = interp_->ParseAndExecute(values_->prelude()))
    llvm::consumeError(std::move(failure));
  else
    values_->set_ready();
}

CppInterpreter::~CppInterpreter() {
  background_->editor.suspend();
  if (prepared_definitions_ && !prepared_definitions_->execution_attempted) {
    std::string ignored;
    cancel_defines(ignored);
  }
}

std::unique_ptr<CppInterpreter> CppInterpreter::create(
    const std::vector<std::string>& args, std::string& error) {
  auto database = ProjectCompilationDatabase::load(error);
  if (!database) return nullptr;
  std::error_code cwd_error;
  const auto directory = std::filesystem::current_path(cwd_error);
  if (cwd_error) {
    error = cwd_error.message();
    return nullptr;
  }
  const auto flags = normalize_compile_flags(args, directory.string(), error);
  if (!flags) return nullptr;
  static std::once_flag init;
  std::call_once(init, [] {
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();
    llvm::InitializeNativeTargetAsmParser();
    // Keep JIT-ed printf/std::cout output, value printing (llvm::outs()) and
    // the REPL's own output in program order, even when piped.
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    llvm::outs().SetUnbuffered();
  });

  auto ci = make_compiler(*flags);
  if (!ci) {
    error = llvm::toString(ci.takeError());
    return nullptr;
  }
  // Retain access to the JIT for hidden-symbol lookups. LLVM 22's executor
  // interface no longer exposes it. Keep Clang's native target/debugger setup.
  const llvm::Triple triple((*ci)->getTargetOpts().Triple);
  llvm::Expected<llvm::orc::JITTargetMachineBuilder> target =
      triple == llvm::Triple(llvm::sys::getProcessTriple())
          ? llvm::orc::JITTargetMachineBuilder::detectHost()
          : llvm::orc::JITTargetMachineBuilder(triple);
  if (!target) {
    error = llvm::toString(target.takeError());
    return nullptr;
  }
  auto builder = std::make_unique<llvm::orc::LLJITBuilder>();
  builder->setJITTargetMachineBuilder(std::move(*target));
  builder->setPrePlatformSetup([](llvm::orc::LLJIT& jit) {
    llvm::consumeError(llvm::orc::enableDebuggerSupport(jit));
    return llvm::Error::success();
  });
  // The builder retains the callback: do not capture a stack reference.
  auto jit = std::make_shared<llvm::orc::LLJIT*>(nullptr);
  builder->setNotifyCreatedCallback([jit](llvm::orc::LLJIT& created) {
    *jit = &created;
    return llvm::Error::success();
  });
#if LLVM_VERSION_MAJOR >= 22
  auto executor = std::make_unique<clang::IncrementalExecutorBuilder>();
  executor->JITBuilder = std::move(builder);
  auto interp = clang::Interpreter::create(std::move(*ci), std::move(executor));
#else
  auto interp = clang::Interpreter::create(std::move(*ci), std::move(builder));
#endif
  if (!interp) {
    error = llvm::toString(interp.takeError());
    return nullptr;
  }
  // Ensure the callback has run before borrowing the executor's JIT.
  auto engine = (*interp)->getExecutionEngine();
  if (!engine) {
    error = llvm::toString(engine.takeError());
    return nullptr;
  }
#if LLVM_VERSION_MAJOR == 21
  // Clang 21 parses its runtime PTU without executing it. Emit the missing
  // value-capture tag with Clang's own type and linker name in this JIT.
  const std::string runtime_tag =
      "__clang_Interpreter_NewTag __cpp_repl_runtime_newtag asm(\"" +
      (*jit)->mangle("__ci_newtag") + "\");";
  if (auto runtime = (*interp)->ParseAndExecute(runtime_tag)) {
    error = llvm::toString(std::move(runtime));
    return nullptr;
  }
#endif
  intercept_process_exit(**jit);
  return std::unique_ptr<CppInterpreter>(
      new CppInterpreter(std::move(*interp), **jit, *flags, std::move(database)));
}

// ParseAndExecute(), split up so a failed Execute can be undone.
bool CppInterpreter::run(const std::string& code, clang::Value& value,
                         bool capture_semicolon_expression) {
  if (prepared_definitions_ && !preparing_definitions_) {
    const auto lexed = lex_cpp(code);
    if (!lexed.unterminated &&
        std::all_of(lexed.tokens.begin(), lexed.tokens.end(),
                    [](const auto& token) { return token.kind == TokenKind::Comment; })) {
      return true;
    }
    llvm::errs()
        << "error: definitions are pending; use %define, %commit-defines or %cancel-defines\n";
    return false;
  }
  if (source_input_.empty() && !prepared_definitions_) {
    reload_changed_sources();
  }
  if (!global_options_changed_ || compile_scope_active_)
    return run_raw(code, value, nullptr, capture_semicolon_expression);
  SourceCompileOptions options;
  options.arguments = args_;
  std::error_code ec;
  options.directory = std::filesystem::current_path(ec).string();
  if (ec) {
    llvm::errs() << "error: " << ec.message() << '\n';
    return false;
  }
  std::string error;
  if (!reference_directory_.empty()) options.directory = reference_directory_;
  const bool result = with_compile_options(
      options, [&](const std::string&) { return run_raw(code, value, nullptr, capture_semicolon_expression); }, error);
  if (!error.empty()) llvm::errs() << "error: " << error << '\n';
  return result;
}

bool CppInterpreter::run_raw(const std::string& code, clang::Value& value,
                             std::vector<std::string>* abi_exports,
                             bool capture_semicolon_expression) {
  if (prepared_definitions_) {
    return stage_definition_input(code);
  }
  if (has_top_level_return(code)) {  // would crash the parser
    llvm::errs() << "error: 'return' is only allowed inside a function\n";
    return false;
  }
  if (has_statement_block_return(code)) {  // silently ignored, so loops never end
    llvm::errs() << "error: 'return' has no effect in a top-level statement; "
                    "use break, or put the code in a function\n";
    return false;
  }
  if (const std::string nesting = nesting_depth_error(code); !nesting.empty()) {
    llvm::errs() << "error: " << nesting << '\n';
    return false;
  }
  DefinitionTransaction definitions(*interp_->getCompilerInstance());
  bool source_committed = false;
#if LLVM_VERSION_MAJOR >= 22
  auto source_scope = llvm::scope_exit([&] {
#else
  auto source_scope = llvm::make_scope_exit([&] {
#endif
    source_reload_->finish(source_committed);
    // Per-file compilation can use settings different from args_. Keep those
    // additions in the session importer instead of replaying them in a PCH.
    editor_pch_->observe_input(source_input_.empty() ? code : std::string(), args_,
                               source_committed && source_input_.empty(),
                               interp_->getCompilerInstance());
    // Failed inputs can still change preprocessor state without changing the TU.
    semantic_context_ = nullptr;
    completion_context_ = nullptr;
    editor_identifiers_context_ = nullptr;
  });
  std::string source_error;
  if (!source_reload_->begin(source_input_, reloading_source_, source_error)) {
    llvm::errs() << "error: " << source_error << '\n';
    return false;
  }
  capture_semicolon_expressions(*interp_->getCompilerInstance(), capture_semicolon_expression);
#if LLVM_VERSION_MAJOR >= 22
  auto capture_scope = llvm::scope_exit(
      [&] { capture_semicolon_expressions(*interp_->getCompilerInstance(), false); });
#else
  auto capture_scope = llvm::make_scope_exit(
      [&] { capture_semicolon_expressions(*interp_->getCompilerInstance(), false); });
#endif
  // Clang crashes on `if (x) y` without the final ';'.
  llvm::Expected<clang::PartialTranslationUnit&> ptu =
      parse_input(*interp_, complete_trailing_statement(code));
  if (!ptu) return report(ptu.takeError());
  if (ptu->TheModule) {
    const auto instrumented = hooks_.instrument(*ptu);
    std::vector<std::string> emitted_abi;
    if (abi_exports) {
      // Itanium ABI support emitted by Clang for a virtual definition: tables,
      // RTTI and adjusting/covariant thunks must be visible to native imports
      // alongside the method itself. Preserve hidden/private RTTI visibility;
      // export only definitions which Clang made visible to native consumers.
      for (const auto& global : ptu->TheModule->global_values()) {
        const auto name = global.getName();
        if (!global.isDeclarationForLinker() && !global.hasLocalLinkage() &&
            global.getVisibility() == llvm::GlobalValue::DefaultVisibility &&
            (name.starts_with("_ZTV") || name.starts_with("_ZTT") || name.starts_with("_ZTI") ||
             name.starts_with("_ZTS") || name.starts_with("_ZTC") || name.starts_with("_ZTh") ||
             name.starts_with("_ZTv") || name.starts_with("_ZTc"))) {
          emitted_abi.push_back(name.str());
        }
      }
    }
    // An unresolved symbol would fail in the JIT, and ORC keeps retrying the
    // failed module's initializer on every later input (its platform does not
    // forget initializers of removed modules), so check before executing.
    std::vector<std::string> failures;
    const std::vector<std::string> missing =
        missing_symbols(jit_, *ptu->TheModule, nullptr, &failures);
    if (!missing.empty() || !failures.empty()) {
      hooks_.discard(instrumented);
      std::string list;
      for (const std::string& name : missing)
        list += (list.empty() ? "" : ", ") + name;
      if (!missing.empty()) {
        llvm::errs() << "error: undefined symbol"
                     << (missing.size() > 1 ? "s" : "") << ": " << list << '\n';
        llvm::errs() << "hint: use %generate-defines "
                     << (source_input_.empty() ? "<source-or-header>" : "\"" + source_input_ + "\"")
                     << " --output definitions.repl before adding or including the input\n";
      }
      // Defined, but the JIT could not provide them: the reason is the news.
      for (const std::string& failure : failures)
        llvm::errs() << "error: cannot use " << failure << '\n';
      if (llvm::Error u = undo_input(*interp_, ptu->TUPart)) report(std::move(u));
      return false;
    }
    GuardOutcome outcome;
    if (llvm::Error e = guarded_execute(*interp_, *ptu, &outcome)) {
      hooks_.discard(instrumented);
      report(std::move(e));
      if (outcome.kind == GuardOutcome::Kind::Exception ||
          outcome.kind == GuardOutcome::Kind::ForeignException) {
        // Removing a module that an exception was thrown through leaves the
        // unwinder unable to throw through the next module that needs the C++
        // personality routine (libgcc and the JIT's EH frame registration), so
        // it stays, like the effects of a program that ran up to the throw.
        definitions.commit();
        source_committed = true;
        return false;
      }
      // Drop the input whose code failed to link (e.g. a missing symbol):
      // left in place, every later input retries its initializer and fails.
      if (llvm::Error u = undo_input(*interp_, ptu->TUPart)) report(std::move(u));
      return false;
    }
    if (abi_exports) {
      *abi_exports = std::move(emitted_abi);
    }
  }
  definitions.commit();
  source_committed = true;
  if (!value_pending(*ptu)) return true;
  // The value waits in the interpreter; ParseAndExecute() hands it to a
  // Value*. An empty input does that without running anything, and Undo()
  // removes the empty input again.
  if (llvm::Error e = guarded_call(GuardScope::Execute,
                                   [&] { return interp_->ParseAndExecute("", &value); }))
    return report(std::move(e));
  if (llvm::Error e = undo_input(*interp_, nullptr)) report(std::move(e));
  return true;
}

bool CppInterpreter::execute(const std::string& code) {
  auto value = std::make_unique<clang::Value>();
  values_->reset_capture();
  values_->set_limits(options_.print_depth, options_.print_elements);
  if (!run(code, *value, options_.print_values)) {
    return false;
  }
  // Printing and destroying the value can run user code (an object's
  // destructor, and printing on LLVM 22). After a fault the value is leaked
  // rather than destroyed again.
  const GuardOutcome outcome = run_guarded(GuardScope::Execute, [&] {
    if (options_.print_values && value->isValid() && !value->isVoid()) {
      print_value(*value, llvm::outs(), *values_);
    } else if (options_.print_values) {
      std::string captured;
      if (values_->take_capture(captured)) llvm::outs() << captured;
    }
    // An object value runs its destructor here, while its code is still loaded.
    value->clear();
  });
  if (outcome.faulted()) {
    (void)value.release();
    llvm::errs() << "error: " << outcome.message() << '\n';
    return false;
  }
  return true;
}

bool CppInterpreter::set_hook(HookKind kind, const std::string& signature,
                               const std::string& body, std::string& error, const std::string& caller) {
  error.clear();
  if (prepared_definitions_) {
    error = "definitions are pending";
    return false;
  }
  if (global_options_changed_ && !compile_scope_active_) {
    return with_compile_options(
        source_compile_options(""),
        [&](const std::string&) { return hooks_.set(kind, signature, body, error, caller); },
        error);
  }
  return hooks_.set(kind, signature, body, error, caller);
}

bool CppInterpreter::restore(const std::string& signature, std::string& error, const std::string& caller) {
  error.clear();
  if (prepared_definitions_) {
    error = "definitions are pending";
    return false;
  }
  if (global_options_changed_ && !compile_scope_active_) {
    return with_compile_options(
        source_compile_options(""),
        [&](const std::string&) { return hooks_.restore(signature, error, caller); }, error);
  }
  return hooks_.restore(signature, error, caller);
}

std::vector<ActiveHook> CppInterpreter::active_hooks() const {
  return hooks_.active();
}

bool CppInterpreter::define_callable(const std::string& signature, const std::string& body,
                                     std::string& error) {
  error.clear();
  if (prepared_definitions_ && prepared_definitions_->execution_attempted) {
    error = "prepared execution failed; restart the session";
    return false;
  }
  if (global_options_changed_ && !compile_scope_active_) {
    return with_compile_options(
        source_compile_options(""), [&](const std::string&) { return define_callable(signature, body, error); }, error);
  }
  const auto callable = hooks_.definition(signature, error);
  if (!callable) {
    return false;
  }
  auto address = lookup_symbol(jit_, callable->mangled);
  if (address && address->getValue()) {
    error = "function already resolves to an existing implementation: " + signature;
    return false;
  }
  if (!address) {
    llvm::consumeError(address.takeError());
  }
  if (!prepared_definitions_ && !native_exports_->prepare(error)) {
    return false;
  }
  clang::Value value;
  std::vector<std::string> exports;
  std::string prefix;
  for (unsigned i = 0; i < callable->template_specializations; ++i) prefix += "template<> ";
  // Preparation has already parsed the use which requested this missing
  // instance. No implementation has been emitted or executed; mark its
  // declaration as an explicit specialization before supplying that body.
  const bool prepared_instance =
      prepared_definitions_ &&
      callable->function->getTemplateSpecializationKind() == clang::TSK_ImplicitInstantiation;
  const auto instantiation = callable->function->getPointOfInstantiation();
  if (prepared_instance) {
    callable->function->setTemplateSpecializationKind(clang::TSK_ExplicitSpecialization);
  }
  // The definition completes a declaration native code may already reference,
  // so it keeps that declaration's symbol instead of becoming a new version.
  DefinitionIdentityScope identity(*interp_->getCompilerInstance());
  if (!run_raw(prefix + "__attribute__((used)) " + callable->declaration + " {\n" + body + "\n}\n", value,
               &exports)) {
    discard_failed_callable_definition(*callable->function);
    if (prepared_instance) {
      callable->function->setTemplateSpecializationKind(clang::TSK_ImplicitInstantiation,
                                                        instantiation);
    }
    error = "could not define callable: " + signature;
    return false;
  }
  if (prepared_definitions_) {
    if (prepared_instance) {
      prepared_definitions_->template_instances.emplace_back(callable->function,
                                                             instantiation.getRawEncoding());
    }
    prepared_definitions_->callables.push_back(callable->function);
    prepared_definitions_->exports.push_back(callable->mangled);
    return true;
  }
  exports.insert(exports.begin(), callable->mangled);
  std::vector<std::pair<std::string, std::uintptr_t>> addresses;
  for (const auto& symbol : exports) {
    auto implementation = lookup_symbol(jit_, symbol);
    if (!implementation || !implementation->getValue()) {
      if (!implementation) {
        llvm::consumeError(implementation.takeError());
      }
      error = "callable is defined, but an emitted symbol address is unavailable: " + symbol;
      return false;
    }
    addresses.emplace_back(symbol, implementation->getValue());
  }
  if (!native_exports_->publish(addresses, error)) {
    error = "callable is defined in the session, but native publication failed: " + error;
    return false;
  }
  return true;
}

bool CppInterpreter::define_variable(const std::string& name,
                                     const std::string& initializer,
                                     std::string& error) {
  error.clear();
  if (prepared_definitions_ && prepared_definitions_->execution_attempted) {
    error = "prepared execution failed; restart the session";
    return false;
  }
  if (initializer.find_first_not_of(" \t\n\r") == std::string::npos) {
    error = "missing C++ initializer";
    return false;
  }
  const auto variable =
      variable_definition(interp_->getASTContext(), name, error);
  if (!variable) return false;
  if (variable->defined) {
    error = "variable already has a C++ definition: " + name;
    return false;
  }
  if (variable->thread_local_storage) {
    error = "native publication of thread-local storage is not supported: " + name;
    return false;
  }
  auto address = lookup_symbol(jit_, variable->mangled);
  if (address && address->getValue()) {
    error = "variable already resolves to existing storage: " + name;
    return false;
  }
  if (!address) llvm::consumeError(address.takeError());
  if (!prepared_definitions_ && !native_exports_->prepare(error)) {
    return false;
  }
  // Native imports may use even constant members never ODR-used in the REPL.
  // Force their storage to be emitted before looking up its JIT address.
  llvm::SaveAndRestore<bool> staging(preparing_definitions_, true);
  // The definition completes a declaration native code may already reference,
  // so it keeps that declaration's symbol instead of becoming a new version.
  DefinitionIdentityScope identity(*interp_->getCompilerInstance());
  if (!execute("__attribute__((used)) " + variable->declaration + " = " +
               initializer + ";\n")) {
    discard_failed_variable_definition(interp_->getASTContext(), name);
    error = "could not define variable: " + name;
    return false;
  }
  if (prepared_definitions_) {
    prepared_definitions_->variables.push_back(name);
    prepared_definitions_->exports.push_back(variable->mangled);
    return true;
  }
  auto storage = lookup_symbol(jit_, variable->mangled);
  if (!storage || !storage->getValue()) {
    if (!storage) llvm::consumeError(storage.takeError());
    error = "variable is defined, but its storage address is unavailable: " + name;
    return false;
  }
  if (!native_exports_->publish(variable->mangled, storage->getValue(), error)) {
    error = "variable is defined in the session, but native publication failed: " + error;
    return false;
  }
  return true;
}

bool CppInterpreter::stage_definition_input(const std::string& code) {
  if (has_top_level_return(code)) {
    llvm::errs() << "error: 'return' is only allowed inside a function\n";
    return false;
  }
  std::unique_ptr<DefinitionIdentityScope> identity;
  if (prepared_definitions_->source_inputs) {
    identity = std::make_unique<DefinitionIdentityScope>(*interp_->getCompilerInstance());
  }
  auto parsed = parse_input(*interp_, code);
  if (!parsed) {
    if (check_generated_default_) {
      llvm::consumeError(parsed.takeError());
      return false;
    }
    return report(parsed.takeError());
  }
  if (check_generated_default_ && !check_generated_default_(*parsed)) {
    return false;
  }
  prepared_definitions_->inputs.push_back(&*parsed);
  semantic_context_ = nullptr;
  completion_context_ = nullptr;
  editor_identifiers_context_ = nullptr;
  return true;
}

CppInterpreter::AddResult CppInterpreter::prepare_defines(const std::string& path,
                                                          const std::string& translation_unit) {
  if (prepared_definitions_) {
    return {false, "definitions are already pending"};
  }
  std::error_code ec;
  const auto file = std::filesystem::canonical(expand_home(path), ec);
  if (ec || !std::filesystem::is_regular_file(file, ec)) {
    return {false, "not a source file: " + path};
  }
  const auto name = file.string();
  if (name.find_first_of("\\\"\r\n") != std::string::npos) {
    return {false, "unsupported source filename"};
  }
  const bool added = std::find(sources_.begin(), sources_.end(), name) != sources_.end();
  std::string context = name;
  if (const auto selected = source_contexts_.find(name); selected != source_contexts_.end()) {
    context = selected->second;
  }
  if (!translation_unit.empty()) {
    const auto tu = std::filesystem::canonical(expand_home(translation_unit), ec);
    if (ec || !std::filesystem::is_regular_file(tu, ec)) {
      return {false, "not a translation unit: " + translation_unit};
    }
    context = tu.string();
    if (context.find_first_of("\\\"\r\n") != std::string::npos) {
      return {false, "unsupported translation unit filename"};
    }
  }
  std::string error;
  prepared_definitions_ = std::make_unique<PreparedDefinitions>();
  prepared_definitions_->path = name;
  prepared_definitions_->context = context;
  prepared_definitions_->reload = added;
  prepared_definitions_->transaction =
      std::make_unique<DefinitionTransaction>(*interp_->getCompilerInstance());
  if (!source_reload_->begin(name, added, error)) {
    std::string ignored;
    cancel_defines(ignored);
    return {false, error};
  }
  llvm::SaveAndRestore<bool> staging(preparing_definitions_, true);
  llvm::SaveAndRestore<std::string> source(source_input_, name);
  const auto options = source_compile_options(context);
  const bool parsed = with_compile_options(
      options,
      [&](const std::string& includes) {
        return stage_definition_input(includes + "#include \"" + name + "\"\n");
      },
      error);
  if (!parsed) {
    std::string cleanup;
    cancel_defines(cleanup);
    return {false, "could not prepare " + name + (error.empty() ? "" : ": " + error) +
                       (cleanup.empty() ? "" : "; " + cleanup)};
  }
  prepared_definitions_->source_inputs = prepared_definitions_->inputs.size();
  return {true, "prepared without execution: " + name +
                    (options.source.empty() ? "" : " (compile options: " + options.source + ")")};
}

std::optional<std::string> CppInterpreter::generate_defines(const std::string& path,
                                                            std::string& error,
                                                            const std::string& translation_unit) {
  error.clear();
  if (prepared_definitions_) {
    error = "commit or cancel the pending definitions before scanning";
    return std::nullopt;
  }
  return isolated_definition_scan(
      [&](std::string& failure) -> std::optional<std::string> {
        const auto result = prepare_defines(path, translation_unit);
        if (!result.ok) {
          failure = result.message;
          return std::nullopt;
        }
        std::optional<llvm::StringSet<>> staged;
        const auto remember_definitions = [&](const llvm::Module& module) {
          for (const auto& symbol : module.global_values()) {
            if (!symbol.isDeclarationForLinker() && !symbol.hasLocalLinkage()) {
              staged->insert(symbol.getName());
            }
          }
        };
        check_generated_default_ = [&](clang::PartialTranslationUnit& input) {
          if (!staged) {
            staged.emplace();
            for (const auto* source : prepared_definitions_->inputs) {
              if (source->TheModule) remember_definitions(*source->TheModule);
            }
          }
          if (input.TheModule && missing_symbols(jit_, *input.TheModule, &*staged).empty()) {
            remember_definitions(*input.TheModule);
            return true;
          }
          if (auto error = undo_input(*interp_, input.TUPart)) {
            failure = "could not discard a rejected generated default: " +
                      llvm::toString(std::move(error));
          }
          return false;
        };
        auto script = generate_definition_entries(
            *interp_, hooks_, jit_, *prepared_definitions_,
            [&](const std::string& target, bool callable, const std::string& value) {
              if (!failure.empty()) return false;
              DiagnosticClientScope diagnostics(interp_->getCompilerInstance()->getDiagnostics(),
                                                std::make_unique<clang::IgnoringDiagConsumer>(),
                                                true);
              std::string ignored;
              return callable ? define_callable(target, value, ignored)
                              : define_variable(target, value, ignored);
            });
        check_generated_default_ = {};
        if (!failure.empty()) return std::nullopt;
        const auto& option_file = prepared_definitions_->context;
        std::string option_error;
        if (const auto options = describe_compile_options(option_error, option_file)) {
          std::istringstream lines(*options);
          std::string comments, line;
          while (std::getline(lines, line)) {
            comments += "// " + line + '\n';
          }
          script.insert(script.find('\n') + 1, comments);
        }
        script.insert(script.find('\n') + 1, "// " + result.message + "\n");
        return script;
      },
      error);
}

bool CppInterpreter::commit_defines(std::string& error) {
  error.clear();
  if (!prepared_definitions_) {
    error = "no definitions are pending";
    return false;
  }
  auto& prepared = *prepared_definitions_;
  if (prepared.execution_attempted) {
    error = "prepared execution failed; restart the session";
    return false;
  }
  clang::PartialTranslationUnit* destination = nullptr;
  for (auto* input : prepared.inputs) {
    if (input->TheModule) {
      destination = input;
      break;
    }
  }
  if (!destination) {
    error = "prepared input has no generated module";
    return false;
  }
  auto merged = std::make_unique<llvm::Module>(destination->TheModule->getModuleIdentifier(),
                                               destination->TheModule->getContext());
  merged->setDataLayout(destination->TheModule->getDataLayout());
  merged->setTargetTriple(destination->TheModule->getTargetTriple());
  const auto link = [&](std::size_t begin, std::size_t end) {
    for (std::size_t i = begin; i < end; ++i) {
      if (prepared.inputs[i]->TheModule &&
          llvm::Linker::linkModules(*merged, llvm::CloneModule(*prepared.inputs[i]->TheModule))) {
        return false;
      }
    }
    return true;
  };
  // Definition initializers precede the source's initializers. Cloning keeps
  // the parsed modules available when a missing dependency prevents commit.
  if (!link(prepared.source_inputs, prepared.inputs.size()) || !link(0, prepared.source_inputs)) {
    error = "could not link prepared definitions; cancel and correct the batch";
    return false;
  }
  reuse_native_rtti(jit_, *merged);
  const auto missing = missing_symbols(jit_, *merged);
  if (!missing.empty()) {
    error = "undefined symbols (batch remains unexecuted): ";
    for (const auto& name : missing) {
      error += name + "; ";
    }
    return false;
  }
  if (!prepared.exports.empty() && !native_exports_->prepare(error)) {
    return false;
  }
  for (const auto& global : merged->global_values()) {
    const auto name = global.getName();
    if (!global.isDeclarationForLinker() && !global.hasLocalLinkage() &&
        global.getVisibility() == llvm::GlobalValue::DefaultVisibility &&
        (name.starts_with("_ZTV") || name.starts_with("_ZTT") || name.starts_with("_ZTI") ||
         name.starts_with("_ZTS") || name.starts_with("_ZTC") || name.starts_with("_ZTh") ||
         name.starts_with("_ZTv") || name.starts_with("_ZTc"))) {
      prepared.exports.push_back(name.str());
    }
  }
  destination->TheModule = std::move(merged);
  const auto instrumented = hooks_.instrument(*destination);
  prepared.execution_attempted = true;
  if (auto failure = guarded_execute(*interp_, *destination)) {
    hooks_.discard(instrumented);
    error = "prepared execution failed; restart the session: " + llvm::toString(std::move(failure));
    return false;
  }
  for (auto* input : prepared.inputs) {
    input->TheModule.reset();
  }
  auto exports = prepared.exports;
  if (!prepared.reload) {
    sources_.push_back(prepared.path);
  }
  source_contexts_[prepared.path] = prepared.context;
  source_reload_->finish(true);
  prepared.transaction->commit();
  prepared_definitions_.reset();
  editor_pch_->observe_input({}, args_, false, interp_->getCompilerInstance());
  semantic_context_ = nullptr;
  completion_context_ = nullptr;
  editor_identifiers_context_ = nullptr;
  std::vector<std::pair<std::string, std::uintptr_t>> addresses;
  for (const auto& name : exports) {
    auto address = lookup_symbol(jit_, name);
    if (!address) {
      error = "batch committed, but export address is unavailable: " +
              llvm::toString(address.takeError());
      return false;
    }
    addresses.emplace_back(name, address->getValue());
  }
  if (!addresses.empty() && !native_exports_->publish(addresses, error)) {
    error = "batch committed, but native publication failed: " + error;
    return false;
  }
  return true;
}

bool CppInterpreter::cancel_defines(std::string& error) {
  error.clear();
  if (!prepared_definitions_) {
    error = "no definitions are pending";
    return false;
  }
  if (prepared_definitions_->execution_attempted) {
    error = "prepared execution failed; restart the session";
    return false;
  }
  auto prepared = std::move(prepared_definitions_);
  for (auto it = prepared->inputs.rbegin(); it != prepared->inputs.rend(); ++it) {
    if (auto failure = undo_input(*interp_, (*it)->TUPart)) {
      error = "could not cancel prepared definitions: " + llvm::toString(std::move(failure));
      break;
    }
  }
  for (auto* function : prepared->callables) {
    discard_failed_callable_definition(*function);
  }
  for (const auto& [function, point] : prepared->template_instances) {
    function->setTemplateSpecializationKind(clang::TSK_ImplicitInstantiation,
                                            clang::SourceLocation::getFromRawEncoding(point));
  }
  for (const auto& name : prepared->variables) {
    discard_failed_variable_definition(interp_->getASTContext(), name);
  }
  source_reload_->finish(false);
  semantic_context_ = nullptr;
  completion_context_ = nullptr;
  editor_identifiers_context_ = nullptr;
  return error.empty();
}

std::optional<std::string> CppInterpreter::symbol_list(
    const std::string& library_regex, const std::string& name_regex,
    std::string& error, bool include_system, bool undefined_only,
    std::size_t limit) {
  error.clear();
  std::regex library, name;
  auto compile = [&](const std::string& text, std::regex& regex,
                     const char* flag) {
    try {
      regex.assign(text, std::regex::ECMAScript);
      return true;
    } catch (const std::regex_error& failure) {
      error = std::string("invalid ") + flag + " regex: " + failure.what();
      return false;
    }
  };
  if (!compile(library_regex, library, "lib") ||
      !compile(name_regex, name, "name"))
    return std::nullopt;
  SymbolNames names;
  if (undefined_only) {
    std::vector<LoadedSymbol> symbols;
    native_undefined_symbols(library, name, symbols, include_system);
    for (const auto& symbol : symbols) names.add(symbol.name);
  } else {
    native_symbol_names(library, name_regex, include_system, names);
  }
  const auto declarations =
      runtime_symbol_declarations(interp_->getASTContext());
  if (std::regex_search(std::string("<session>"), library)) {
    for (const auto& decl : declarations) {
      if (decl.defined == undefined_only) continue;
      const auto readable = unversioned_name(readable_symbol_name(decl.mangled));
      if (!std::regex_search(readable, name)) continue;
      auto address = lookup_symbol(jit_, decl.mangled);
      if (undefined_only) {
        if (address && address->getValue()) continue;
        if (!address) llvm::consumeError(address.takeError());
        names.add(readable);
        continue;
      }
      if (!address) {
        llvm::consumeError(address.takeError());
        continue;
      }
      Dl_info info{};
      if (dladdr(address->toPtr<void*>(), &info) && info.dli_fbase) continue;
      names.add(readable);
    }
  }
  return format_symbol_names(std::move(names.names), limit);
}

std::optional<std::string> CppInterpreter::evaluate(const std::string& code) {
  auto value = std::make_unique<clang::Value>();
  values_->reset_capture();
  values_->set_limits(options_.print_depth, options_.print_elements);
  if (!run(code, *value)) return std::nullopt;
  std::string printed;
  const GuardOutcome outcome = run_guarded(GuardScope::Execute, [&] {
    if (value->hasValue()) {
      llvm::raw_string_ostream os(printed);
      print_value(*value, os, *values_);
    } else {
      values_->take_capture(printed);
    }
    // An object value runs its destructor here, while its code is still loaded.
    value->clear();
  });
  if (outcome.faulted()) {
    (void)value.release();
    llvm::errs() << "error: " << outcome.message() << '\n';
    return std::nullopt;
  }
  return printed;
}

std::string CppInterpreter::load_library(const std::string& path) {
  if (prepared_definitions_) {
    return "definitions are pending";
  }
#ifdef __linux__
  // Resolve ELF PLT/GOT entries before native caller matching, even when this
  // API is used directly instead of going through LibraryManager's RTLD_NOW.
  void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_GLOBAL);
  if (!handle) {
    const char* error = dlerror();
    return error ? error : "cannot load library";
  }
#endif
  if (llvm::Error e = interp_->LoadDynamicLibrary(path.c_str())) {
#ifdef __linux__
    dlclose(handle);
#endif
    return llvm::toString(std::move(e));
  }
#ifdef __linux__
  dlclose(handle);  // The interpreter retains its own permanent library handle.
#endif
  return "";
}

void CppInterpreter::prepare_editor() {
  auto compiler = make_compiler(args_, false);
  if (!compiler) {
    llvm::consumeError(compiler.takeError());
    return;
  }
  editor_pch_->prepare(**compiler, args_);
}

std::string CppInterpreter::editor_pch_path() const {
  return editor_pch_->active() ? editor_pch_->cache_path() : std::string();
}

std::string CppInterpreter::editor_pch_status() const {
  return editor_pch_->status();
}

std::size_t CppInterpreter::editor_pch_validation_reads() const {
  return editor_pch_->validation_reads();
}

EditorAnalysis CppInterpreter::analyze_editor_input(const std::string& code,
                                                    bool completion,
                                                    bool signatures_only,
                                                    CompletionMode mode) {
  // Deeply nested input overflows the parser stack, here as much as when run.
  if (code.empty() || code.size() > 65536 || !nesting_depth_error(code).empty()) return {};
  auto compiler = make_compiler(args_, false);
  if (!compiler) {
    llvm::consumeError(compiler.takeError());
    return {};
  }
  if (completion && !signatures_only) {
    auto& context = interp_->getASTContext();
    // Rebuild once per session change, not per edited prefix. Editor lookup
    // itself can intern names in the parent, so table size is not a revision.
    if (editor_identifiers_context_ != context.getTranslationUnitDecl()) {
      editor_identifiers_.clear();
      editor_identifiers_.reserve(context.Idents.size());
      for (const auto& entry : context.Idents) {
        if (!entry.getKey().starts_with("__")) {
          editor_identifiers_.push_back(entry.getKey().str());
        }
      }
      std::sort(editor_identifiers_.begin(), editor_identifiers_.end());
      editor_identifiers_context_ = context.getTranslationUnitDecl();
    }
  }
  const bool cached = editor_pch_->prepare(**compiler, args_);
  auto result = analyze_editor(std::move(*compiler), *interp_->getCompilerInstance(), code,
                               completion, signatures_only, editor_pch_->headers(),
                               cached ? &editor_pch_->macro_snapshot() : nullptr,
                               cached ? &editor_pch_->decl_snapshot() : nullptr, mode,
                               editor_identifiers_);
  if (!cached || result.pch_loaded) return result;

  // Cache rejection must never take away editor functionality. Retry with a
  // fresh compiler and leave the persistent interpreter untouched.
  editor_pch_->invalidate("Clang rejected the cached startup PCH" +
                          (result.pch_error.empty() ? std::string() : ": " + result.pch_error));
  compiler = make_compiler(args_, false);
  if (!compiler) {
    llvm::consumeError(compiler.takeError());
    return {};
  }
  return analyze_editor(std::move(*compiler), *interp_->getCompilerInstance(), code,
                         completion, signatures_only, {}, nullptr, nullptr, mode,
                         editor_identifiers_);
}

int CppInterpreter::language_standard() const {
  const auto& language = interp_->getCompilerInstance()->getLangOpts();
  if (language.CPlusPlus26) return 26;
  if (language.CPlusPlus23) return 23;
  if (language.CPlusPlus20) return 20;
  if (language.CPlusPlus17) return 17;
  if (language.CPlusPlus14) return 14;
  return language.CPlusPlus11 ? 11 : 98;
}

std::vector<SemanticToken> CppInterpreter::semantic_tokens(const std::string& code) {
  return semantic_analysis(code).tokens;
}

CppInterpreter::SemanticAnalysis CppInterpreter::semantic_analysis(const std::string& code) {
  const auto exclusive = background_->editor.exclusive();
  return *analyze_semantics(code);
}

std::optional<CppInterpreter::SemanticAnalysis> CppInterpreter::analyze_semantics(
    const std::string& code) {
  const auto* context = interp_->getASTContext().getTranslationUnitDecl();
  if (semantic_context_ == context && semantic_code_ == code && semantic_args_ == args_) {
    return SemanticAnalysis{semantic_cache_, semantic_diagnostics_};
  }
  auto result = analyze_editor_input(code, false);
  if (result.cancelled) return std::nullopt;
  semantic_context_ = context;
  semantic_code_ = code;
  semantic_args_ = args_;
  semantic_cache_ = std::move(result.tokens);
  semantic_diagnostics_ = std::move(result.diagnostics);
  return SemanticAnalysis{semantic_cache_, semantic_diagnostics_};
}

CppInterpreter::Completions CppInterpreter::complete(const std::string& code) {
  return complete_editor(code, false);
}

CppInterpreter::Completions CppInterpreter::complete_symbol_name(const std::string& name,
                                                               bool records_only) {
  // A nonempty buffer is needed to put Clang's completion point at top level.
  auto result = complete_editor(name.empty() ? " " : name, false,
                                records_only ? CompletionMode::RecordName : CompletionMode::SymbolName);
  result.prefix = name;
  result.names.clear();
  // Command operands use qualified declaration names. Keep prefix completion
  // consistent with those operands rather than inserting an unrelated spelling
  // found through a using directive or namespace alias.
  if (name.compare(0, 2, "::") == 0) {
    for (auto& item : result.items) {
      item.text = "::" + item.text;
      item.label = item.text;
    }
  }
  result.items.erase(
      std::remove_if(result.items.begin(), result.items.end(), [&](const auto& item) {
        return item.text.compare(0, name.size(), name) != 0;
      }), result.items.end());
  for (const auto& item : result.items) result.names.push_back(item.text);
  std::sort(result.names.begin(), result.names.end());
  result.names.erase(std::unique(result.names.begin(), result.names.end()), result.names.end());
  return result;
}

CppInterpreter::Completions CppInterpreter::signatures(const std::string& code) {
  return complete_editor(code, true);
}

CppInterpreter::Completions CppInterpreter::complete_editor(const std::string& code,
                                                          bool signatures_only,
                                                          CompletionMode mode) {
  if (signatures_only && mode == CompletionMode::Code) {
    // The worker may have answered this already.
    std::lock_guard<std::mutex> lock(background_->mutex);
    const auto found = background_->signatures.find(code);
    if (found != background_->signatures.end()) return found->second;
  }
  const auto exclusive = background_->editor.exclusive();
  return *complete_editor_now(code, signatures_only, mode);
}

std::optional<CppInterpreter::Completions> CppInterpreter::complete_editor_now(
    const std::string& code, bool signatures_only, CompletionMode mode) {
  const auto* context = interp_->getASTContext().getTranslationUnitDecl();
  if (completion_context_ == context && completion_code_ == code && completion_args_ == args_ &&
      completion_mode_ == mode &&
      (!completion_signatures_only_ || signatures_only)) {
    return completion_cache_;
  }
  Completions out;
  out.prefix = std::string(trailing_identifier(code));
  auto analysis = analyze_editor_input(code, true, signatures_only, mode);
  if (analysis.cancelled) return std::nullopt;
  if (analysis.completion_prefix) {
    out.prefix = std::move(*analysis.completion_prefix);
  }
  out.items = std::move(analysis.items);
  out.signatures = std::move(analysis.signatures);
  out.signature_items = std::move(analysis.signature_items);
  out.active_parameter = analysis.active_parameter;
  std::set<std::string> names;
  for (const auto& item : out.items) {
    names.insert(item.text);
  }
  out.names.assign(names.begin(), names.end());
  completion_context_ = context;
  completion_code_ = code;
  completion_args_ = args_;
  completion_signatures_only_ = signatures_only;
  completion_mode_ = mode;
  completion_cache_ = out;
  return out;
}

void CppInterpreter::set_background_notify(std::function<void()> notify) {
  background_->editor.set_notify(std::move(notify));
}

void CppInterpreter::begin_background_editing() {
  background_->clear();
  background_->editor.resume();
}

void CppInterpreter::end_background_editing() {
  background_->editor.suspend();
  background_->clear();
}

void CppInterpreter::cancel_background_editing() { background_->editor.cancel(); }

std::optional<CppInterpreter::SemanticAnalysis> CppInterpreter::background_semantic_analysis(
    const std::string& code) {
  // Outside the line editor nothing runs in the background: answer directly.
  if (!background_->editor.active()) return semantic_analysis(code);
  {
    std::lock_guard<std::mutex> lock(background_->mutex);
    const auto found = background_->semantic.find(code);
    if (found != background_->semantic.end()) return found->second;
  }
  background_->editor.submit("semantic", [this, code](const std::atomic<bool>& cancel) {
    EditorCancelScope scope(cancel);
    auto result = analyze_semantics(code);
    if (!result || cancel.load()) return false;
    std::lock_guard<std::mutex> lock(background_->mutex);
    if (background_->semantic.size() >= BackgroundState::kMaxResults) background_->semantic.clear();
    background_->semantic[code] = std::move(*result);
    return true;
  });
  return std::nullopt;
}

std::optional<CppInterpreter::Completions> CppInterpreter::background_signatures(
    const std::string& prefix) {
  if (!background_->editor.active()) return complete_editor(prefix, true);
  {
    std::lock_guard<std::mutex> lock(background_->mutex);
    const auto found = background_->signatures.find(prefix);
    if (found != background_->signatures.end()) return found->second;
  }
  background_->editor.submit("signatures:" + prefix, [this, prefix](const std::atomic<bool>& cancel) {
    EditorCancelScope scope(cancel);
    auto result = complete_editor_now(prefix, true);
    if (!result || cancel.load()) return false;
    std::lock_guard<std::mutex> lock(background_->mutex);
    if (background_->signatures.size() >= BackgroundState::kMaxResults) {
      background_->signatures.clear();
    }
    background_->signatures[prefix] = std::move(*result);
    return true;
  });
  return std::nullopt;
}

CppInterpreter::AddResult CppInterpreter::add_source(const std::string& path) {
  return load_source(path, false);
}

CppInterpreter::AddResult CppInterpreter::reload_source(const std::string& path) {
  return load_source(path, true);
}

void CppInterpreter::reload_changed_sources() {
  for (const auto& path : source_reload_->changed_sources()) {
    auto result = reload_source(path);
    if (!result.ok) llvm::errs() << "error: " << result.message << '\n';
  }
}

CppInterpreter::AddResult CppInterpreter::load_source(const std::string& path, bool reload) {
  if (prepared_definitions_) {
    return {false, "definitions are pending"};
  }
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path file = fs::canonical(expand_home(path), ec);
  if (ec) return {false, "no such file: " + path};
  if (!fs::is_regular_file(file, ec)) return {false, "not a regular file: " + path};
  const std::string name = file.string();
  if (name.find_first_of("\"\n") != std::string::npos) {
    return {false, "cannot #include a file name with '\"' or a newline: " + name};
  }
  const bool added = std::find(sources_.begin(), sources_.end(), name) != sources_.end();
  if (added && !reload) return {false, "already added: " + name};
  if (!added && reload) return {false, "source has not been added: " + name};
  llvm::SaveAndRestore<std::string> source_scope(source_input_, name);
  llvm::SaveAndRestore<bool> reload_scope(reloading_source_, reload);
  const auto selected = source_contexts_.find(name);
  const auto options =
      source_compile_options(selected == source_contexts_.end() ? name : selected->second);
  const auto include = "#include \"" + name + "\"\n";
  if (!options.source.empty() || file_options_.count(name) ||
      (selected != source_contexts_.end() && selected->second != name) || global_options_changed_) {
    std::string error;
    if (!with_compile_options(options,
          [&](const std::string& includes) { return execute(includes + include); }, error))
      return {false,
              "could not add " + name + (error.empty() ? "" : ": " + error)};
  } else if (!execute(include)) {
    return {false, "could not add " + name};
  }
  if (!reload) sources_.push_back(name);
  return {true, std::string(reload ? "reloaded: " : "added: ") + name +
                    (options.source.empty()
                         ? ""
                         : " (compile options: " + options.source + ")")};
}

const std::string& CppInterpreter::compilation_database_path() const {
  return database_->path();
}

SourceCompileOptions CppInterpreter::source_compile_options(
    const std::string& file, const FileCompileOptions* candidate,
    const std::vector<std::string>* globals) const {
  std::error_code ec;
  SourceCompileOptions options;
  options.directory = std::filesystem::current_path(ec).string();
  if (!globals && !reference_directory_.empty())
    options.directory = reference_directory_;
  if (!file.empty()) {
    if (!candidate) {
      if (const auto found = file_options_.find(file);
          found != file_options_.end())
        candidate = &found->second;
    }
    if (!candidate || !candidate->replace_database) {
      if (const auto database = database_->options_for(file))
        options = *database;
    }
  }
  const auto& global_flags = globals ? *globals : args_;
  options.arguments.insert(options.arguments.end(), global_flags.begin(),
                           global_flags.end());
  if (candidate)
    options.arguments.insert(options.arguments.end(), candidate->flags.begin(),
                             candidate->flags.end());
  return options;
}

bool CppInterpreter::with_compile_options(const SourceCompileOptions& options,
                                          const std::function<bool(const std::string&)>& action,
                                          std::string& error) {
  auto configured = make_compiler(options.arguments);
  if (!configured) {
    error = llvm::toString(configured.takeError());
    return false;
  }
  SourceCompileScope scope(*interp_->getCompilerInstance(), **configured,
                           options.directory);
  if (!scope.error().empty()) {
    error = scope.error();
    return false;
  }
  llvm::SaveAndRestore<bool> active(compile_scope_active_, true);
  clang::Value ignored;
  const auto run_macros = [&](const std::string& code) {
    if (code.empty()) return true;
    // Retain the per-file boundary for editor prefix capture before clearing
    // the source identity used by reload bookkeeping.
    if (!source_input_.empty())
      editor_pch_->observe_input({}, args_, false, interp_->getCompilerInstance());
    // Macro setup/restoration is not another attempt to add or reload the
    // source. In particular, an epilogue must not consume failed_sources.
    llvm::SaveAndRestore<std::string> source_scope(source_input_, {});
    llvm::SaveAndRestore<bool> reload_scope(reloading_source_, false);
    return run_raw(code, ignored);
  };
  const bool prepared = run_macros(scope.prelude());
  const bool source = !source_input_.empty();
  const bool included = prepared && (source || scope.includes().empty() ||
                                     run_raw(scope.includes(), ignored));
  bool result = false;
  {
    auto& diagnostics = interp_->getCompilerInstance()->getDiagnostics();
    SourceSetupDiagnostics setup(*diagnostics.getClient(), source_input_,
                                 scope.includes().size());
    DiagnosticClientScope client(diagnostics, setup);
    result = included && action(source ? scope.includes() : std::string());
    if (!result && setup.failed)
      error = "could not apply compiler flags or forced includes";
  }
  // Failed parsing does not undo macro directives, so restore them separately.
  const bool restored = run_macros(scope.epilogue());
  ignored.clear();
  if (!prepared || !included)
    error = "could not apply compiler flags or forced includes";
  if (!restored) error = "could not restore compiler macros";
  return result && restored;
}

bool CppInterpreter::add_compile_options(const std::vector<std::string>& flags,
                                         std::string& error,
                                         const std::string& file) {
  return update_compile_options(flags, false, file, error);
}

bool CppInterpreter::set_compile_options(const std::vector<std::string>& flags,
                                         std::string& error,
                                         const std::string& file) {
  return update_compile_options(flags, true, file, error);
}

bool CppInterpreter::use_compile_options(const std::string& file,
                                         std::string& error) {
  error.clear();
  if (file.empty()) {
    error = "missing reference filename";
    return false;
  }
  const auto target = compile_file_path(file, error);
  if (target.empty()) return false;
  std::error_code ec;
  if (!file_options_.count(target) && !database_->options_for(target) &&
      !std::filesystem::is_regular_file(target, ec)) {
    error = "no source file or compile options for: " + file;
    return false;
  }
  // Re-selecting a reference rebases its database flags instead of carrying
  // flags from the previous reference into the new one. Manual globals remain.
  auto globals = reference_file_.empty() ? args_ : reference_global_overrides_;
  const auto options = source_compile_options(target, nullptr, &globals);
  // Capture relative database paths before promoting the options to globals.
  const auto flags =
      normalize_compile_flags(options.arguments, options.directory, error);
  if (!flags || !set_compile_options(*flags, error)) return false;
  reference_file_ = target;
  reference_directory_ = options.directory;
  reference_global_overrides_ = std::move(globals);
  return true;
}

bool CppInterpreter::update_compile_options(
    const std::vector<std::string>& flags, bool replace,
    const std::string& file, std::string& error) {
  error.clear();
  if (prepared_definitions_) {
    error = "definitions are pending";
    return false;
  }
  std::error_code ec;
  const auto directory = std::filesystem::current_path(ec).string();
  if (ec) {
    error = ec.message();
    return false;
  }
  const auto normalized = normalize_compile_flags(flags, directory, error);
  if (!normalized) return false;
  std::string target;
  FileCompileOptions candidate;
  SourceCompileOptions options;
  if (file.empty()) {
    options.directory = directory;
    if (!replace) options.arguments = args_;
    options.arguments.insert(options.arguments.end(), normalized->begin(),
                             normalized->end());
  } else {
    target = compile_file_path(file, error);
    if (target.empty()) return false;
    if (!replace) {
      if (const auto found = file_options_.find(target);
          found != file_options_.end())
        candidate = found->second;
    } else
      candidate.replace_database = true;
    candidate.flags.insert(candidate.flags.end(), normalized->begin(),
                           normalized->end());
    options = source_compile_options(target, &candidate);
  }
  // Construct and validate a disposable frontend; do not replay session code or
  // run forced-include initializers while merely changing configuration.
  auto configured = make_compiler(options.arguments);
  if (!configured) {
    error = llvm::toString(configured.takeError());
    return false;
  }
  SourceCompileScope validation(*interp_->getCompilerInstance(), **configured,
                                options.directory);
  if (!validation.error().empty()) {
    error = validation.error();
    return false;
  }
  if (file.empty()) {
    args_ = std::move(options.arguments);
    global_options_changed_ = true;
    if (replace) {
      reference_file_.clear();
      reference_directory_.clear();
      reference_global_overrides_.clear();
    } else if (!reference_file_.empty())
      reference_global_overrides_.insert(reference_global_overrides_.end(),
                                         normalized->begin(),
                                         normalized->end());
  } else
    file_options_[target] = std::move(candidate);
  return true;
}

std::optional<std::string> CppInterpreter::describe_compile_options(
    std::string& error, const std::string& file) const {
  error.clear();
  const auto target = file.empty() ? "" : compile_file_path(file, error);
  if (!file.empty() && target.empty()) return std::nullopt;
  const auto options = source_compile_options(target);
  std::ostringstream out;
  out << "Compile options:\n";
  auto row = [&](const char* label, const std::string& value) {
    out << "  " << std::left << std::setw(18) << label << " : " << value
        << '\n';
  };
  row("Scope", target.empty() ? "global" : target);
  row("Database", database_->path().empty() ? "(none)" : database_->path());
  if (!reference_file_.empty()) row("Reference file", reference_file_);
  row("Working directory", options.directory);
  row("Global flags", format_compile_flags(args_));
  if (!target.empty()) {
    const auto override = file_options_.find(target);
    const bool replaced =
        override != file_options_.end() && override->second.replace_database;
    const auto database = replaced ? std::optional<SourceCompileOptions>()
                                   : database_->options_for(target);
    row("Database command", replaced   ? "replaced by file options"
                            : database ? database->source
                                       : "(none)");
    row("Database flags",
        database ? format_compile_flags(database->arguments) : "(none)");
    row("File flags", override == file_options_.end()
                          ? "(none)"
                          : format_compile_flags(override->second.flags));
  }
  row("Effective flags",
      format_compile_flags(compiler_arguments(options.arguments)));
  if (target.empty()) {
    if (file_options_.empty()) row("File overrides", "(none)");
    for (const auto& [path, flags] : file_options_)
      row("File override",
          path + (flags.replace_database ? " [replaced] " : " [appended] ") +
              format_compile_flags(flags.flags));
  }
  row("Applies to",
      "future compilation; existing declarations and objects remain");
  row("Runtime updates",
      "preprocessing and language options; JIT target/code generation stay "
      "fixed");
  return out.str();
}

std::vector<std::string> CppInterpreter::class_names() {
  return user_class_names(interp_->getASTContext());
}

std::optional<std::string> CppInterpreter::describe_class(
    const std::string& name, std::string& error) {
  const clang::CXXRecordDecl* record =
      find_class(interp_->getASTContext(), name);
  if (record == nullptr) {
    error = "no class named '" + name + "' (try %class)";
    return std::nullopt;
  }
  return example::describe_class(interp_->getASTContext(), *record);
}

std::optional<std::string> CppInterpreter::describe_members(const std::string& name,
                                                            MemberKind kind, MemberOptions options,
                                                            std::string& error) {
  error.clear();
  auto& ctx = interp_->getASTContext();
  const auto* record = find_class(ctx, name);
  if (!record) {
    error = "no complete record named '" + name + "' (try %class)";
    return std::nullopt;
  }
  return example::describe_members(ctx, *record, kind, options);
}

std::string CppInterpreter::version() { return "LLVM " LLVM_VERSION_STRING; }

std::vector<std::string> CppInterpreter::symbol_names() {
  return user_symbol_names(interp_->getASTContext());
}

std::optional<std::string> CppInterpreter::symbol_type(const std::string& name,
                                                      std::string& error) {
  error.clear();
  std::string output;
  for (const auto& symbol : describe_symbols(
           interp_->getASTContext(), name,
           &interp_->getCompilerInstance()->getSema())) {
    if (!symbol.type_summary.empty()) output += symbol.type_summary + '\n';
  }
  if (output.empty()) {
    auto compiler = make_compiler(args_, false);
    if (!compiler) {
      error = llvm::toString(compiler.takeError());
      return std::nullopt;
    }
    const auto type = resolve_type_query(std::move(*compiler),
                                        *interp_->getCompilerInstance(), name, error);
    if (type) return "(" + *type + ")\n";
    error = "cannot resolve type '" + name + "': " + error;
    return std::nullopt;
  }
  return output;
}

std::optional<std::string> CppInterpreter::symbol_info(const std::string& name,
                                                       std::string& error) {
  error.clear();
  auto address_text = [&](const std::string& symbol,
                          const std::string& unavailable) {
    auto address = lookup_symbol(jit_, symbol);
    if (!address) {
      llvm::consumeError(address.takeError());
      return unavailable;
    }
    std::ostringstream out;
    out << "0x" << std::hex << address->getValue();
    return out.str();
  };
  auto symbols = describe_symbols(interp_->getASTContext(), name,
                                  &interp_->getCompilerInstance()->getSema());
  // Known session definitions and type-only declarations need no process-wide
  // import scan. Externals and names without an AST declaration still do.
  bool inspect_native = symbols.empty();
  for (const auto& symbol : symbols) {
    if (symbol.mangled.empty()) continue;
    auto address = lookup_symbol(jit_, symbol.mangled);
    if (address) {
      Dl_info info{};
      if (dladdr(address->toPtr<void*>(), &info) && info.dli_fbase) inspect_native = true;
    } else {
      llvm::consumeError(address.takeError());
      const bool defined = std::any_of(symbol.fields.begin(), symbol.fields.end(), [](const auto& field) { return field.first == "Definition" && field.second == "yes"; });
      if (!defined) inspect_native = true;
    }
  }
  auto native = inspect_native ? native_symbol_details(name) : std::vector<SymbolDescription>{};
  const auto declarations = runtime_symbol_declarations(interp_->getASTContext());
  for (auto& symbol : native) {
    const auto declaration = std::find_if(declarations.begin(), declarations.end(), [&](const auto& item) { return item.mangled == symbol.mangled; });
    if (declaration != declarations.end()) for (auto& field : symbol.fields)
      if (field.first == "Kind") field.second = declaration->kind;
  }
  if (symbols.empty() && !native.empty()) symbols = native;
  else for (auto& symbol : symbols) {
    const auto found = std::find_if(native.begin(), native.end(), [&](const auto& item) { return item.mangled == symbol.mangled; });
    if (found == native.end()) continue;
    for (const auto& field : found->fields)
      if (field.first != "Kind" && field.first != "Mangled" && field.first != "Address") symbol.fields.push_back(field);
  }
  if (symbols.empty()) {
    auto address = lookup_symbol(jit_, name);
    if (!address) {
      llvm::consumeError(address.takeError());
      address = interp_->getSymbolAddressFromLinkerName(name);
    }
    if (!address) {
      llvm::consumeError(address.takeError());
      error = "no symbol named '" + name + "'";
      return std::nullopt;
    }
    std::ostringstream value;
    value << "0x" << std::hex << address->getValue();
    SymbolDescription raw;
    raw.name = readable_symbol_name(name);
    raw.mangled = name;
    raw.fields = {{"Kind", "JIT symbol"}, {"Address", value.str()}, {"Defined", "yes (runtime symbol)"},
                  {"Declaration", "unavailable (no AST declaration)"}};
    symbols.push_back(std::move(raw));
  }
  for (auto& symbol : symbols) {
    const auto already_address = std::any_of(symbol.fields.begin(), symbol.fields.end(), [](const auto& field) { return field.first == "Address"; });
    const auto address = symbol.mangled.empty() ? symbol.address_note :
        address_text(symbol.mangled, "unavailable (not emitted or unresolved)");
    if (!already_address) symbol.fields.emplace_back("Address", address);
    if (symbol.mangled.empty()) continue;
    const bool resolved = address.rfind("0x", 0) == 0 || std::any_of(symbol.fields.begin(), symbol.fields.end(), [](const auto& field) {
      return field.first == "Address" && field.second.rfind("0x", 0) == 0;
    });
    symbol.fields.emplace_back("Resolved", resolved ? "yes" : "no (undefined or not emitted)");
    if (std::none_of(symbol.fields.begin(), symbol.fields.end(), [](const auto& field) { return field.first == "Defined"; })) {
      const bool definition = std::any_of(symbol.fields.begin(), symbol.fields.end(), [](const auto& field) { return field.first == "Definition" && field.second == "yes"; });
      symbol.fields.emplace_back("Defined", definition ? "yes (session definition)" : "no (declaration only)");
      symbol.fields.emplace_back("Undefined", !definition && !resolved ? "yes (unresolved declaration)" : "no");
    }
    const auto refs = symbol_reference_sites(interp_->getASTContext(), symbol.mangled);
    symbol.fields.emplace_back("Source refs", std::to_string(refs.size()));
    for (const auto& reference : refs) symbol.fields.emplace_back("Ref source", reference);
    const auto details = hooks_.symbol_details(symbol.mangled);
    if (!details.original_symbol.empty()) {
      symbol.fields.emplace_back("Original IR", details.original_symbol);
      symbol.fields.emplace_back("Original", address_text(details.original_symbol, "unavailable"));
      if (!details.routing_symbol.empty()) {
        symbol.fields.emplace_back("Routing IR", details.routing_symbol);
        symbol.fields.emplace_back("Routing", address_text(details.routing_symbol, "unavailable"));
      }
    }
    if (!details.original_symbol.empty() || !details.hooks.empty()) {
      if (details.hooks.empty()) symbol.fields.emplace_back("Hooks", "none");
      for (const auto& hook : details.hooks) {
        const std::string kind = hook.kind == HookKind::Mock ? "%mock" : hook.kind == HookKind::Pre ? "%pre" : "%post";
        symbol.fields.emplace_back("Hook", kind + (hook.caller.empty() ? " (global)" : " in " + hook.caller));
      }
    }
  }
  return format_symbols(symbols, name);
}

}  // namespace example
