#include "definition_shadowing.hpp"

#include <map>
#include <mutex>
#include <set>

#include "clang/AST/ASTConsumer.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclContextInternals.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/FrontendAction.h"
#include "clang/Frontend/FrontendPluginRegistry.h"
#include "clang/Sema/Lookup.h"
#include "clang/Sema/Scope.h"
#include "clang/Sema/Sema.h"
#include "internal_variables.hpp"
#include "interpreter_undo.hpp"
#include "value_format.hpp"

namespace example {
namespace {
constexpr llvm::StringLiteral version_prefix = "__cpp_repl_version_";
constexpr llvm::StringLiteral statement_prefix = "__cpp_repl_statement_";
class ShadowConsumer;
std::mutex consumers_mutex;
std::map<const clang::CompilerInstance *, ShadowConsumer *> consumers;

bool version_namespace(const clang::DeclContext *context) {
  const auto *space = llvm::dyn_cast<clang::NamespaceDecl>(context);
  return space && space->getName().starts_with(version_prefix);
}

bool is_definition(const clang::NamedDecl *declaration) {
  if (!declaration)
    return false;
  if (llvm::isa<clang::ConceptDecl>(declaration))
    return true;
  if (auto *function = llvm::dyn_cast<clang::FunctionDecl>(declaration))
    return function->isThisDeclarationADefinition();
  if (auto *variable = llvm::dyn_cast<clang::VarDecl>(declaration))
    return variable->isThisDeclarationADefinition();
  if (auto *tag = llvm::dyn_cast<clang::TagDecl>(declaration))
    return tag->isThisDeclarationADefinition();
  if (auto *templ = llvm::dyn_cast<clang::TemplateDecl>(declaration))
    return is_definition(templ->getTemplatedDecl());
  return true;
}

bool has_nontrivial_temporary_cleanup(const clang::Stmt& statement) {
  if (const auto* bound = llvm::dyn_cast<clang::CXXBindTemporaryExpr>(&statement)) {
    const auto* destructor = bound->getTemporary()->getDestructor();
    if (destructor && !destructor->isTrivial()) {
      return true;
    }
  }

  // A lambda body is not evaluated as part of evaluating the lambda
  // expression, so its local temporaries do not affect this full-expression.
  if (llvm::isa<clang::LambdaExpr>(&statement)) {
    return false;
  }

  for (const clang::Stmt* child : statement.children()) {
    if (child && has_nontrivial_temporary_cleanup(*child)) {
      return true;
    }
  }
  return false;
}

// std::ios_base or a class derived from it: every standard stream.
bool is_io_stream(const clang::CXXRecordDecl* record) {
  if (!record || !record->hasDefinition()) {
    return false;
  }
  record = record->getDefinition();
  if (record->isInStdNamespace() && record->getIdentifier() && record->getName() == "ios_base") {
    return true;
  }
  for (const clang::CXXBaseSpecifier& base : record->bases()) {
    if (is_io_stream(base.getType()->getAsCXXRecordDecl())) {
      return true;
    }
  }
  return false;
}

// `std::cout << x;` and `std::cin >> x;` yield the stream itself. That is a
// way to chain the next operator, not a result: printing it buries the
// program's own output under a dump of the stream's internals.
bool yields_io_stream(const clang::Expr& expression) {
  const clang::QualType type = expression.getType();
  return !type.isNull() && is_io_stream(type->getAsCXXRecordDecl());
}

bool safe_to_capture_expression(const clang::Expr& expression) {
  if (expression.containsErrors() || expression.isTypeDependent() ||
      expression.isValueDependent()) {
    return false;
  }

  const clang::QualType type = expression.getType();
  if (type.isNull() || type->isDependentType() || type->isVoidType()) {
    return false;
  }

  // Clang's value-capture rewrite unwraps ExprWithCleanups. If any evaluated
  // subexpression owns a nontrivial temporary cleanup, capturing can drop that
  // cleanup even when the overall result is a scalar.
  if (has_nontrivial_temporary_cleanup(expression)) {
    return false;
  }

  // Keep this direct-result check as well: record prvalues can need destruction
  // even when Clang did not wrap them in CXXBindTemporaryExpr.
  if (expression.isPRValue()) {
    if (const auto* record = type->getAsCXXRecordDecl()) {
      if (record->hasNonTrivialDestructor()) {
        return false;
      }
    }
  }

  return true;
}

// To name an entity, Clang's Itanium mangler walks its declaration contexts
// and treats every one below the translation unit as a named declaration. A
// top-level statement is a context (TopLevelStmtDecl) without a name, so
// naming anything through a closure type declared in one reads that node as a
// TagDecl, past its end: `apply(5, [](int x) { return x * 2; })` crashes the
// compiler or not depending on what the parser allocated next. LLVM 21 and 22
// have this defect; llvm-project 5835ef200a1f fixes it in the mangler by
// naming a statement as an internal function, which is what is done here.
//
// The closure types of a statement are therefore given a function the mangler
// can name as their semantic context, and stay lexically in the statement.
// The function is only a name: it is declared nowhere and never emitted. A
// function keeps the closure a local type for Sema, as it was; with the
// translation unit as its context, Clang would attach "unnamed type used in
// template argument" notes to unrelated warnings.
struct StatementHome {
  clang::TopLevelStmtDecl *statement = nullptr;
  clang::FunctionDecl *function = nullptr;
  unsigned generation = 0;

