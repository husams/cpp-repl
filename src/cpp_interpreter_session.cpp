// Session control for CppInterpreter: input counting, %undo and %vars.
#include <algorithm>
#include <map>
#include <set>

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Lex/Lexer.h"
#include "cpp_interpreter.hpp"
#include "definition_shadowing.hpp"
#include "interpreter_undo.hpp"
#include "llvm/Support/Error.h"

namespace example {
namespace {

// Same rule as cpp_inspect.cpp: the inputs, %add-ed files and their non-system
// headers.
bool from_user_code(const clang::ASTContext& ctx, const clang::Decl& d) {
  const clang::SourceLocation loc = d.getLocation();
  if (loc.isInvalid()) return false;
  const clang::SourceManager& sm = ctx.getSourceManager();
  const clang::SourceLocation file_loc = sm.getExpansionLoc(loc);
  if (sm.isInSystemHeader(file_loc)) return false;
  llvm::StringRef file = sm.getFilename(file_loc);
  if (file.empty()) file = sm.getBufferName(file_loc);
  return !file.empty() && !file.starts_with("<");
}

void collect_variables(const clang::ASTContext& ctx, const clang::DeclContext& dc,
                       std::map<std::string, std::string>& out) {
  clang::PrintingPolicy policy = ctx.getPrintingPolicy();
  for (const clang::Decl* d : dc.decls()) {
    if (const auto* space = llvm::dyn_cast<clang::NamespaceDecl>(d)) {
      collect_variables(ctx, *space, out);
      continue;
    }
    const auto* variable = llvm::dyn_cast<clang::VarDecl>(d);
    if (variable == nullptr || variable->isImplicit() || variable->getIdentifier() == nullptr ||
        variable->getName().starts_with("__") || !from_user_code(ctx, *variable) ||
        !is_current_definition(*variable))
      continue;
    out[unversioned_name(variable->getQualifiedNameAsString())] =
        unversioned_name(variable->getType().getAsString(policy));
  }
}

// The names an input declares at file or namespace scope, looking through the
// version namespaces that give every prompt definition its own identity.
void collect_names(const clang::DeclContext& dc, std::set<std::string>& out) {
  for (const clang::Decl* d : dc.decls()) {
    if (const auto* space = llvm::dyn_cast<clang::NamespaceDecl>(d)) {
      collect_names(*space, out);
      continue;
    }
    const auto* named = llvm::dyn_cast<clang::NamedDecl>(d);
    if (named == nullptr || named->isImplicit() || named->isInvalidDecl() ||
        !named->getDeclName().isIdentifier() ||
        named->getName().starts_with("__") || llvm::isa<clang::UsingDecl>(named))
      continue;
    out.insert(named->getName().str());
  }
}

// Finds what a definition leaves behind in the process: a variable of static
// storage whose destructor is registered to run at exit, or whose initializer
// runs code. Removing the input would leave that registration pointing at
// freed code (a std::string global crashes the REPL at exit).
class LeftoverFinder : public clang::RecursiveASTVisitor<LeftoverFinder> {
 public:
  explicit LeftoverFinder(clang::ASTContext& context) : context_(context) {}
  bool VisitVarDecl(clang::VarDecl* variable) {
    if (variable->isInvalidDecl() || !variable->hasGlobalStorage()) return true;
    if (variable->getType()->isDependentType()) return true;
    if (variable->getType().isDestructedType())
      reason = "'" + variable->getNameAsString() + "' has a destructor that runs at exit";
    else if (variable->hasInit() &&
             !variable->getInit()->isConstantInitializer(
                 context_, variable->getType()->isReferenceType()))
      reason = "'" + variable->getNameAsString() + "' is initialized by running code";
    return reason.empty();
  }
  std::string reason;

 private:
  clang::ASTContext& context_;
};

}  // namespace

// Every input gets its own TranslationUnitDecl, chained to the one before.
const void* CppInterpreter::latest_input() {
  return interp_->getASTContext().getTranslationUnitDecl();
}

std::size_t CppInterpreter::input_count() {
  std::size_t count = 0;
  for (const clang::TranslationUnitDecl* tu = interp_->getASTContext().getTranslationUnitDecl();
       tu != nullptr; tu = tu->getPreviousDecl())
    ++count;
  return count;
}

std::vector<std::pair<std::string, std::string>> CppInterpreter::variable_list() {
  auto& context = interp_->getASTContext();
  std::map<std::string, std::string> variables;
  // Each input is a partial translation unit with its own TranslationUnitDecl.
  for (const clang::TranslationUnitDecl* tu : context.getTranslationUnitDecl()->redecls())
    collect_variables(context, *tu, variables);
  std::vector<std::pair<std::string, std::string>> list;
  for (const auto& entry : variables) list.emplace_back(entry.second, entry.first);
  return list;
}

bool CppInterpreter::undo_inputs(const std::vector<const void*>& units, std::string& error) {
  error.clear();
  if (units.empty()) return true;
  if (prepared_definitions_) {
    error = "definitions are pending";
    return false;
  }
  if (!hooks_.active().empty()) {
    error = "mocks or hooks are active; remove them with %restore first";
    return false;
  }
  auto& context = interp_->getASTContext();
  std::set<std::string> removed;
  for (const void* handle : units) {
    auto* tu = static_cast<clang::TranslationUnitDecl*>(const_cast<void*>(handle));
    LeftoverFinder finder(context);
    for (clang::Decl* d : tu->decls()) {
      if (llvm::isa<clang::TopLevelStmtDecl>(d)) {
        error = "an input ran statements; undoing it would not take back their effects";
        return false;
      }
      finder.TraverseDecl(d);
      if (!finder.reason.empty()) {
        error = finder.reason + "; undoing it would leave that behind";
        return false;
      }
    }
    collect_names(*tu, removed);
  }
  // A prompt definition that replaces or overloads an earlier one hides it
  // (definition_shadowing.cpp); only a failed input puts it back, so undoing a
  // successful one would leave the name undefined.
  std::set<std::string> earlier;
  const auto* oldest = static_cast<const clang::TranslationUnitDecl*>(units.front());
  for (const clang::TranslationUnitDecl* tu = oldest->getPreviousDecl(); tu != nullptr;
       tu = tu->getPreviousDecl())
    collect_names(*tu, earlier);
  for (const std::string& name : removed) {
    if (earlier.count(name) != 0) {
      error = "'" + name + "' was declared before; undoing would not bring the earlier declaration back";
      return false;
    }
  }
  for (auto it = units.rbegin(); it != units.rend(); ++it) {
    auto* tu = static_cast<clang::TranslationUnitDecl*>(const_cast<void*>(*it));
    if (llvm::Error failure = undo_input(*interp_, tu)) {
      error = llvm::toString(std::move(failure));
      return false;
    }
  }
  semantic_context_ = nullptr;
  completion_context_ = nullptr;
  editor_identifiers_context_ = nullptr;
  return true;
}

}  // namespace example
