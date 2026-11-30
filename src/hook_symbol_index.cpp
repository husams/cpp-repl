#include "hook_symbol_index.hpp"

#include <algorithm>
#include <utility>

#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Mangle.h"
#include "clang/Basic/SourceManager.h"
#include "definition_shadowing.hpp"
#include "llvm/Support/raw_ostream.h"

namespace example {
namespace {

// Same walk as FunctionHooks' own collector, without the is_current_definition
// filter: whether a declaration is current is decided when it is looked up,
// because a later redefinition can hide a declaration that was scanned earlier.
void collect(clang::DeclContext& context, std::vector<clang::FunctionDecl*>& out,
             const clang::SourceManager& sources) {
  for (clang::Decl* decl : context.decls()) {
    if (sources.isInSystemHeader(decl->getLocation())) continue;
    if (auto* function = llvm::dyn_cast<clang::FunctionDecl>(decl)) {
      if (!function->isImplicit() && !llvm::isa<clang::CXXConstructorDecl>(function) &&
          !llvm::isa<clang::CXXDestructorDecl>(function) &&
          function->getNameAsString().rfind("__cpp_repl_", 0) != 0)
        out.push_back(function);
    } else if (auto* space = llvm::dyn_cast<clang::NamespaceDecl>(decl)) {
      collect(*space, out, sources);
    } else if (auto* record = llvm::dyn_cast<clang::CXXRecordDecl>(decl)) {
      if (record->isCompleteDefinition()) collect(*record, out, sources);
    } else if (auto* linkage = llvm::dyn_cast<clang::LinkageSpecDecl>(decl)) {
      collect(*linkage, out, sources);
    }
  }
}

// Each name gets its own mangling context, as FunctionHooks' symbol_name does;
// a shared one numbers unnamed types differently.
std::string mangled(clang::ASTContext& context, const clang::FunctionDecl& decl) {
  std::unique_ptr<clang::MangleContext> mangler(context.createMangleContext());
  if (!mangler->shouldMangleDeclName(&decl)) return decl.getNameAsString();
  std::string name;
  llvm::raw_string_ostream out(name);
  mangler->mangleName(clang::GlobalDecl(&decl), out);
  return name;
}

}  // namespace

struct HookSymbolIndex::Scanned {
  const clang::TranslationUnitDecl* unit;
  std::vector<std::pair<std::string, clang::FunctionDecl*>> entries;
};

HookSymbolIndex::HookSymbolIndex() = default;
HookSymbolIndex::~HookSymbolIndex() = default;

void HookSymbolIndex::refresh(clang::ASTContext& context) {
  // Newest first, up to the newest unit that was already scanned.
  std::vector<clang::TranslationUnitDecl*> added;
  const clang::TranslationUnitDecl* anchor = nullptr;
  for (auto* unit = context.getTranslationUnitDecl(); unit; unit = unit->getPreviousDecl()) {
    if (known_.count(unit)) {
      anchor = unit;
      break;
    }
    added.push_back(unit);
  }
  // Units scanned after the anchor were undone: their declarations are gone.
  while (!scanned_.empty() && scanned_.back().unit != anchor) {
    for (const auto& [symbol, decl] : scanned_.back().entries) {
      auto found = by_symbol_.find(symbol);
      if (found == by_symbol_.end()) continue;
      auto& list = found->second;
      list.erase(std::remove(list.begin(), list.end(), decl), list.end());
      if (list.empty()) by_symbol_.erase(found);
    }
    known_.erase(scanned_.back().unit);
    scanned_.pop_back();
  }
  for (auto unit = added.rbegin(); unit != added.rend(); ++unit) {
    Scanned scanned{*unit, {}};
    std::vector<clang::FunctionDecl*> functions;
    collect(**unit, functions, context.getSourceManager());
    for (auto* decl : functions) {
      if (decl->isVariadic() || decl->isTemplated() || decl->isConstexpr()) continue;
      auto symbol = mangled(context, *decl);
      by_symbol_[symbol].push_back(decl);
      scanned.entries.emplace_back(std::move(symbol), decl);
    }
    known_.insert(scanned.unit);
    scanned_.push_back(std::move(scanned));
  }
}

clang::FunctionDecl* HookSymbolIndex::find(llvm::StringRef symbol) const {
  const auto found = by_symbol_.find(symbol.str());
  if (found == by_symbol_.end()) return nullptr;
  for (auto it = found->second.rbegin(); it != found->second.rend(); ++it)
    if (is_current_definition(**it)) return *it;
  return nullptr;
}

std::size_t HookSymbolIndex::symbols() const { return by_symbol_.size(); }
std::size_t HookSymbolIndex::translation_units() const { return scanned_.size(); }

}  // namespace example