  // One function per statement, so that a closure has the same name in every
  // delivery of the statement.
  clang::FunctionDecl *of(clang::TopLevelStmtDecl &owner) {
    if (statement != &owner) {
      statement = &owner;
      function = nullptr;
    }
    if (!function) {
      clang::ASTContext &context = owner.getASTContext();
      const clang::SourceLocation location = owner.getLocation();
      const clang::QualType type = context.getFunctionType(
          context.VoidTy, {}, clang::FunctionProtoType::ExtProtoInfo());
      function = clang::FunctionDecl::Create(
          context, owner.getDeclContext(), location, location,
          &context.Idents.get(statement_prefix.str() +
                              std::to_string(generation++)),
          type, context.getTrivialTypeSourceInfo(type, location),
          clang::SC_Static);
      function->setImplicit();
    }
    return function;
  }
};

// A lambda that is still being parsed keeps the statement as its context:
// capturing a variable walks from its call operator out to the statement
// through it. Such a closure is collected in `open` and only lent to the
// function while a declaration delivered inside its body is generated.
void adopt_statement_closures(clang::TopLevelStmtDecl &statement,
                              StatementHome &home,
                              std::vector<clang::CXXRecordDecl *> *open) {
  for (clang::Decl *declaration : statement.decls()) {
    auto *closure = llvm::dyn_cast<clang::CXXRecordDecl>(declaration);
    if (!closure || !closure->isLambda() ||
        closure->getDeclContext() != &statement)
      continue;
    if (!closure->isCompleteDefinition()) {
      if (!open)
        continue;
      open->push_back(closure);
    }
    closure->setDeclContext(home.of(statement));
    closure->setLexicalDeclContext(&statement);
  }
}

// The statement being parsed, when a declaration is delivered in the middle of
// one: a constexpr function template is instantiated, and handed to code
// generation, at its first use.
clang::TopLevelStmtDecl *open_statement(const clang::Sema &sema) {
  for (const clang::Scope *scope = sema.getCurScope(); scope;
       scope = scope->getParent())
    if (auto *statement = llvm::dyn_cast_or_null<clang::TopLevelStmtDecl>(
            scope->getEntity()))
      return statement;
  return nullptr;
}

class ShadowConsumer : public clang::ASTConsumer {
  clang::CompilerInstance &compiler_;
  unsigned generation_ = 0;
  StatementHome statement_home_;
  // Closures of the statement being parsed, lent to code generation.
  clang::TopLevelStmtDecl *lent_from_ = nullptr;
  std::vector<clang::CXXRecordDecl *> lent_;
  struct Hidden {
    clang::DeclContext *context;
    clang::NamedDecl *declaration;
    bool on_scope_chain;
  };
  std::vector<Hidden> hidden_;
  // Block add: names hidden between the files of one batch.
  std::vector<Hidden> file_local_;
  // Block add: the file-local names of committed batches. The prompt sees
  // them; while a source file is parsed they are in `suspended_`, hidden.
  std::vector<Hidden> exposed_;
  std::vector<Hidden> suspended_;
  bool suspended_file_locals_ = false;
  std::set<std::string> version_files_;
  bool capture_semicolon_expressions_ = false;
  bool preserve_identity_ = false;

