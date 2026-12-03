#include "internal_variables.hpp"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/ExternalASTSource.h"
#include "clang/AST/GlobalDecl.h"
#include "clang/AST/Mangle.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Interpreter/PartialTranslationUnit.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"

namespace example {
namespace {

class InternalVariables;
std::mutex sources_mutex;
std::map<const clang::ASTContext*, InternalVariables*> sources;

// The variables Clang emits anew in every module that uses them.
bool emitted_per_module(const clang::VarDecl& variable) {
  if (variable.getKind() != clang::Decl::Var || variable.isInvalidDecl() ||
      !variable.getIdentifier() || !variable.isFileVarDecl() || !variable.hasGlobalStorage() ||
      variable.getTLSKind() != clang::VarDecl::TLS_None)
    return false;
  const clang::QualType type = variable.getType();
  if (type.isNull() || type->isDependentType() || variable.getDescribedVarTemplate() ||
      variable.getDeclContext()->isDependentContext())
    return false;
  if (variable.isExternallyVisible()) return false;
  // Clang's incremental mode already emits a constant once for the session.
  return !type.isConstQualified() || type.isVolatileQualified() || variable.isInline();
}

// Clang asks its external source whether a definition lives elsewhere before
// it decides how to emit a declaration; nothing else is answered here.
class InternalVariables : public clang::ExternalASTSource {
  struct Pending {
    const clang::VarDecl* variable;
    const clang::TranslationUnitDecl* input;
    std::string symbol;
  };

  clang::ASTContext& context_;
  std::function<bool(llvm::StringRef)> defined_;
  std::unique_ptr<clang::MangleContext> mangler_;
  // Defined once for the session: later modules only declare these.
  llvm::DenseSet<const clang::VarDecl*> shared_;
  // The declarations Clang asked about since the last export. Every variable
  // a module defines is among them.
  llvm::SmallPtrSet<const clang::VarDecl*, 16> asked_;
  // Names a module already defines for the JIT, kept inputs and pending ones.
  std::set<std::string> symbols_;
  std::vector<Pending> pending_;

  // A definition typed at the prompt is moved into a version namespace after
  // it is declared, so a name is only final once the input is parsed.
  std::string symbol(const clang::VarDecl* variable) const {
    std::string name;
    llvm::raw_string_ostream out(name);
    if (mangler_->shouldMangleDeclName(variable))
      mangler_->mangleName(clang::GlobalDecl(variable), out);
    else
      out << variable->getName();
    return name;
  }

 public:
  InternalVariables(clang::ASTContext& context, std::function<bool(llvm::StringRef)> defined)
      : context_(context), defined_(std::move(defined)),
        mangler_(context.createMangleContext()) {
    std::lock_guard<std::mutex> lock(sources_mutex);
    sources[&context_] = this;
  }
  ~InternalVariables() override {
    std::lock_guard<std::mutex> lock(sources_mutex);
    sources.erase(&context_);
  }

  ExtKind hasExternalDefinitions(const clang::Decl* declaration) override {
    const auto* variable = llvm::dyn_cast_or_null<clang::VarDecl>(declaration);
    if (!variable || !emitted_per_module(*variable)) return EK_ReplyHazy;
    variable = variable->getCanonicalDecl();
    if (shared_.count(variable)) return EK_Always;
    asked_.insert(variable);
    return EK_ReplyHazy;
  }

  void export_definitions(clang::PartialTranslationUnit& input) {
    const auto asked = std::move(asked_);
    asked_.clear();
    if (!input.TheModule || asked.empty()) return;
    std::map<std::string, llvm::SmallVector<const clang::VarDecl*, 1>> named;
    for (const clang::VarDecl* variable : asked) named[symbol(variable)].push_back(variable);
    for (llvm::GlobalVariable& global : input.TheModule->globals()) {
      if (!global.hasInternalLinkage() || global.isDeclaration() || !global.hasName()) continue;
      const std::string name = global.getName().str();
      const auto found = named.find(name);
      if (found == named.end() || found->second.size() != 1 || symbols_.count(name)) continue;
      global.setLinkage(llvm::GlobalValue::ExternalLinkage);
      symbols_.insert(name);
      pending_.push_back({found->second.front(), input.TUPart, name});
    }
  }

  // An undone input takes its module, and the definitions in it, with it.
  void discard(const clang::TranslationUnitDecl* input) {
    llvm::erase_if(pending_, [&](const Pending& entry) {
      if (entry.input != input) return false;
      symbols_.erase(entry.symbol);
      return true;
    });
  }

  // Only a definition the JIT really has may be referred to from now on: a
  // variable declared shared without one could never be used again.
  void commit() {
    for (const Pending& entry : pending_) {
      if (defined_(entry.symbol))
        shared_.insert(entry.variable);
      else
        symbols_.erase(entry.symbol);
    }
    pending_.clear();
  }
};

InternalVariables* find(clang::CompilerInstance& compiler) {
  if (!compiler.hasASTContext()) return nullptr;
  std::lock_guard<std::mutex> lock(sources_mutex);
  const auto found = sources.find(&compiler.getASTContext());
  return found == sources.end() ? nullptr : found->second;
}

}  // namespace

void share_internal_variables(clang::CompilerInstance& compiler,
                              std::function<bool(llvm::StringRef)> defined) {
  clang::ASTContext& context = compiler.getASTContext();
  // A precompiled header or module reader already answers for the context.
  if (context.getExternalSource()) return;
  context.setExternalSource(
      llvm::makeIntrusiveRefCnt<InternalVariables>(context, std::move(defined)));
}

void export_internal_variables(clang::CompilerInstance& compiler,
                               clang::PartialTranslationUnit& input) {
  if (auto* source = find(compiler)) source->export_definitions(input);
}

void discard_internal_variables(clang::CompilerInstance& compiler,
                                const clang::TranslationUnitDecl* input) {
  if (auto* source = find(compiler)) source->discard(input);
}

void commit_internal_variables(clang::CompilerInstance& compiler) {
  if (auto* source = find(compiler)) source->commit();
}

}  // namespace example
