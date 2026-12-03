#include "source_reload.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>

#include "definition_shadowing.hpp"
#include "file_stamp.hpp"
#include "clang/AST/ASTContext.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Lex/HeaderSearch.h"
#include "clang/Lex/MacroInfo.h"
#include "clang/Lex/PPCallbacks.h"
#include "clang/Lex/Preprocessor.h"
#include "llvm/Support/MemoryBuffer.h"

namespace example {
struct SourceReload::Impl {
  using Files = std::map<std::string, std::string>;
  clang::CompilerInstance &compiler;
  std::map<std::string, Files> sources;
  std::map<std::string, Files> failed_sources;
  std::map<std::string, Files> failed_skipped_sources;
  std::string root;
  Files pending;
  Files skipped;
  // FileID generations keep the include graph corresponding to each parse.
  std::map<clang::FileID, std::set<std::string>> includes;
  std::map<std::string, clang::FileID> loaded_files;
  std::map<std::string, std::optional<clang::FileID>> loaded_backups;
  // A tracked file whose stat() stamp equals the one seen when its contents
  // last matched the recorded text is not read again. Per source root, because
  // each root records its own copy of a shared header's text.
  struct Verified {
    FileStamp stamp;
    bool settled;
  };
  std::unordered_map<std::string, std::unordered_map<std::string, Verified>> verified;
  std::set<std::string> unreadable;
  std::set<std::string> hidden_files;
  std::vector<std::string> refreshing;
  // Macro tokens and old AST nodes retain pointers into earlier source text.
  // Keep every generation alive, and lend non-owning views to SourceManager.
  std::vector<std::unique_ptr<llvm::MemoryBuffer>> buffers;
  std::set<std::string> prepared_files;
  struct Backup {
    clang::FileEntryRef file;
    llvm::MemoryBufferRef contents;
    clang::HeaderFileInfo header;
    bool included;
  };
  std::vector<Backup> backups;
  std::map<clang::IdentifierInfo *, clang::MacroInfo *> macros;
  std::map<clang::IdentifierInfo *, const clang::MacroDirective *> refresh_undefs;
  bool modified = false;
  bool reloading = false;
  // Block add. `journal` records every macro change of the batch.
  struct MacroChange {
    clang::IdentifierInfo *identifier;
    clang::MacroInfo *previous;
    std::string file;
  };
  struct Checkpoint {
    std::size_t backups = 0;
    std::size_t journal = 0;
  };
  bool batch = false;
  // Roots added by a batch. Their file-local names are hidden from every other
  // source file, also when one of them is reloaded, so reloading two of them
  // does not make them collide.
  std::set<std::string> isolated;
  Checkpoint mark;
  std::vector<MacroChange> journal;
  std::map<std::string, std::pair<Files, Files>> batch_roots;

  std::string spelling_file(clang::SourceLocation location) {
    auto &manager = compiler.getSourceManager();
    return manager.getFilename(manager.getExpansionLoc(location)).str();
  }

  void restore(const Backup &backup) {
    auto &manager = compiler.getSourceManager();
    auto &pp = compiler.getPreprocessor();
    manager.overrideFileContents(backup.file, backup.contents);
    const auto id = manager.translateFile(backup.file);
    if (id.isValid())
      manager.getSLocEntry(id).getFile().getContentCache().SourceLineCache = {};
    pp.getHeaderSearchInfo().getFileInfo(backup.file) = backup.header;
    if (backup.included)
      pp.getIncludedFiles().insert(backup.file);
    else
      pp.getIncludedFiles().erase(backup.file);
  }

  void revert(const MacroChange &change) {
    auto &pp = compiler.getPreprocessor();
    if (change.previous) {
      if (pp.getMacroInfo(change.identifier) != change.previous)
        pp.appendDefMacroDirective(change.identifier, change.previous);
    } else if (pp.getMacroInfo(change.identifier)) {
      undefine(change.identifier);
    }
  }

