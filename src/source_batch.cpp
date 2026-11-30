// Block add: %add for directories, globs and several files at once.
//
// The files are parsed one after another as separate inputs, but none is run
// until all of them parsed. Symbols are then resolved against the union of the
// batch, the session and the loaded libraries, and the survivors are linked
// into one module and run together, so order does not matter and files may
// call each other in both directions. Between two files, the declarations
// without external linkage that the first one wrote are hidden from lookup, so
// both may define the same `static` function.
#include <poll.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cctype>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>

#include "clang/AST/ASTContext.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Interpreter/Interpreter.h"
#include "clang/Interpreter/PartialTranslationUnit.h"
#include "clang/Lex/HeaderSearch.h"
#include "clang/Lex/Preprocessor.h"
#include "cpp_interpreter.hpp"
#include "cpp_lexer.hpp"
#include "definition_generation.hpp"
#include "definition_shadowing.hpp"
#include "diagnostic_scope.hpp"
#include "editor_pch.hpp"
#include "execution_guard.hpp"
#include "interpreter_symbols.hpp"
#include "interpreter_undo.hpp"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Demangle/Demangle.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"
#include "llvm/Support/SaveAndRestore.h"
#include "llvm/Support/raw_ostream.h"
#include "project_compilation_database.hpp"
#include "source_compile_options.hpp"
#include "source_reload.hpp"

namespace example {
namespace {

// Keeps the first error of each file, and the note that follows it (clang
// attaches "previous definition is here" there, which names the other file).
// Warnings are dropped unless the command asked for every diagnostic.
class BatchDiagnostics : public clang::DiagnosticConsumer {
 public:
  BatchDiagnostics(clang::DiagnosticConsumer* forward, bool verbose)
      : forward_(forward), verbose_(verbose) {}
  void reset() {
    error_.clear();
    note_.clear();
    collecting_ = false;
    errors_ = 0;
  }
  // Called once when a single file produces more than `limit` errors. That is a
  // file the session cannot use, and it is also what a parser loop looks like (a
  // file that ends inside an open brace makes the incremental parser report
  // "expected expression" forever).
  void on_runaway(std::size_t limit, std::function<void()> action) {
    limit_ = limit;
    runaway_ = std::move(action);
  }
  std::string summary() const {
    if (error_.empty()) return "";
    return note_.empty() ? error_ : error_ + " (" + note_ + ")";
  }
  void HandleDiagnostic(clang::DiagnosticsEngine::Level level,
                        const clang::Diagnostic& info) override {
    if (verbose_ && forward_) forward_->HandleDiagnostic(level, info);
    if (level >= clang::DiagnosticsEngine::Error) {
      if (limit_ && ++errors_ > limit_ && runaway_) {
        auto action = std::move(runaway_);
        runaway_ = nullptr;
        action();
      }
      if (error_.empty()) {
        error_ = render(info);
        collecting_ = true;
      } else {
        collecting_ = false;
      }
    } else if (level == clang::DiagnosticsEngine::Note) {
      if (collecting_ && note_.empty()) note_ = render(info);
    } else {
      collecting_ = false;
    }
  }

