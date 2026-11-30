#pragma once

#include <memory>
#include <string>
#include <vector>

namespace clang {
class CompilerInstance;
}

namespace example {
class SourceReload {
public:
  explicit SourceReload(clang::CompilerInstance &compiler);
  ~SourceReload();
  bool begin(const std::string &root, bool reload, std::string &error);
  void finish(bool committed);
  // Block add: several roots share one rollback scope. Macro changes are
  // journaled instead of snapshotted, so a root that fails to parse is undone
  // alone (end_root(false)) while the roots before it stay pending, and
  // end_batch(false) undoes them all. end_root(true) also drops the macros the
  // root itself defined, so the next file does not see them.
  void begin_batch();
  void end_root(bool committed);
  void end_batch(bool committed);
  std::vector<std::string> changed_sources() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace example