  void hide(clang::DeclContext *context, clang::NamedDecl *old,
            std::vector<Hidden> *record = nullptr) {
    if (auto *map = context->getPrimaryContext()->getLookupPtr()) {
      auto found = map->find(old->getDeclName());
      if (found == map->end())
        return;
      auto values = found->second.getLookupResult();
      if (!llvm::is_contained(values, old))
        return;
      found->second.remove(old);
      if (found->second.isNull())
        map->erase(found);
      auto &sema = compiler_.getSema();
      bool on_scope_chain = false;
      // Directives participate in context lookup, but their special name
      // has no FETokenInfo and must never reach IdentifierResolver.
      if (!llvm::isa<clang::UsingDirectiveDecl>(old)) {
        for (auto it = sema.IdResolver.begin(old->getDeclName());
             it != sema.IdResolver.end(); ++it)
          if (*it == old) {
            on_scope_chain = true;
            break;
          }
        if (on_scope_chain)
          sema.IdResolver.RemoveDecl(old);
        if (auto *scope = sema.getScopeForContext(context))
          scope->RemoveDecl(old);
      }
      (record ? *record : hidden_).push_back({context, old, on_scope_chain});
    }
  }

  void show(const Hidden &entry) {
    entry.context->makeDeclVisibleInContext(entry.declaration);
    if (entry.on_scope_chain) {
      auto &sema = compiler_.getSema();
      sema.IdResolver.AddDecl(entry.declaration);
      if (sema.TUScope)
        sema.TUScope->AddDecl(entry.declaration);
    }
  }

  // What a file brings in from elsewhere, as opposed to what it declares.
  static bool imports_names(const clang::NamedDecl *declaration) {
    return llvm::isa<clang::UsingDirectiveDecl, clang::UsingDecl,
                     clang::UsingShadowDecl, clang::NamespaceAliasDecl>(declaration);
  }

  // Block add: hide what `file` declared at namespace scope without external
  // linkage (statics, anonymous-namespace members, file-scope typedefs,
  // using-directives), so the next file may declare the same names.
  void hide_file_local(clang::DeclContext &scope, const std::string &file) {
    auto &manager = compiler_.getSourceManager();
    std::vector<clang::Decl *> children(scope.decls_begin(), scope.decls_end());
    for (auto *child : children) {
      if (auto *space = llvm::dyn_cast<clang::NamespaceDecl>(child)) {
        if (!space->isImplicit() &&
            (!space->getName().starts_with("__") || version_namespace(space)))
          hide_file_local(*space, file);
        continue;
      }
      auto *named = llvm::dyn_cast<clang::NamedDecl>(child);
      if (!named || named->isInvalidDecl() || named->getDeclName().isEmpty() ||
          !named->getDeclContext()->isFileContext() ||
          named->getLexicalDeclContext() != named->getDeclContext())
        continue;
      if (!imports_names(named)) {
        if (named->isExternallyVisible() || named->isImplicit())
          continue;
        if (auto *function = llvm::dyn_cast<clang::FunctionDecl>(named))
          if (function->isTemplateInstantiation() || function->isFunctionTemplateSpecialization())
            continue;
        if (llvm::isa<clang::ClassTemplateSpecializationDecl,
                      clang::VarTemplateSpecializationDecl>(named))
          continue;
      }
      if (manager.getFilename(manager.getExpansionLoc(named->getLocation())).str() != file)
        continue;
      // A version namespace is inline: its members are looked up in the parent.
      auto *context = named->getDeclContext();
      if (version_namespace(context))
        context = context->getParent();
      hide(context, named, &file_local_);
      if (auto *enumeration = llvm::dyn_cast<clang::EnumDecl>(named))
        if (!enumeration->isScoped())
          for (auto *value : enumeration->enumerators())
            hide(context, value, &file_local_);
    }
  }