 private:
  static std::string render(const clang::Diagnostic& info) {
    llvm::SmallString<256> text;
    info.FormatDiagnostic(text);
    std::string where;
    if (info.hasSourceManager() && info.getLocation().isValid()) {
      const auto presumed = info.getSourceManager().getPresumedLoc(info.getLocation());
      if (presumed.isValid())
        where = std::string(presumed.getFilename()) + ":" + std::to_string(presumed.getLine()) +
                ":" + std::to_string(presumed.getColumn()) + ": ";
    }
    return where + std::string(text.str());
  }
  clang::DiagnosticConsumer* forward_;
  bool verbose_;
  std::string error_;
  std::string note_;
  bool collecting_ = false;
  std::size_t errors_ = 0;
  std::size_t limit_ = 0;
  std::function<void()> runaway_;
};

// The first #include outside any #if block that no header search directory can
// satisfy, or "". Clang reports it as a fatal error, and an added file that
// stops on one can crash the incremental parser at the end of the input
// (observed with a file that includes a missing <gtest/gtest.h>), so such a
// file is rejected before it is parsed. Includes inside #if are not checked.
std::string unresolved_include(const std::string& file, clang::CompilerInstance& compiler) {
  std::ifstream in(file, std::ios::binary);
  if (!in) return "";
  std::ostringstream text;
  text << in.rdbuf();
  const std::string source = text.str();
  const LexResult lexed = lex_cpp(source);
  const std::filesystem::path directory = std::filesystem::path(file).parent_path();
  std::error_code ec;
  int depth = 0;
  for (const Token& token : lexed.tokens) {
    if (token.kind != TokenKind::Preprocessor) continue;
    std::string_view line = std::string_view(source).substr(token.begin, token.end - token.begin);
    line.remove_prefix(1);  // '#'
    while (!line.empty() && std::isspace(static_cast<unsigned char>(line.front())))
      line.remove_prefix(1);
    const auto word = line.substr(0, line.find_first_not_of("abcdefghijklmnopqrstuvwxyz_"));
    if (word == "if" || word == "ifdef" || word == "ifndef") {
      ++depth;
    } else if (word == "endif") {
      --depth;
    } else if ((word == "include" || word == "include_next") && depth == 0) {
      line.remove_prefix(word.size());
      while (!line.empty() && std::isspace(static_cast<unsigned char>(line.front())))
        line.remove_prefix(1);
      if (line.size() < 3 || (line.front() != '"' && line.front() != '<')) continue;
      const bool angled = line.front() == '<';
      const auto close = line.find(angled ? '>' : '"', 1);
      if (close == std::string_view::npos) continue;
      const std::string name(line.substr(1, close - 1));
      if (!angled && std::filesystem::exists(directory / name, ec)) continue;
      bool found = std::filesystem::path(name).is_absolute() && std::filesystem::exists(name, ec);
      auto& search = compiler.getPreprocessor().getHeaderSearchInfo();
      for (auto it = search.search_dir_begin(); !found && it != search.search_dir_end(); ++it) {
        const std::filesystem::path root = (*it).getName().str();
        if ((*it).isNormalDir()) {
          found = std::filesystem::exists(root / name, ec);
        } else if ((*it).isFramework()) {
          const auto slash = name.find('/');
          found = slash != std::string::npos &&
                  std::filesystem::exists(root / (name.substr(0, slash) + ".framework") /
                                              "Headers" / name.substr(slash + 1),
                                          ec);
        } else {
          found = true;  // a header map: cannot tell, so do not reject
        }
      }
      if (!found) return std::string(angled ? "<" : "\"") + name + (angled ? ">" : "\"");
    }
  }
  return "";
}

bool abi_table_symbol(llvm::StringRef name) {
  return name.starts_with("_ZTV") || name.starts_with("_ZTT") || name.starts_with("_ZTI") ||
         name.starts_with("_ZTS") || name.starts_with("_ZTC") || name.starts_with("_ZTh") ||
         name.starts_with("_ZTv") || name.starts_with("_ZTc");
}

// Each input is its own module, and Clang decides per module that a class whose
// key function is defined somewhere in the session owns its vtable and RTTI, so
// the same strong definition appears in every file that uses the class. Linking
// those modules together would report them as multiply defined; make the
// duplicates mergeable, as the linker treats inline definitions. (A later input
// that uses such a class still emits its own copy and the JIT rejects it; that
// is the same limit a single %add has.)
void merge_duplicate_abi_tables(const std::vector<llvm::Module*>& modules) {
  std::map<std::string, std::vector<llvm::GlobalValue*>> definitions;
  for (llvm::Module* module : modules)
    for (llvm::GlobalValue& value : module->global_values())
      if (!value.isDeclaration() && value.getLinkage() == llvm::GlobalValue::ExternalLinkage &&
          abi_table_symbol(value.getName()))
        definitions[value.getName().str()].push_back(&value);
  for (auto& entry : definitions)
    if (entry.second.size() > 1)
      for (llvm::GlobalValue* value : entry.second)
        value->setLinkage(llvm::GlobalValue::LinkOnceODRLinkage);
}

// The JIT lowers thread-local variables to emulated TLS and refers to
// "__emutls_v.<name>". A variable that only a native library defines (for
// example libstdc++'s std::__once_callable behind std::call_once) has no such
// symbol, so the module that uses it cannot be linked, and linking fails for
// every file merged with it. Returns the name Clang needs, if it is not there.
std::string missing_emutls(const llvm::GlobalValue& value, llvm::orc::LLJIT& jit) {
  const auto* variable = llvm::dyn_cast<llvm::GlobalVariable>(&value);
  if (!variable || !variable->isThreadLocal() || !variable->isDeclaration() || !variable->hasName())
    return "";
  const std::string name = "__emutls_v." + variable->getName().str();
  auto address = lookup_symbol(jit, name);
  if (address) return "";
  llvm::consumeError(address.takeError());
  return name;
}

std::string describe_missing(const std::string& name) {
  if (name.rfind("__emutls_v.", 0) == 0)
    return "thread_local " + llvm::demangle(name.substr(11)) +
           " (defined by a native library; JIT code cannot link emulated TLS to it)";
  return llvm::demangle(name);
}


std::atomic<unsigned> batch_serial{0};


// Takes the static-initializer entries out of llvm.global_ctors, in priority
// order, and gives each function a name other modules can reach. A module
// without entries is only added to the JIT, and nothing of it is compiled until
// something needs it.
std::vector<std::string> detach_initializers(llvm::Module& module, unsigned batch, std::size_t unit) {
  std::vector<std::string> names;
  auto* ctors = module.getGlobalVariable("llvm.global_ctors");
  if (!ctors) return names;
  std::vector<std::pair<std::uint64_t, llvm::Function*>> entries;
  if (const auto* array = ctors->hasInitializer()
                              ? llvm::dyn_cast<llvm::ConstantArray>(ctors->getInitializer())
                              : nullptr)
    for (const llvm::Use& use : array->operands()) {
      const auto* entry = llvm::dyn_cast<llvm::ConstantStruct>(use.get());
      if (!entry || entry->getNumOperands() < 2) continue;
      const auto* priority = llvm::dyn_cast<llvm::ConstantInt>(entry->getOperand(0));
      auto* function = llvm::dyn_cast<llvm::Function>(entry->getOperand(1)->stripPointerCasts());
      if (priority && function) entries.emplace_back(priority->getZExtValue(), function);
    }
  std::stable_sort(entries.begin(), entries.end(),
                   [](const auto& left, const auto& right) { return left.first < right.first; });
  ctors->eraseFromParent();
  for (auto& entry : entries) {
    entry.second->setName("__cpp_repl_batch_init_" + std::to_string(batch) + "_" +
                          std::to_string(unit) + "_" + std::to_string(names.size()));
    entry.second->setLinkage(llvm::GlobalValue::ExternalLinkage);
    entry.second->setComdat(nullptr);
    names.push_back(entry.second->getName().str());
  }
  return names;
}

// One module whose own initializer calls every file's initializers in order.
template <class TripleT>
std::unique_ptr<llvm::Module> initializer_module(llvm::LLVMContext& context,
                                                 const llvm::DataLayout& layout,
                                                 const TripleT& triple, unsigned batch,
                                                 const std::vector<std::string>& names) {
  auto module = std::make_unique<llvm::Module>("cpp_repl_batch_init_" + std::to_string(batch), context);
  module->setDataLayout(layout);
  module->setTargetTriple(triple);
  auto* type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  auto* run = llvm::Function::Create(type, llvm::GlobalValue::InternalLinkage,
                                     "__cpp_repl_batch_run", module.get());
  llvm::IRBuilder<> builder(llvm::BasicBlock::Create(context, "entry", run));
  for (const auto& name : names)
    builder.CreateCall(llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage, name,
                                              module.get()));
  builder.CreateRetVoid();
  llvm::appendToGlobalCtors(*module, run, 65535);
  return module;
}

std::string join_names(const std::vector<std::string>& names) {
  std::string list;
  const std::size_t shown = std::min<std::size_t>(names.size(), 3);
  for (std::size_t i = 0; i < shown; ++i) list += (i ? ", " : "") + names[i];
  if (names.size() > shown) list += " and " + std::to_string(names.size() - shown) + " more";
  return list;
}

}  // namespace

