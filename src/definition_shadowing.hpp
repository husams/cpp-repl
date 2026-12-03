#pragma once

#include <string>
#include <vector>

namespace clang {
class CompilerInstance;
class NamedDecl;
class TranslationUnitDecl;
} // namespace clang

namespace example {
void enable_definition_shadowing(clang::CompilerInstance &compiler);
void capture_semicolon_expressions(clang::CompilerInstance& compiler, bool capture);
std::string unversioned_name(std::string name);
bool is_current_definition(const clang::NamedDecl &declaration);
void version_source_files(clang::CompilerInstance &compiler,
                          const std::vector<std::string> &files);
void hide_source_definitions(clang::CompilerInstance &compiler,
                             const std::vector<std::string> &files);

// Block add. After each file of a batch is parsed, hide the declarations that
// have no external linkage and were written in that file, so the next file can
// declare the same names. When the batch is rolled back they are made visible
// again first (restore), so that undoing the inputs finds every declaration
// where Clang expects it. When it commits (expose), the prompt may use what the
// files declared; what they imported (`using namespace`, using-declarations,
// namespace aliases) stays hidden.
void hide_file_local_names(clang::CompilerInstance &compiler,
                           clang::TranslationUnitDecl &unit,
                           const std::string &file);
void restore_file_local_names(clang::CompilerInstance &compiler);
void expose_file_local_names(clang::CompilerInstance &compiler);
// The exposed names belong to their files: they are hidden while any source
// file is parsed (suspend) and visible again afterwards (resume). A reloaded
// file's earlier names are dropped (forget) while they are suspended.
void suspend_file_local_names(clang::CompilerInstance &compiler);
void resume_file_local_names(clang::CompilerInstance &compiler);
void forget_file_local_names(clang::CompilerInstance &compiler, const std::string &file);

// Staged definitions complete existing declarations and must retain their
// original linker identities, rather than creating prompt redefinition versions.
class DefinitionIdentityScope {
public:
  explicit DefinitionIdentityScope(clang::CompilerInstance& compiler);
  ~DefinitionIdentityScope();
  DefinitionIdentityScope(const DefinitionIdentityScope&) = delete;
  DefinitionIdentityScope& operator=(const DefinitionIdentityScope&) = delete;

private:
  clang::CompilerInstance& compiler_;
  bool previous_ = false;
};

// A rejected input must put every shadowed declaration back into lookup.
class DefinitionTransaction {
public:
  explicit DefinitionTransaction(clang::CompilerInstance &compiler);
  ~DefinitionTransaction();
  void commit();
  DefinitionTransaction(const DefinitionTransaction &) = delete;
  DefinitionTransaction &operator=(const DefinitionTransaction &) = delete;

private:
  clang::CompilerInstance &compiler_;
  bool committed_ = false;
};
} // namespace example