  void shadow(clang::Decl *declaration) {
    if (auto *space = llvm::dyn_cast<clang::NamespaceDecl>(declaration)) {
      if (space->isImplicit() || space->getName().starts_with("__"))
        return;
      // Relocation appends namespaces to this context, so snapshot its
      // children.
      std::vector<clang::Decl *> children(space->decls_begin(),
                                          space->decls_end());
      for (auto *child : children)
        shadow(child);
      return;
    }
    auto *named = llvm::dyn_cast<clang::NamedDecl>(declaration);
    if (!named || named->isInvalidDecl() || named->getDeclName().isEmpty() ||
        !named->getDeclContext()->isFileContext() ||
        named->getLexicalDeclContext() != named->getDeclContext() ||
        llvm::isa<clang::UsingDecl, clang::UsingDirectiveDecl>(named))
      return;
    if (auto *function = llvm::dyn_cast<clang::FunctionDecl>(named))
      if (function->isTemplateInstantiation() ||
          function->isFunctionTemplateSpecialization())
        return;
    if (llvm::isa<clang::ClassTemplateSpecializationDecl,
                  clang::VarTemplateSpecializationDecl>(named))
      return;
    // A constant-time test of the context's declaration chain; walking decls()
    // here made every declaration cost the size of the whole context.
    if (!named->getLexicalDeclContext()->isDeclInLexicalTraversal(named))
      return;
    auto &context = compiler_.getASTContext();
    auto &manager = context.getSourceManager();
    auto location = manager.getSpellingLoc(named->getLocation());
    if (named->getNameAsString().rfind("__", 0) == 0 ||
        manager.isInSystemHeader(location))
      return;
    const bool prompt =
        manager.getBufferName(location).starts_with("input_line_");
    auto *unit = named->getDeclContext();
    auto &sema = compiler_.getSema();
    if (!is_definition(named)) {
      // A later extern/forward declaration refers to the current definition;
      // it must not introduce an ambiguous entity beside its inline namespace.
      clang::LookupResult previous(sema, named->getDeclName(),
                                   named->getLocation(),
                                   clang::Sema::LookupOrdinaryName);
      previous.suppressDiagnostics();
      sema.LookupQualifiedName(previous, unit);
      for (auto *old : previous) {
        if (old == named || !version_namespace(old->getDeclContext()) ||
            !is_definition(old) || old->getKind() != named->getKind())
          continue;
        if (auto *function = llvm::dyn_cast<clang::FunctionDecl>(named)) {
          if (sema.IsOverload(function, llvm::cast<clang::FunctionDecl>(old),
                              false))
            continue;
        } else if (auto *value = llvm::dyn_cast<clang::ValueDecl>(named)) {
          if (!context.hasSameType(
                  value->getType(),
                  llvm::cast<clang::ValueDecl>(old)->getType()))
            continue;
        }
        unit->removeDecl(named);
        named->setInvalidDecl();
        unit->makeDeclVisibleInContext(old);
        break;
      }
      return;
    }
    if (preserve_identity_) {
      return;
    }
    if (!prompt && !version_files_.count(manager.getFilename(location).str()))
      return;
    auto *space = clang::NamespaceDecl::Create(
        context, unit, true, {}, {},
        &context.Idents.get(version_prefix.str() +
                            std::to_string(generation_++)),
        nullptr, false);
    unit->addDecl(space);
    named->getLexicalDeclContext()->removeDecl(named);
    named->setDeclContext(space);
    if (auto *templ = llvm::dyn_cast<clang::TemplateDecl>(named))
      if (auto *underlying = templ->getTemplatedDecl())
        underlying->setDeclContext(space);
    space->addDecl(named);
    clang::LookupResult previous(sema, named->getDeclName(),
                                 named->getLocation(),
                                 clang::Sema::LookupOrdinaryName);
    previous.suppressDiagnostics();
    sema.LookupQualifiedName(previous, unit);
    for (auto *old : previous) {
      if (old == named)
        continue;
      auto *new_function = llvm::dyn_cast<clang::FunctionDecl>(named);
      auto *old_function = llvm::dyn_cast<clang::FunctionDecl>(old);
      if (new_function && old_function &&
          sema.IsOverload(new_function, old_function, false))
        continue;
      if (auto *new_template =
              llvm::dyn_cast<clang::FunctionTemplateDecl>(named))
        if (auto *old_template =
                llvm::dyn_cast<clang::FunctionTemplateDecl>(old))
          if (sema.IsOverload(new_template->getTemplatedDecl(),
                              old_template->getTemplatedDecl(), false))
            continue;
      hide(unit, old);
      if (auto *enumeration = llvm::dyn_cast<clang::EnumDecl>(old))
        if (!enumeration->isScoped())
          for (auto *value : enumeration->enumerators())
            hide(unit, value);
    }
  }

public:
  bool preserve_identity(bool enabled) {
    const bool previous = preserve_identity_;
    preserve_identity_ = enabled;
    return previous;
  }
  explicit ShadowConsumer(clang::CompilerInstance &compiler)
      : compiler_(compiler) {
    std::lock_guard<std::mutex> lock(consumers_mutex);
    consumers[&compiler] = this;
  }
  ~ShadowConsumer() override {
    std::lock_guard<std::mutex> lock(consumers_mutex);
    consumers.erase(&compiler_);
  }
  void finish(bool committed) {
    if (!committed)
      for (auto entry = hidden_.rbegin(); entry != hidden_.rend(); ++entry) {
        entry->context->makeDeclVisibleInContext(entry->declaration);
        if (entry->on_scope_chain) {
          auto &sema = compiler_.getSema();
          sema.IdResolver.AddDecl(entry->declaration);
          if (sema.TUScope)
            sema.TUScope->AddDecl(entry->declaration);
        }
      }
    hidden_.clear();
  }
  void hide_file_locals(clang::TranslationUnitDecl &unit, const std::string &file) {
    hide_file_local(unit, file);
  }
  // Before a batch is undone its names are made visible again, because Clang's
  // cleanup of the undone inputs expects every declaration to be where it put
  // it (removing a hidden using-directive crashes it).
  void restore_file_locals() {
    for (auto entry = file_local_.rbegin(); entry != file_local_.rend(); ++entry)
      show(*entry);
    file_local_.clear();
  }
  // After a batch commits, the prompt may use what its files declared. What a
  // file imported (`using namespace`, using-declarations, namespace aliases)
  // stays hidden for good: it would change what every later input means.
  void expose_file_locals() {
    for (const Hidden &entry : file_local_) {
      if (imports_names(entry.declaration))
        continue;
      show(entry);
      exposed_.push_back(entry);
    }
    file_local_.clear();
  }
  // A source file must not see the file-local names of the other files: it may
  // declare the same ones. A name that is no longer visible (the prompt has
  // declared a type of that name since, say) is dropped here.
  void suspend_file_locals() {
    if (suspended_file_locals_)
      return;
    suspended_file_locals_ = true;
    for (const Hidden &entry : exposed_)
      hide(entry.context, entry.declaration, &suspended_);
    exposed_.clear();
  }
  void resume_file_locals() {
    if (!suspended_file_locals_)
      return;
    suspended_file_locals_ = false;
    for (const Hidden &entry : suspended_)
      show(entry);
    exposed_.insert(exposed_.end(), suspended_.begin(), suspended_.end());
    suspended_.clear();
  }
  // `file` was reloaded: the names of its earlier text are gone for good.
  void forget_file_locals(const std::string &file) {
    auto &manager = compiler_.getSourceManager();
    const auto from_file = [&](const Hidden &entry) {
      return manager.getFilename(manager.getExpansionLoc(entry.declaration->getLocation())) ==
             file;
    };
    llvm::erase_if(suspended_, from_file);
  }
  void version_files(const std::vector<std::string> &files) {
    version_files_ = {files.begin(), files.end()};
  }