class SourceBatch {
 public:
  SourceBatch(CppInterpreter& cpp, const BlockAddOptions& options) : cpp_(cpp), options_(options) {}
  BlockAddReport run(const std::vector<std::string>& operands);
  // After a fault (Ctrl+C) jumped out of run(): undo what the batch had open.
  void abandon(BlockAddReport& report, const std::string& reason);

 private:
  struct Item {
    std::size_t index = 0;                 // position in the command's file list
    std::string path;
    SourceCompileOptions compile;
    bool scoped = false;
    std::string key;                       // files with the same key share an options scope
    clang::PartialTranslationUnit* ptu = nullptr;
    std::string error;                     // why this file is not part of the batch
    bool committed = false;
  };
  struct Group {
    SourceCompileOptions compile;
    bool scoped = false;
    std::vector<Item*> items;
  };

  clang::CompilerInstance& compiler() { return *cpp_.interp_->getCompilerInstance(); }
  void prepare_items(const std::vector<std::string>& files);
  std::vector<Group> group(const std::vector<Item*>& live) const;
  std::vector<std::string> describe_plan(const std::vector<Item*>& live) const;
  struct ProbeInfo {
    std::vector<std::string> defined;  // symbols this file's module defines for others
    std::vector<std::string> missing;  // symbols it needs that the session cannot supply
  };
  void open();
  bool parse(const std::vector<Item*>& live, bool stop_on_failure);
  bool parse_file(Item& item, const std::string& includes);
  bool probe(const std::vector<Item*>& live);
  void probe_child(const std::vector<Item*>& subset, int fd);
  void probe_report(const Item& item, bool ok);
  void probe_resolve(const std::vector<Item*>& live);
  void resolve(const std::vector<Item*>& live);
  bool commit(const std::vector<Item*>& live, std::string& error);
  void finish_commit(const std::vector<Item*>& files);
  void rollback();
  void forget_editor_state();
  void progress(const std::string& path);

  CppInterpreter& cpp_;
  BlockAddOptions options_;
  std::vector<Item> items_;
  std::unique_ptr<BatchDiagnostics> diagnostics_;
  std::unique_ptr<DiagnosticClientScope> client_;
  bool previous_preparing_ = false;
  bool open_ = false;
  std::string fatal_;
  std::size_t parsed_ = 0;
  std::size_t total_ = 0;
  int probe_fd_ = -1;  // set in the trial child: where it reports each file
  std::map<std::size_t, ProbeInfo> info_;
  std::string probe_error_;
  std::string execution_error_;  // a static initializer threw; the batch stays added
};

void SourceBatch::prepare_items(const std::vector<std::string>& files) {
  items_.clear();
  items_.reserve(files.size());
  for (const auto& path : files) {
    Item item;
    item.index = items_.size();
    item.path = path;
    const auto selected = cpp_.source_contexts_.find(path);
    item.compile = cpp_.source_compile_options(
        selected == cpp_.source_contexts_.end() ? path : selected->second);
    item.scoped = !item.compile.source.empty() || cpp_.file_options_.count(path) ||
                  (selected != cpp_.source_contexts_.end() && selected->second != path) ||
                  cpp_.global_options_changed_;
    if (item.scoped) {
      item.key = item.compile.directory;
      for (const auto& argument : item.compile.arguments) item.key += '\x1f' + argument;
    }
    items_.push_back(std::move(item));
  }
}