  // Undo the backups and macro changes made since `to`, newest first.
  void rollback(const Checkpoint &to) {
    while (journal.size() > to.journal) {
      revert(journal.back());
      journal.pop_back();
    }
    while (backups.size() > to.backups) {
      restore(backups.back());
      backups.pop_back();
    }
  }

  explicit Impl(clang::CompilerInstance &compiler) : compiler(compiler) {}

  void install(clang::FileEntryRef file,
               std::unique_ptr<llvm::MemoryBuffer> buffer) {
    auto &manager = compiler.getSourceManager();
    manager.overrideFileContents(file, buffer->getMemBufferRef());
    const auto id = manager.translateFile(file);
    if (id.isValid())
      manager.getSLocEntry(id).getFile().getContentCache().SourceLineCache = {};
    buffers.push_back(std::move(buffer));
    prepared_files.insert(file.getName().str());
  }

  void record(clang::FileID file_id, bool skipped_file = false) {
    if (file_id.isInvalid())
      return;
    auto &manager = compiler.getSourceManager();
    auto location = manager.getLocForStartOfFile(file_id);
    if (manager.isInSystemHeader(location))
      return;
    auto file = manager.getFileEntryRefForID(file_id);
    if (!file || file->getName().starts_with("input_line_") ||
        file->getName().starts_with("<"))
      return;
    const auto path = file->getName().str();
    if (!skipped_file) {
      if (!root.empty() && !loaded_backups.count(path)) {
        auto previous = loaded_files.find(path);
        loaded_backups[path] = previous == loaded_files.end()
            ? std::optional<clang::FileID>() : previous->second;
      }
      loaded_files[path] = file_id;
      if (reloading && hidden_files.insert(path).second)
        hide_source_definitions(compiler, {path});
    }
    if (root.empty())
      return;
    auto &files = skipped_file ? skipped : pending;
    files[path] = manager.getBufferData(file_id).str();
  }

  // A file can be reached under several spellings: a relative include typed at
  // the prompt and the absolute path a source file finds for the same header.
  // Entries are keyed by the spelling used when the file was first loaded.
  std::map<std::string, clang::FileID>::iterator find_loaded(const std::string &path) {
    auto found = loaded_files.find(path);
    if (found != loaded_files.end())
      return found;
    auto file = compiler.getFileManager().getOptionalFileRef(path);
    if (!file)
      return loaded_files.end();
    auto &manager = compiler.getSourceManager();
    return std::find_if(loaded_files.begin(), loaded_files.end(),
                        [&](const auto &entry) {
                          auto other = manager.getFileEntryRefForID(entry.second);
                          return other &&
                                 &other->getFileEntry() == &file->getFileEntry();
                        });
  }

  void record_skipped(const std::string &path, std::set<std::string> &visited) {
    if (root.empty())
      return;
    auto loaded = find_loaded(path);
    if (loaded == loaded_files.end())
      return;
    if (!visited.insert(loaded->first).second)
      return;
    record(loaded->second, true);
    for (const auto &child : includes[loaded->second])
      record_skipped(child, visited);
  }

  void undefine(clang::IdentifierInfo *identifier) {
    auto &pp = compiler.getPreprocessor();
    // Macro directives have the preprocessor allocator's lifetime.
    auto *memory =
        pp.getPreprocessorAllocator().Allocate<clang::UndefMacroDirective>();
    auto *directive = new (memory) clang::UndefMacroDirective({});
    pp.appendMacroDirective(identifier, directive);
  }

  std::map<clang::IdentifierInfo *, clang::MacroInfo *>
  active_macros(bool files_only = false) {
    std::map<clang::IdentifierInfo *, clang::MacroInfo *> found;
    auto &pp = compiler.getPreprocessor();
    auto &manager = compiler.getSourceManager();
    for (const auto &entry : pp.macros(false)) {
      auto *identifier = pp.getIdentifierInfo(entry.first->getName());
      auto *macro = pp.getMacroInfo(identifier);
      if (!macro)
        continue;
      // The file name is only needed to select macros of refreshed files.
      if (files_only) {
        const auto filename = manager.getFilename(macro->getDefinitionLoc());
        if (std::none_of(refreshing.begin(), refreshing.end(),
                         [&](const std::string &file) { return filename == file; }))
          continue;
      }
      found.emplace(identifier, macro);
    }
    return found;
  }