  void capture_semicolon_expressions(bool capture) { capture_semicolon_expressions_ = capture; }
  void hide_files(const clang::DeclContext &context,
                  const std::set<std::string> &files) {
    auto &manager = compiler_.getSourceManager();
    for (auto *declaration : context.decls()) {
      if (auto *space = llvm::dyn_cast<clang::NamespaceDecl>(declaration)) {
        hide_files(*space, files);
        continue;
      }
      auto *named = llvm::dyn_cast<clang::NamedDecl>(declaration);
      if (!named || named->getDeclName().isEmpty() ||
          !is_current_definition(*named) ||
          !named->getDeclContext()->isFileContext() ||
          !files.count(
              manager.getFilename(manager.getExpansionLoc(named->getLocation()))
                  .str()))
        continue;
      auto *parent = named->getDeclContext();
      if (version_namespace(parent))
        parent = parent->getParent();
      hide(parent, named);
      if (auto *enumeration = llvm::dyn_cast<clang::EnumDecl>(named))
        if (!enumeration->isScoped())
          for (auto *value : enumeration->enumerators())
            hide(parent, value);
    }
  }
  // Code generation names what these two deliveries hand it. This consumer
  // runs before it, and ClosureReturnConsumer after it.
  void adopt_closures() {
    if (!compiler_.hasSema())
      return;
    return_closures();
    if (auto *statement = open_statement(compiler_.getSema())) {
      lent_from_ = statement;
      adopt_statement_closures(*statement, statement_home_, &lent_);
    }
  }
  void return_closures() {
    for (auto *closure : lent_)
      closure->setDeclContext(lent_from_);
    lent_.clear();
  }
  void HandleCXXStaticMemberVarInstantiation(clang::VarDecl *) override {
    adopt_closures();
  }
  bool HandleTopLevelDecl(clang::DeclGroupRef declarations) override {
    adopt_closures();
    // A directive can be parsed after the last error diagnostic. Remove it
    // before IncrementalParser performs its internal error cleanup too.
    for (auto* declaration : declarations) {
      if (auto *statement = llvm::dyn_cast<clang::TopLevelStmtDecl>(declaration))
        adopt_statement_closures(*statement, statement_home_, nullptr);
      if (compiler_.getDiagnostics().hasErrorOccurred())
        detach_new_using_directives(declaration);
      if (!compiler_.getDiagnostics().hasErrorOccurred()) {
        auto* statement = llvm::dyn_cast<clang::TopLevelStmtDecl>(declaration);
        auto* expression = statement && statement->getStmt()
                               ? llvm::dyn_cast<clang::Expr>(statement->getStmt())
                               : nullptr;
        // The parser already marks an expression without ';' as a value to
        // capture; a ';' expression is captured only when the option asks.
        if (expression &&
            (statement->isSemiMissing() ||
             (capture_semicolon_expressions_ && safe_to_capture_expression(*expression) &&
              !yields_io_stream(*expression))) &&
            compiler_.getSourceManager()
                .getBufferName(
                    compiler_.getSourceManager().getExpansionLoc(statement->getBeginLoc()))
                .starts_with("input_line_")) {
          // ParseAndExecute emits the PTU before returning, so this capture
          // policy must be applied while the declaration is delivered here.
          // Types Clang's capture cannot hold are rewritten instead.
          if (use_clang_value_capture(compiler_, *statement, *expression))
            statement->setSemiMissing();
        }
      }
      shadow(declaration);
    }
    return true;
  }
};

class ShadowAction : public clang::PluginASTAction {
  std::unique_ptr<clang::ASTConsumer>
  CreateASTConsumer(clang::CompilerInstance &compiler,
                    llvm::StringRef) override {
    return std::make_unique<ShadowConsumer>(compiler);
  }
  bool ParseArgs(const clang::CompilerInstance &,
                 const std::vector<std::string> &) override {
    return true;
  }
  ActionType getActionType() override { return CmdlineBeforeMainAction; }
};
clang::FrontendPluginRegistry::Add<ShadowAction>
    registration("cpp-repl-shadowing", "version interactive definitions");

// Runs after code generation: gives the closures ShadowConsumer lent to it
// back to the statement that is still being parsed.
class ClosureReturnConsumer : public clang::ASTConsumer {
  clang::CompilerInstance &compiler_;
  // Both consumers belong to the compiler and are destroyed together.
  ShadowConsumer *shadow_ = nullptr;