std::vector<SourceBatch::Group> SourceBatch::group(const std::vector<Item*>& live) const {
  std::vector<Group> groups;
  std::map<std::string, std::size_t> index;
  for (Item* item : live) {
    const std::string key = item->scoped ? "o" + item->key : std::string();
    auto found = index.find(key);
    if (found == index.end()) {
      found = index.emplace(key, groups.size()).first;
      groups.push_back({item->compile, item->scoped, {}});
    }
    groups[found->second].items.push_back(item);
  }
  return groups;
}

std::vector<std::string> SourceBatch::describe_plan(const std::vector<Item*>& live) const {
  std::vector<std::string> lines;
  const auto groups = group(live);
  lines.push_back("plan: " + std::to_string(live.size()) + " files, " +
                  std::to_string(groups.size()) + " compile option " +
                  (groups.size() == 1 ? "group" : "groups") +
                  "; parsed in this order, then linked and run in file order");
  std::size_t number = 0;
  for (const auto& entry : groups) {
    std::string label = "options";
    if (!entry.scoped) {
      label = "session options";
    } else if (!entry.compile.source.empty()) {
      label = "options from " + entry.compile.source;
    } else {
      label = "session options with per-file overrides";
    }
    lines.push_back("group " + std::to_string(++number) + ": " + std::to_string(entry.items.size()) +
                    " files, " + label);
    for (const Item* item : entry.items) lines.push_back("  " + item->path);
  }
  return lines;
}

void SourceBatch::progress(const std::string& path) {
  if (options_.verbose) {  // one line per file, so a crash names the file
    llvm::errs() << "parsing " << parsed_ << '/' << total_ << ": " << path << '\n';
    return;
  }
  if (!isatty(STDERR_FILENO)) return;
  const auto slash = path.find_last_of('/');
  llvm::errs() << "\r\033[Kparsing " << parsed_ << '/' << total_ << ": "
               << (slash == std::string::npos ? path : path.substr(slash + 1));
  llvm::errs().flush();
}

void SourceBatch::open() {
  cpp_.prepared_definitions_ = std::make_unique<PreparedDefinitions>();
  cpp_.prepared_definitions_->path = "<block add>";
  cpp_.prepared_definitions_->transaction = std::make_unique<DefinitionTransaction>(compiler());
  previous_preparing_ = cpp_.preparing_definitions_;
  cpp_.preparing_definitions_ = true;
  cpp_.source_reload_->begin_batch();
  auto& engine = compiler().getDiagnostics();
  diagnostics_ = std::make_unique<BatchDiagnostics>(engine.getClient(), options_.verbose);
  client_ = std::make_unique<DiagnosticClientScope>(engine, *diagnostics_);
  fatal_.clear();
  open_ = true;
}

void SourceBatch::forget_editor_state() {
  cpp_.editor_pch_->observe_input({}, cpp_.args_, false, &compiler());
  cpp_.semantic_context_ = nullptr;
  cpp_.completion_context_ = nullptr;
  cpp_.editor_identifiers_context_ = nullptr;
}

bool SourceBatch::parse_file(Item& item, const std::string& includes) {
  llvm::SaveAndRestore<std::string> source(cpp_.source_input_, item.path);
  ++parsed_;
  progress(item.path);
  if (probe_fd_ >= 0) {
    const std::string line = "S\t" + std::to_string(item.index) + "\n";
    if (::write(probe_fd_, line.data(), line.size()) < 0) _exit(1);
  }
  const auto finish = [&](bool ok) {
    if (probe_fd_ >= 0) probe_report(item, ok);
    return ok;
  };
  std::string error;
  if (!cpp_.source_reload_->begin(item.path, false, error)) {
    item.error = error;
    cpp_.source_reload_->end_root(false);
    return finish(false);
  }
  if (const std::string missing = unresolved_include(item.path, compiler()); !missing.empty()) {
    item.error = item.path + ":1:1: fatal error: " + missing + " file not found";
    cpp_.source_reload_->end_root(false);
    return finish(false);
  }
  diagnostics_->reset();
  if (probe_fd_ >= 0)
    diagnostics_->on_runaway(10, [&] {
      const std::string first = diagnostics_->summary();
      item.error = item.path + ": stopped after 10 errors (" + first +
                   "); a file that ends inside an open brace, string or comment makes the "
                   "parser report errors without end";
      probe_report(item, false);
      _exit(0);
    });
  auto parsed = parse_input(*cpp_.interp_, includes + "#include \"" + item.path + "\"\n");
  if (!parsed) {
    llvm::consumeError(parsed.takeError());
    item.error = diagnostics_->summary();
    if (item.error.empty()) item.error = "parsing failed";
    cpp_.source_reload_->end_root(false);
    return finish(false);
  }
  item.ptu = &*parsed;
  cpp_.prepared_definitions_->inputs.push_back(item.ptu);
  hide_file_local_names(compiler(), *item.ptu->TUPart, item.path);
  cpp_.source_reload_->end_root(true);
  return finish(true);
}

