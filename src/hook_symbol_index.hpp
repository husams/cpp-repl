#pragma once

#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "llvm/ADT/StringRef.h"

namespace clang {
class ASTContext;
class FunctionDecl;
class TranslationUnitDecl;
}  // namespace clang

namespace example {

// Maps linker symbols to the session functions FunctionHooks may route through
// a slot. The index grows with the translation units the interpreter adds, so
// an input only pays for its own declarations rather than for the whole session.
class HookSymbolIndex {
 public:
  HookSymbolIndex();
  ~HookSymbolIndex();
  HookSymbolIndex(const HookSymbolIndex&) = delete;
  HookSymbolIndex& operator=(const HookSymbolIndex&) = delete;

  // Scan translation units added since the last call, and forget the ones an
  // undone input removed from the chain.
  void refresh(clang::ASTContext& context);

  // The newest declaration of this symbol that is still the current
  // definition, or nullptr when no hookable session function has that symbol.
  clang::FunctionDecl* find(llvm::StringRef symbol) const;

  // Number of symbols and of translation units scanned (for tests).
  std::size_t symbols() const;
  std::size_t translation_units() const;

 private:
  struct Scanned;
  std::vector<Scanned> scanned_;
  std::unordered_set<const clang::TranslationUnitDecl*> known_;
  std::unordered_map<std::string, std::vector<clang::FunctionDecl*>> by_symbol_;
};

}  // namespace example