  void return_closures() {
    if (!shadow_) {
      std::lock_guard<std::mutex> lock(consumers_mutex);
      if (auto found = consumers.find(&compiler_); found != consumers.end())
        shadow_ = found->second;
    }
    if (shadow_)
      shadow_->return_closures();
  }

public:
  explicit ClosureReturnConsumer(clang::CompilerInstance &compiler)
      : compiler_(compiler) {}
  void HandleCXXStaticMemberVarInstantiation(clang::VarDecl *) override {
    return_closures();
  }
  bool HandleTopLevelDecl(clang::DeclGroupRef) override {
    return_closures();
    return true;
  }
};

class ClosureReturnAction : public clang::PluginASTAction {
  std::unique_ptr<clang::ASTConsumer>
  CreateASTConsumer(clang::CompilerInstance &compiler,
                    llvm::StringRef) override {
    return std::make_unique<ClosureReturnConsumer>(compiler);
  }
  bool ParseArgs(const clang::CompilerInstance &,
                 const std::vector<std::string> &) override {
    return true;
  }
  ActionType getActionType() override { return CmdlineAfterMainAction; }
};
clang::FrontendPluginRegistry::Add<ClosureReturnAction>
    closure_registration("cpp-repl-statement-closures",
                         "return statement closures after code generation");
} // namespace

void enable_definition_shadowing(clang::CompilerInstance &compiler) {
  compiler.getFrontendOpts().AddPluginActions.push_back("cpp-repl-shadowing");
  compiler.getFrontendOpts().AddPluginActions.push_back(
      "cpp-repl-statement-closures");
}

void capture_semicolon_expressions(clang::CompilerInstance& compiler, bool capture) {
  std::lock_guard<std::mutex> lock(consumers_mutex);
  if (auto found = consumers.find(&compiler); found != consumers.end()) {
    found->second->capture_semicolon_expressions(capture);
  }
}

std::string unversioned_name(std::string name) {
  std::size_t start = 0;
  while ((start = name.find(version_prefix.str(), start)) !=
         std::string::npos) {
    auto end = start + version_prefix.size();
    while (end < name.size() && name[end] >= '0' && name[end] <= '9')
      ++end;
    if (name.compare(end, 2, "::") == 0)
      name.erase(start, end + 2 - start);
    else
      start = end;
  }
  return name;
}

bool is_current_definition(const clang::NamedDecl &declaration) {
  const clang::NamedDecl *current = &declaration;
  for (auto *parent = current->getDeclContext(); parent;
       parent = parent->getParent()) {
    // Anonymous namespaces have no lookup name, but their members still do.
    if (parent->isFileContext() && !current->getDeclName().isEmpty()) {
      const clang::NamedDecl *identity = current;
      if (auto *record = llvm::dyn_cast<clang::CXXRecordDecl>(current))
        if (auto *templ = record->getDescribedClassTemplate())
          identity = templ;
      if (auto *function = llvm::dyn_cast<clang::FunctionDecl>(current))
        if (auto *templ = function->getDescribedFunctionTemplate())
          identity = templ;
      if (auto *variable = llvm::dyn_cast<clang::VarDecl>(current))
        if (auto *templ = variable->getDescribedVarTemplate())
          identity = templ;
      auto *lookup_context =
          version_namespace(parent) ? parent->getParent() : parent;
      auto visible = lookup_context->lookup(identity->getDeclName());
      if (!llvm::any_of(visible, [&](const auto *candidate) {
            return candidate->getCanonicalDecl() ==
                   identity->getCanonicalDecl();
          }))
        return false;
    }
    if (!version_namespace(parent))
      if (auto *named = llvm::dyn_cast<clang::NamedDecl>(parent))
        current = named;
    if (parent->isTranslationUnit())
      break;
  }
  return true;
}

DefinitionTransaction::DefinitionTransaction(clang::CompilerInstance &compiler)
    : compiler_(compiler) {}
DefinitionTransaction::~DefinitionTransaction() {
  if (committed_) commit_internal_variables(compiler_);
  std::lock_guard<std::mutex> lock(consumers_mutex);
  if (auto found = consumers.find(&compiler_); found != consumers.end())
    found->second->finish(committed_);
}
void DefinitionTransaction::commit() { committed_ = true; }

DefinitionIdentityScope::DefinitionIdentityScope(clang::CompilerInstance& compiler)
    : compiler_(compiler) {
  std::lock_guard<std::mutex> lock(consumers_mutex);
  if (auto found = consumers.find(&compiler_); found != consumers.end()) {
    previous_ = found->second->preserve_identity(true);
  }
}

DefinitionIdentityScope::~DefinitionIdentityScope() {
  std::lock_guard<std::mutex> lock(consumers_mutex);
  if (auto found = consumers.find(&compiler_); found != consumers.end()) {
    found->second->preserve_identity(previous_);
  }
}

void version_source_files(clang::CompilerInstance &compiler,
                          const std::vector<std::string> &files) {
  std::lock_guard<std::mutex> lock(consumers_mutex);
  if (auto found = consumers.find(&compiler); found != consumers.end())
    found->second->version_files(files);
}
void hide_file_local_names(clang::CompilerInstance &compiler, clang::TranslationUnitDecl &unit,
                           const std::string &file) {
  std::lock_guard<std::mutex> lock(consumers_mutex);
  if (auto found = consumers.find(&compiler); found != consumers.end())
    found->second->hide_file_locals(unit, file);
}
void restore_file_local_names(clang::CompilerInstance &compiler) {
  std::lock_guard<std::mutex> lock(consumers_mutex);
  if (auto found = consumers.find(&compiler); found != consumers.end())
    found->second->restore_file_locals();
}
void expose_file_local_names(clang::CompilerInstance &compiler) {
  std::lock_guard<std::mutex> lock(consumers_mutex);
  if (auto found = consumers.find(&compiler); found != consumers.end())
    found->second->expose_file_locals();
}
void suspend_file_local_names(clang::CompilerInstance &compiler) {
  std::lock_guard<std::mutex> lock(consumers_mutex);
  if (auto found = consumers.find(&compiler); found != consumers.end())
    found->second->suspend_file_locals();
}
void resume_file_local_names(clang::CompilerInstance &compiler) {
  std::lock_guard<std::mutex> lock(consumers_mutex);
  if (auto found = consumers.find(&compiler); found != consumers.end())
    found->second->resume_file_locals();
}
void forget_file_local_names(clang::CompilerInstance &compiler, const std::string &file) {
  std::lock_guard<std::mutex> lock(consumers_mutex);
  if (auto found = consumers.find(&compiler); found != consumers.end())
    found->second->forget_file_locals(file);
}
void hide_source_definitions(clang::CompilerInstance &compiler,
                             const std::vector<std::string> &files) {
  std::lock_guard<std::mutex> lock(consumers_mutex);
  if (auto found = consumers.find(&compiler); found != consumers.end())
    for (auto *unit :
         compiler.getASTContext().getTranslationUnitDecl()->redecls())
      found->second->hide_files(*unit, {files.begin(), files.end()});
}
} // namespace example