bool SourceBatch::parse(const std::vector<Item*>& live, bool stop_on_failure) {
  total_ = std::max(total_, parsed_ + live.size());
  bool stopped = false;
  for (auto& entry : group(live)) {
    if (stopped) break;
    // A scoped group enters its compile options once for all its files.
    llvm::SaveAndRestore<std::string> source(cpp_.source_input_, entry.items.front()->path);
    const auto action = [&](const std::string& includes) {
      for (Item* item : entry.items)
        if (!parse_file(*item, includes) && stop_on_failure) {
          stopped = true;
          break;
        }
      return true;
    };
    if (!entry.scoped) {
      action("");
      continue;
    }
    std::string error;
    const bool ok = cpp_.with_compile_options(entry.compile, action, error);
    if (ok) continue;
    if (error.empty()) error = "could not apply compiler flags or forced includes";
    bool any_parsed = false;
    for (Item* item : entry.items) {
      any_parsed |= item->ptu != nullptr;
      if (!item->ptu && item->error.empty()) item->error = error;
    }
    // Setup failed after files parsed: the macro state cannot be trusted.
    if (any_parsed && fatal_.empty()) fatal_ = error;
  }
  if (!options_.verbose && isatty(STDERR_FILENO)) llvm::errs() << "\r\033[K";
  return !stopped;
}

void SourceBatch::resolve(const std::vector<Item*>& live) {
  for (bool changed = true; changed;) {
    changed = false;
    llvm::StringSet<> staged;
    for (const Item* item : live) {
      if (!item->ptu || !item->error.empty() || !item->ptu->TheModule) continue;
      for (const auto& symbol : item->ptu->TheModule->global_values())
        if (!symbol.isDeclarationForLinker() && !symbol.hasLocalLinkage())
          staged.insert(symbol.getName());
    }
    for (Item* item : live) {
      if (!item->ptu || !item->error.empty() || !item->ptu->TheModule) continue;
      auto missing = missing_symbols(cpp_.jit_, *item->ptu->TheModule, &staged, nullptr);
      for (const auto& value : item->ptu->TheModule->global_values())
        if (const std::string tls = missing_emutls(value, cpp_.jit_);
            !tls.empty() && !staged.contains(tls.substr(11)))
          missing.push_back(describe_missing(tls));
      if (missing.empty()) continue;
      item->error = std::string("undefined symbol") + (missing.size() > 1 ? "s" : "") + ": " +
                    join_names(missing);
      changed = true;
    }
  }
}

void SourceBatch::probe_report(const Item& item, bool ok) {
  std::string line;
  if (!ok) {
    std::string message = item.error;
    std::replace(message.begin(), message.end(), '\n', ' ');
    std::replace(message.begin(), message.end(), '\t', ' ');
    line = "F\t" + std::to_string(item.index) + "\t" + message + "\n";
  } else {
    std::string defined, missing;
    if (item.ptu && item.ptu->TheModule)
      for (const llvm::GlobalValue& value : item.ptu->TheModule->global_values()) {
        if (!value.hasName()) continue;
        if (!value.isDeclaration()) {
          // Incremental mode emits many ordinary definitions as linkonce_odr.
          if (!value.isDeclarationForLinker() && !value.hasLocalLinkage()) {
            defined += value.getName().str() + '\x1f';
            if (const auto* variable = llvm::dyn_cast<llvm::GlobalVariable>(&value);
                variable && variable->isThreadLocal())
              defined += "__emutls_v." + value.getName().str() + '\x1f';
          }
          continue;
        }
        if (const auto* variable = llvm::dyn_cast<llvm::GlobalVariable>(&value);
            variable && variable->isThreadLocal()) {
          // Emulated TLS: only the control variable counts, not the plain name.
          if (const std::string tls = missing_emutls(value, cpp_.jit_); !tls.empty())
            missing += tls + '\x1f';
          continue;
        }
        if (value.hasExternalWeakLinkage()) continue;
        if (const auto* function = llvm::dyn_cast<llvm::Function>(&value);
            function && function->isIntrinsic())
          continue;
        auto address = lookup_symbol(cpp_.jit_, value.getName());
        if (address) continue;
        llvm::consumeError(address.takeError());
        missing += value.getName().str() + '\x1f';
      }
    line = "O\t" + std::to_string(item.index) + "\t" + defined + "\t" + missing + "\n";
  }
  std::size_t done = 0;
  while (done < line.size()) {
    const auto count = ::write(probe_fd_, line.data() + done, line.size() - done);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) _exit(1);
    done += static_cast<std::size_t>(count);
  }
}