  class Callbacks : public clang::PPCallbacks {
    Impl &state;

  public:
    explicit Callbacks(Impl &state) : state(state) {}
    void InclusionDirective(clang::SourceLocation location, const clang::Token &,
                            llvm::StringRef, bool, clang::CharSourceRange,
                            clang::OptionalFileEntryRef file, llvm::StringRef,
                            llvm::StringRef, const clang::Module *, bool,
                            clang::SrcMgr::CharacteristicKind kind) override {
      if (!file || clang::SrcMgr::isSystem(kind))
        return;
      auto &manager = state.compiler.getSourceManager();
      state.includes[manager.getFileID(location)].insert(file->getName().str());
      if (state.unreadable.count(file->getName().str())) {
        auto &diagnostics = state.compiler.getDiagnostics();
        diagnostics.Report(location, diagnostics.getCustomDiagID(
            clang::DiagnosticsEngine::Error, "cannot reread source dependency: %0"))
            << file->getName();
        return;
      }
      const bool previously_loaded = manager.translateFile(*file).isValid();
      if (!state.prepared_files.count(file->getName().str())) {
        auto buffer = llvm::MemoryBuffer::getFile(file->getName());
        if (buffer)
          state.install(*file, std::move(*buffer));
      }
      if (state.root.empty())
        return;
      if (std::none_of(
              state.backups.begin(), state.backups.end(),
              [&](const auto &backup) { return backup.file == *file; })) {
        auto &pp = state.compiler.getPreprocessor();
        auto header = pp.getHeaderSearchInfo().getFileInfo(*file);
        // InclusionDirective follows markIncluded, but precedes the file's
        // lexer.
        if (!previously_loaded)
          header.IsLocallyIncluded = false;
        state.backups.push_back(
            {*file, manager.getMemoryBufferForFileOrFake(*file), header,
             previously_loaded && pp.alreadyIncluded(*file)});
      }
      if (state.reloading &&
          std::find(state.refreshing.begin(), state.refreshing.end(),
                    file->getName()) == state.refreshing.end()) {
        state.refreshing.push_back(file->getName().str());
        version_source_files(state.compiler, state.refreshing);
      }
    }
    void MacroDefined(const clang::Token &name,
                      const clang::MacroDirective *directive) override {
      if (!state.batch)
        return;
      const auto *previous = directive->getPrevious();
      state.journal.push_back(
          {name.getIdentifierInfo(),
           previous ? const_cast<clang::MacroInfo *>(previous->getMacroInfo())
                    : nullptr,
           state.spelling_file(directive->getLocation())});
    }
    void MacroUndefined(const clang::Token &name,
                        const clang::MacroDefinition &definition,
                        const clang::MacroDirective *undef) override {
      if (!state.batch)
        return;
      state.journal.push_back(
          {name.getIdentifierInfo(),
           const_cast<clang::MacroInfo *>(definition.getMacroInfo()),
           state.spelling_file(undef ? undef->getLocation()
                                     : name.getLocation())});
    }
    void FileChanged(clang::SourceLocation location, FileChangeReason reason,
                     clang::SrcMgr::CharacteristicKind,
                     clang::FileID) override {
      if (reason == EnterFile)
        state.record(state.compiler.getSourceManager().getFileID(location));
    }
    void FileSkipped(const clang::FileEntryRef &file, const clang::Token &,
                     clang::SrcMgr::CharacteristicKind) override {
      std::set<std::string> visited;
      state.record_skipped(file.getName().str(), visited);
    }
  };
};

SourceReload::SourceReload(clang::CompilerInstance &compiler)
    : impl_(std::make_unique<Impl>(compiler)) {
  // Startup -include inputs may have been parsed before these callbacks exist.
  auto &manager = compiler.getSourceManager();
  for (auto file = manager.fileinfo_begin(); file != manager.fileinfo_end(); ++file)
    impl_->record(manager.translateFile(file->first));
  for (const auto &[path, file] : impl_->loaded_files) {
    auto location = manager.getIncludeLoc(file);
    if (location.isValid())
      impl_->includes[manager.getFileID(location)].insert(path);
  }
  compiler.getPreprocessor().addPPCallbacks(
      std::make_unique<Impl::Callbacks>(*impl_));
}
SourceReload::~SourceReload() = default;

bool SourceReload::begin(const std::string &root, bool reload,
                         std::string &error) {
  auto &state = *impl_;
  state.root = root;
  state.pending.clear();
  state.skipped.clear();
  if (root.empty())
    return true;
  suspend_file_local_names(state.compiler);
  if (state.batch)
    state.mark = {state.backups.size(), state.journal.size()};
  else
    state.macros = state.active_macros();
  state.modified = true;
  const auto &previous_sources = reload ? state.sources : state.failed_sources;
  auto previous = previous_sources.find(root);
  if (previous == previous_sources.end() && !reload)
    return true;
  if (previous == previous_sources.end()) {
    error = "source has not been added: " + root;
    return false;
  }
  state.reloading = true;
  auto &compiler = state.compiler;
  auto &manager = compiler.getSourceManager();
  auto &pp = compiler.getPreprocessor();
  std::vector<
      std::pair<clang::FileEntryRef, std::unique_ptr<llvm::MemoryBuffer>>>
      fresh;
  // Validate all dependencies before changing either lookup or preprocessing.
  const auto prepare = [&](const std::string &path,
                           const std::string *unchanged = nullptr) {
    auto buffer = llvm::MemoryBuffer::getFile(path);
    if (buffer && unchanged && (*buffer)->getBuffer() == *unchanged)
      return true;
    auto file = compiler.getFileManager().getFileRef(path);
    if (!file || !buffer) {
      if (!file)
        llvm::consumeError(file.takeError());
      if (path == root) {
        error = "cannot reread source dependency: " + path;
        return false;
      }
      state.unreadable.insert(path);
      return true; // Diagnose only if the new source still includes this file.
    }
    state.refreshing.push_back(path);
    state.backups.push_back({*file, manager.getMemoryBufferForFileOrFake(*file),
                             pp.getHeaderSearchInfo().getFileInfo(*file),
                             pp.alreadyIncluded(*file)});
    fresh.emplace_back(*file, std::move(*buffer));
    return true;
  };
  for (const auto &[path, contents] : previous->second)
    if (!prepare(path))
      return false;
  if (!reload) {
    if (auto skipped = state.failed_skipped_sources.find(root);
        skipped != state.failed_skipped_sources.end()) {
      std::set<std::string> changed;
      for (const auto &[path, contents] : skipped->second) {
        auto buffer = llvm::MemoryBuffer::getFile(path);
        if (!buffer) {
          state.unreadable.insert(path);
          changed.insert(path); // Reopen ancestors to diagnose a still-needed leaf.
        } else if ((*buffer)->getBuffer() != contents)
          changed.insert(path);
      }
      // Reopen unchanged ancestors too, so a changed leaf is actually reached.
      std::map<std::string, std::vector<std::string>> parents;
      for (const auto &[path, contents] : skipped->second) {
        auto loaded = state.loaded_files.find(path);
        if (loaded != state.loaded_files.end())
          for (const auto &child : state.includes[loaded->second])
            parents[child].push_back(path);
      }
      std::vector<std::string> work(changed.begin(), changed.end());
      for (std::size_t i = 0; i != work.size(); ++i)
        for (const auto &parent : parents[work[i]])
          if (changed.insert(parent).second)
            work.push_back(parent);
      for (const auto &path : changed)
        if (!previous->second.count(path) && !prepare(path))
          return false;
    }
  }
  for (auto entry : state.active_macros(true)) {
    state.undefine(entry.first);
    state.refresh_undefs[entry.first] = pp.getLocalMacroDirective(entry.first);
  }
  for (auto &entry : fresh) {
    auto &header = pp.getHeaderSearchInfo().getFileInfo(entry.first);
    header.isPragmaOnce = false;
    header.isImport = false;
    pp.getHeaderSearchInfo().SetFileControllingMacro(entry.first, nullptr);
    pp.getIncludedFiles().erase(entry.first);
    state.install(entry.first, std::move(entry.second));
  }
  // Hide definitions only when FileChanged confirms the file was entered.
  version_source_files(compiler, state.refreshing);
  return true;
}

void SourceReload::finish(bool committed) {
  auto &state = *impl_;
  auto &compiler = state.compiler;
  auto &pp = compiler.getPreprocessor();
  if (!committed && state.modified) {
    for (auto entry : state.active_macros()) {
      auto previous = state.macros.find(entry.first);
      if (previous == state.macros.end() || previous->second != entry.second)
        state.undefine(entry.first);
    }
    for (auto entry : state.macros)
      if (pp.getMacroInfo(entry.first) != entry.second)
        pp.appendDefMacroDirective(entry.first, entry.second);
  }
  std::set<std::string> unused;
  for (auto &backup : state.backups) {
    const auto path = backup.file.getName().str();
    if (!committed || !state.pending.count(path)) {
      unused.insert(path);
      auto &manager = compiler.getSourceManager();
      manager.overrideFileContents(backup.file, backup.contents);
      const auto id = manager.translateFile(backup.file);
      if (id.isValid())
        manager.getSLocEntry(id).getFile().getContentCache().SourceLineCache =
            {};
      pp.getHeaderSearchInfo().getFileInfo(backup.file) = backup.header;
      if (backup.included)
        pp.getIncludedFiles().insert(backup.file);
      else
        pp.getIncludedFiles().erase(backup.file);
    }
  }
  if (!committed) {
    for (const auto &[path, previous] : state.loaded_backups) {
      if (previous)
        state.loaded_files[path] = *previous;
      else
        state.loaded_files.erase(path);
    }
  } else {
    // Undo only our own macro suspensions for files never re-entered. Preserve
    // deliberate macro edits made by the successfully committed source.
    for (const auto &[identifier, directive] : state.refresh_undefs)
      if (pp.getLocalMacroDirective(identifier) == directive) {
        auto *macro = state.macros.at(identifier);
        if (unused.count(compiler.getSourceManager().getFilename(macro->getDefinitionLoc()).str()))
          pp.appendDefMacroDirective(identifier, macro);
      }
  }
  if (!state.root.empty()) {
    if (committed) {
      // Successful sources still track shared headers for change detection.
      // On failed-source retry, unchanged skipped headers keep their earlier
      // committed declarations; edited skipped headers must be refreshed.
      state.pending.insert(state.skipped.begin(), state.skipped.end());
      state.sources[state.root] = state.pending;
      state.verified.erase(state.root);
      state.failed_sources.erase(state.root);
      state.failed_skipped_sources.erase(state.root);
    } else if (!state.pending.empty()) {
      state.failed_sources[state.root] = state.pending;
      state.failed_skipped_sources[state.root] = state.skipped;
    }
  }
  if (committed && state.reloading && state.isolated.count(state.root)) {
    forget_file_local_names(compiler, state.root);
    hide_file_local_names(compiler, *compiler.getASTContext().getTranslationUnitDecl(),
                          state.root);
    expose_file_local_names(compiler);
  }
  // A batch keeps the names of earlier batches hidden until it ends.
  if (!state.batch)
    resume_file_local_names(compiler);
  version_source_files(compiler, {});
  state.root.clear();
  state.pending.clear();
  state.skipped.clear();
  state.refreshing.clear();
  state.macros.clear();
  state.backups.clear();
  state.loaded_backups.clear();
  state.unreadable.clear();
  state.hidden_files.clear();
  state.refresh_undefs.clear();
  state.modified = false;
  state.reloading = false;
}

void SourceReload::begin_batch() {
  auto &state = *impl_;
  state.batch = true;
  suspend_file_local_names(state.compiler);
  state.batch_roots.clear();
  state.journal.clear();
  state.root.clear();
  state.pending.clear();
  state.skipped.clear();
  state.mark = {};
  state.modified = true;
}

void SourceReload::end_root(bool committed) {
  auto &state = *impl_;
  if (!state.batch || state.root.empty())
    return;
  if (committed) {
    // The root's own #define and #undef stay with the root.
    for (std::size_t i = state.journal.size(); i-- > state.mark.journal;)
      if (state.journal[i].file == state.root)
        state.revert(state.journal[i]);
    state.batch_roots[state.root] = {std::move(state.pending),
                                     std::move(state.skipped)};
  } else {
    state.rollback(state.mark);
    if (!state.pending.empty()) {
      state.failed_sources[state.root] = state.pending;
      state.failed_skipped_sources[state.root] = state.skipped;
    }
  }
  state.mark = {state.backups.size(), state.journal.size()};
  state.root.clear();
  state.pending.clear();
  state.skipped.clear();
  state.refreshing.clear();
  state.unreadable.clear();
}

void SourceReload::end_batch(bool committed) {
  auto &state = *impl_;
  if (!state.batch)
    return;
  end_root(false);  // a root still open did not finish
  state.batch = false;
  auto roots = std::move(state.batch_roots);
  state.batch_roots.clear();
  std::set<std::string> recorded;
  for (const auto &[root, files] : roots) {
    for (const auto &entry : files.first)
      recorded.insert(entry.first);
    for (const auto &entry : files.second)
      recorded.insert(entry.first);
  }
  if (!committed) {
    state.rollback({});
    for (const auto &[path, previous] : state.loaded_backups) {
      if (previous)
        state.loaded_files[path] = *previous;
      else
        state.loaded_files.erase(path);
    }
    for (auto &[root, files] : roots)
      if (!files.first.empty()) {
        state.failed_sources[root] = std::move(files.first);
        state.failed_skipped_sources[root] = std::move(files.second);
      }
  } else {
    // Files that were included but not entered keep their earlier state.
    for (auto backup = state.backups.rbegin(); backup != state.backups.rend();
         ++backup)
      if (!recorded.count(backup->file.getName().str()))
        state.restore(*backup);
    for (auto &[root, files] : roots) {
      files.first.insert(files.second.begin(), files.second.end());
      state.sources[root] = std::move(files.first);
      state.verified.erase(root);
      state.failed_sources.erase(root);
      state.failed_skipped_sources.erase(root);
      state.isolated.insert(root);
    }
  }
  version_source_files(state.compiler, {});
  resume_file_local_names(state.compiler);
  state.backups.clear();
  state.loaded_backups.clear();
  state.journal.clear();
  state.mark = {};
  state.root.clear();
  state.modified = false;
}

std::vector<std::string> SourceReload::changed_sources() const {
  std::vector<std::string> result;
  // Time before any stat, so a file that changed just before this check is
  // never trusted by its stamp alone (see stamp_settled).
  const auto checked_at = std::chrono::system_clock::now();
  std::unordered_map<std::string, std::optional<FileStamp>> stamps;
  stamps.reserve(impl_->sources.size() * 2);
  const auto stamp_of = [&](const std::string &path) -> const std::optional<FileStamp> & {
    auto found = stamps.find(path);
    if (found == stamps.end())
      found = stamps.emplace(path, stat_file(path)).first;
    return found->second;
  };
  for (const auto &[root, files] : impl_->sources) {
    auto &known = impl_->verified[root];
    for (const auto &[path, contents] : files) {
      const auto &stamp = stamp_of(path);
      const auto trusted = known.find(path);
      if (stamp && trusted != known.end() && trusted->second.settled &&
          trusted->second.stamp == *stamp)
        continue;
      auto current = llvm::MemoryBuffer::getFile(path);
      if (!current || (*current)->getBuffer() != contents) {
        result.push_back(root);
        known.erase(path);
        break;
      }
      if (stamp)
        known[path] = {*stamp, stamp_settled(*stamp, checked_at)};
    }
  }
  return result;
}
} // namespace example