// The trial pass runs in a forked child: Clang's recovery from a rejected input
// is imperfect (a rejected file that first includes <cstdint> removes ::uint8_t
// from the session for good, and some failures crash the parser), so a file is
// parsed here first and only the files that load are parsed in this session.
// The child stops at its first failure and is started again after it, so one bad
// file cannot hide the files behind it.
void SourceBatch::probe_child(const std::vector<Item*>& subset, int fd) {
  // The command runs inside a guarded region of the parent; a fault here must
  // not jump into the copy of the parent's frames.
  reset_guard_in_forked_child();
  probe_fd_ = fd;
#ifdef __linux__
  // A looping parse allocates until the host runs out of memory; stop it at
  // a few GiB beyond what the session already maps.
  if (std::ifstream statm("/proc/self/statm"); statm) {
    unsigned long pages = 0;
    statm >> pages;
    rlimit limit{};
    if (pages && getrlimit(RLIMIT_AS, &limit) == 0) {
      const rlim_t wanted = static_cast<rlim_t>(pages) * static_cast<rlim_t>(sysconf(_SC_PAGESIZE)) +
                            (static_cast<rlim_t>(6) << 30);
      if (limit.rlim_cur == RLIM_INFINITY || limit.rlim_cur > wanted) {
        limit.rlim_cur = wanted;
        setrlimit(RLIMIT_AS, &limit);
      }
    }
  }
#endif
  open();
  parse(subset, true);
}

bool SourceBatch::probe(const std::vector<Item*>& live) {
  constexpr auto quiet_limit = std::chrono::seconds(120);
  std::map<std::size_t, std::size_t> position;
  for (std::size_t i = 0; i < live.size(); ++i) position[live[i]->index] = i;
  info_.clear();
  std::size_t next = 0;
  while (next < live.size()) {
    int fds[2];
    if (pipe(fds) != 0) {
      probe_error_ = std::strerror(errno);
      return false;
    }
    parsed_ = next;
    llvm::errs().flush();
    llvm::outs().flush();
    const pid_t child = fork();
    if (child < 0) {
      probe_error_ = std::strerror(errno);
      close(fds[0]);
      close(fds[1]);
      return false;
    }
    if (child == 0) {
      close(fds[0]);
      probe_child(std::vector<Item*>(live.begin() + static_cast<std::ptrdiff_t>(next), live.end()),
                  fds[1]);
      close(fds[1]);
      _exit(0);  // no copied JIT destructors or user atexit handlers
    }
    close(fds[1]);
    std::string buffer;
    long started = -1;
    std::size_t covered = next;
    bool timed_out = false;
    bool interrupted = false;
    auto last_activity = std::chrono::steady_clock::now();
    // Ctrl+C reaches this thread through the command's guarded region; the
    // child is stopped and the batch ends with the session as it was.
    const GuardOutcome waiting = run_guarded(GuardScope::Execute, [&] {
      for (;;) {
        pollfd entry{fds[0], POLLIN, 0};
        const int ready = poll(&entry, 1, 500);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) break;
        if (!ready) {
          if (std::chrono::steady_clock::now() - last_activity > quiet_limit) {
            kill(child, SIGKILL);
            timed_out = true;
            break;
          }
          continue;
        }
        char chunk[65536];
        const auto count = read(fds[0], chunk, sizeof chunk);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        last_activity = std::chrono::steady_clock::now();
        buffer.append(chunk, static_cast<std::size_t>(count));
        for (std::size_t end; (end = buffer.find('\n')) != std::string::npos;) {
          const std::string line = buffer.substr(0, end);
          buffer.erase(0, end + 1);
          std::vector<std::string> fields;
          for (std::size_t from = 0;;) {
            const auto tab = line.find('\t', from);
            fields.push_back(line.substr(from, tab == std::string::npos ? tab : tab - from));
            if (tab == std::string::npos) break;
            from = tab + 1;
          }
          if (fields.size() < 2) continue;
          const std::size_t index = std::strtoull(fields[1].c_str(), nullptr, 10);
          if (index >= items_.size() || !position.count(index)) continue;
          if (fields[0] == "S") {
            started = static_cast<long>(index);
          } else if (fields[0] == "F" && fields.size() >= 3) {
            items_[index].error = fields[2];
            covered = position[index] + 1;
            started = -1;
          } else if (fields[0] == "O" && fields.size() >= 4) {
            ProbeInfo info;
            for (int part = 2; part <= 3; ++part) {
              auto& names = part == 2 ? info.defined : info.missing;
              for (std::size_t from = 0; from < fields[part].size();) {
                const auto stop = fields[part].find('\x1f', from);
                names.push_back(fields[part].substr(from, stop - from));
                if (stop == std::string::npos) break;
                from = stop + 1;
              }
            }
            info_[index] = std::move(info);
            covered = position[index] + 1;
            started = -1;
          }
        }
      }
    });
    if (waiting.faulted()) {
      kill(child, SIGKILL);
      probe_error_ = waiting.message();
      interrupted = true;
    }
    close(fds[0]);
    int status = 0;
    pid_t waited;
    do {
      waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (interrupted) return false;
    if (started >= 0) {
      Item& item = items_[static_cast<std::size_t>(started)];
      if (timed_out)
        item.error = item.path + ": no progress for " +
                     std::to_string(quiet_limit.count()) + " s; the parse was stopped";
      else if (waited >= 0 && WIFSIGNALED(status))
        item.error = item.path + ": the compiler crashed on this file (signal " +
                     std::to_string(WTERMSIG(status)) + ", " + strsignal(WTERMSIG(status)) + ")";
      else
        item.error = item.path + ": the trial process ended unexpectedly";
      covered = position[static_cast<std::size_t>(started)] + 1;
    }
    if (covered == next) {
      probe_error_ = "the trial process ended before it reported any file";
      return false;
    }
    next = covered;
  }
  return true;
}

// Symbols the surviving files need and nobody supplies, with the files that
// depend on a dropped file dropped in turn.
void SourceBatch::probe_resolve(const std::vector<Item*>& live) {
  for (bool changed = true; changed;) {
    changed = false;
    std::set<std::string> defined;
    for (const Item* item : live) {
      if (!item->error.empty()) continue;
      const auto found = info_.find(item->index);
      if (found != info_.end()) defined.insert(found->second.defined.begin(), found->second.defined.end());
    }
    for (Item* item : live) {
      if (!item->error.empty()) continue;
      const auto found = info_.find(item->index);
      if (found == info_.end()) continue;
      std::vector<std::string> missing;
      for (const auto& name : found->second.missing)
        if (!defined.count(name)) missing.push_back(describe_missing(name));
      if (missing.empty()) continue;
      item->error = std::string("undefined symbol") + (missing.size() > 1 ? "s" : "") + ": " +
                    join_names(missing);
      changed = true;
    }
  }
}

void SourceBatch::rollback() {
  open_ = false;
  release_file_local_names(compiler(), true);
  auto prepared = std::move(cpp_.prepared_definitions_);
  for (auto it = prepared->inputs.rbegin(); it != prepared->inputs.rend(); ++it)
    if (auto failure = undo_input(*cpp_.interp_, (*it)->TUPart)) {
      if (fatal_.empty())
        fatal_ = "could not undo the batch: " + llvm::toString(std::move(failure));
      else
        llvm::consumeError(std::move(failure));
      break;
    }
  cpp_.source_reload_->end_batch(false);
  client_.reset();
  diagnostics_.reset();
  cpp_.preparing_definitions_ = previous_preparing_;
  prepared.reset();  // restores declarations the batch had shadowed
  forget_editor_state();
}

// The files' modules are added to the JIT one by one, as they were parsed, with
// their static initializers taken out; a last module then runs the initializers
// in list order. Nothing is merged, so the cost does not grow with the batch
// (llvm::Linker rebuilds the destination's type table for every module it
// links), and ORC resolves references between the modules, cycles included,
// when the last module needs them.
bool SourceBatch::commit(const std::vector<Item*>& live, std::string& error) {
  std::vector<Item*> files;
  for (Item* item : live)
    if (item->ptu && item->error.empty()) files.push_back(item);
  std::vector<llvm::Module*> modules;
  for (const Item* item : files)
    if (item->ptu->TheModule) modules.push_back(item->ptu->TheModule.get());
  bool threw = false;
  if (!modules.empty()) {
    merge_duplicate_abi_tables(modules);
    const unsigned batch = ++batch_serial;
    std::vector<std::string> initializers;
    std::vector<HookInstrumentation> instrumented;
    // Copies: the first module is consumed by the JIT before the last one is built.
    llvm::LLVMContext& context = modules.front()->getContext();
    const llvm::DataLayout layout = modules.front()->getDataLayout();
    const auto triple = modules.front()->getTargetTriple();
    const auto discard = [&] {
      for (const auto& added : instrumented) cpp_.hooks_.discard(added);
    };
    clang::PartialTranslationUnit* carrier = nullptr;
    std::size_t unit = 0;
    for (Item* item : files) {
      if (!item->ptu->TheModule) continue;
      llvm::Module& module = *item->ptu->TheModule;
      if (!carrier) carrier = item->ptu;
      reuse_native_rtti(cpp_.jit_, module);
      const auto names = detach_initializers(module, batch, unit++);
      initializers.insert(initializers.end(), names.begin(), names.end());
      instrumented.push_back(cpp_.hooks_.instrument(*item->ptu));
      GuardOutcome outcome;
      if (auto failure = guarded_execute(*cpp_.interp_, *item->ptu, &outcome)) {
        discard();
        error = llvm::toString(std::move(failure));
        if (error.size() > 300) error = error.substr(0, 300) + " ...";
        return false;
      }
    }
    if (!initializers.empty()) {
      carrier->TheModule = initializer_module(context, layout, triple, batch, initializers);
      GuardOutcome outcome;
      if (auto failure = guarded_execute(*cpp_.interp_, *carrier, &outcome)) {
        error = llvm::toString(std::move(failure));
        if (error.size() > 300) error = error.substr(0, 300) + " ...";
        // As for a single input (run_raw): a module an exception was thrown
        // through stays in the JIT, because removing it leaves the unwinder unable
        // to throw through the next module. The files are then added, with the
        // effects of the initializers that ran before the throw, and the error is
        // reported. Any other fault undoes the whole batch.
        if (outcome.kind != GuardOutcome::Kind::Exception &&
            outcome.kind != GuardOutcome::Kind::ForeignException) {
          discard();
          return false;
        }
        threw = true;
        execution_error_ = "a static initializer failed, so the batch stays added with the effects "
                           "of the initializers that ran before it: " + error;
      }
    }
    // A module is compiled when a symbol of it is first looked up, not now (a
    // file without initializers costs nothing here), so one that cannot be
    // linked fails when it is first used and takes only its own file with it.
  }
  finish_commit(files);
  return true;
}

void SourceBatch::finish_commit(const std::vector<Item*>& files) {
  auto& prepared = *cpp_.prepared_definitions_;
  for (auto* input : prepared.inputs) input->TheModule.reset();
  for (Item* item : files) {
    cpp_.sources_.push_back(item->path);
    item->committed = true;
  }
  open_ = false;
  cpp_.source_reload_->end_batch(true);
  release_file_local_names(compiler(), false);
  prepared.transaction->commit();
  cpp_.prepared_definitions_.reset();
  client_.reset();
  diagnostics_.reset();
  cpp_.preparing_definitions_ = previous_preparing_;
  forget_editor_state();
}

BlockAddReport SourceBatch::run(const std::vector<std::string>& operands) {
  BlockAddReport report;
  if (cpp_.prepared_definitions_) {
    report.ok = false;
    report.errors.push_back("definitions are pending");
    return report;
  }
  auto selection = select_block_sources(operands, options_, cpp_.database_.get());
  report.notes = std::move(selection.notes);
  report.errors = std::move(selection.errors);
  if (!report.errors.empty() && !options_.keep_going) {
    report.ok = false;
    return report;
  }
  std::vector<std::string> files;
  for (auto& file : selection.files) {
    if (std::find(cpp_.sources_.begin(), cpp_.sources_.end(), file) != cpp_.sources_.end())
      report.notes.push_back("already added: " + file);
    else
      files.push_back(std::move(file));
  }
  prepare_items(files);
  std::vector<Item*> live;
  for (auto& item : items_) live.push_back(&item);
  report.total = live.size();
  if (options_.dry_run) {
    report.plan = describe_plan(live);
    report.ok = report.errors.empty();
    return report;
  }
  if (live.empty()) {
    report.ok = report.errors.empty();
    return report;
  }

  bool rolled_back = false;
  std::string batch_error;
  if (!options_.no_probe) {
    // Trial passes until one drops no file: the files then reach this session
    // in the same order, with the same earlier files, as in the last trial.
    // (Dropping a file changes what the files after it can see, so a pass that
    // dropped files proves nothing about the survivors.)
    for (int round = 0;; ++round) {
      if (!probe(live)) {
        report.errors.push_back("trial pass failed: " + probe_error_);
        report.ok = false;
        return report;
      }
      probe_resolve(live);
      std::vector<Item*> survivors;
      for (Item* item : live)
        if (item->error.empty()) survivors.push_back(item);
      const bool dropped = survivors.size() != live.size();
      if (dropped && !options_.keep_going) survivors.clear();
      live = std::move(survivors);
      if (!dropped || live.empty() || round == 4) break;
    }
    parsed_ = 0;
    total_ = 0;
  }
  for (int attempt = 0; !live.empty(); ++attempt) {
    open();
    parse(live, false);
    if (!fatal_.empty()) {
      batch_error = fatal_;
      rollback();
      rolled_back = true;
      break;
    }
    resolve(live);
    const bool failed = std::any_of(live.begin(), live.end(),
                                    [](const Item* item) { return !item->error.empty(); });
    const bool unresolved = std::any_of(live.begin(), live.end(), [](const Item* item) {
      return item->ptu && !item->error.empty();
    });
    if (failed && !options_.keep_going) {
      rollback();
      rolled_back = true;
      break;
    }
    if (!unresolved) {
      std::string error;
      if (!commit(live, error)) {
        batch_error = "could not run the batch: " + error;
        rollback();
        rolled_back = true;
      } else if (!execution_error_.empty()) {
        batch_error = execution_error_;
      }
      break;
    }
    // Files that parsed cannot be dropped from the middle of the session, so
    // undo the batch and parse the files that can be resolved a second time.
    rollback();
    if (!fatal_.empty()) {
      batch_error = fatal_;
      rolled_back = true;
      break;
    }
    std::vector<Item*> survivors;
    for (Item* item : live)
      if (item->error.empty()) survivors.push_back(item);
    for (Item* item : survivors) item->ptu = nullptr;
    live = std::move(survivors);
    if (attempt == 2) {
      batch_error = "the set of loadable files did not settle after three passes";
      rolled_back = true;
      break;
    }
  }
  if (open_) rollback();
  for (const Item& item : items_) {
    if (item.committed) {
      report.added.push_back(item.path);
    } else if (!item.error.empty()) {
      report.failures.push_back({item.path, item.error});
    }
  }
  if (!batch_error.empty()) report.errors.push_back(batch_error);
  report.rolled_back = rolled_back || (!options_.keep_going && !report.failures.empty());
  report.ok = report.failures.empty() && report.errors.empty();
  return report;
}

void SourceBatch::abandon(BlockAddReport& report, const std::string& reason) {
  if (open_ && cpp_.prepared_definitions_) rollback();
  report.errors.push_back(reason);
  report.ok = false;
  report.rolled_back = true;
}

BlockAddReport CppInterpreter::add_source_block(const std::vector<std::string>& operands,
                                                const BlockAddOptions& options) {
  SourceBatch batch(*this, options);
  BlockAddReport report;
  // The command already runs in a guarded region, which would jump out of the
  // batch on Ctrl+C and leave it half open; catch the fault here instead.
  const GuardOutcome outcome =
      run_guarded(GuardScope::Execute, [&] { report = batch.run(operands); });
  if (outcome.faulted()) batch.abandon(report, outcome.message());
  return report;
}

}  // namespace example
