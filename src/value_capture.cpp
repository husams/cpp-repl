// Value capture for expression statements.
//
// Clang's own capture (clang::Interpreter::ExtractValueFromExpr) only handles
// a fixed set of types. For the rest it crashes (wchar_t, char8_t, char16_t,
// char32_t, __int128, _Float16 and enums built on them), fails to compile
// (arrays on LLVM 21) or stores garbage (complex, vector, _BitInt, member
// pointers). The statement of those expressions is rewritten to
//   __cpp_repl_capture(host, type, size, <expression>)
// whose forwarding reference binds any value; the host copies it (or keeps
// its address, for an lvalue) and prints it by its AST type.

#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <sstream>

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Sema/Lookup.h"
#include "clang/Sema/Sema.h"
#include "value_format.hpp"

namespace example {

namespace {

std::mutex runtimes_mutex;
std::map<const clang::CompilerInstance*, ValueRuntime*> runtimes;

void host_capture(void* host, const void* type, const void* address, unsigned long size,
                  int lvalue) {
  static_cast<ValueRuntime*>(host)->store_capture(type, address, size, lvalue != 0);
}

enum class Capture { Native, Custom, None };

Capture classify(const clang::Expr& expression) {
  if (expression.containsErrors() || expression.isTypeDependent() ||
      expression.isValueDependent())
    return Capture::None;
  const clang::QualType type = expression.getType().getCanonicalType();
  if (type.isNull() || type->isVoidType() || type->isFunctionType() || type->isRecordType() ||
      type->isPointerType())
    return Capture::Native;
  if (const auto* builtin = type->getAs<clang::BuiltinType>()) {
    switch (builtin->getKind()) {
      case clang::BuiltinType::Bool:
      case clang::BuiltinType::Char_S:
      case clang::BuiltinType::Char_U:
      case clang::BuiltinType::SChar:
      case clang::BuiltinType::UChar:
      case clang::BuiltinType::Short:
      case clang::BuiltinType::UShort:
      case clang::BuiltinType::Int:
      case clang::BuiltinType::UInt:
      case clang::BuiltinType::Long:
      case clang::BuiltinType::ULong:
      case clang::BuiltinType::LongLong:
      case clang::BuiltinType::ULongLong:
      case clang::BuiltinType::Float:
      case clang::BuiltinType::Double:
      case clang::BuiltinType::LongDouble: return Capture::Native;
      default: break;
    }
  }
  return Capture::Custom;
}

}  // namespace

void register_value_runtime(clang::CompilerInstance& compiler, ValueRuntime* runtime) {
  std::lock_guard<std::mutex> lock(runtimes_mutex);
  runtimes[&compiler] = runtime;
}

void unregister_value_runtime(clang::CompilerInstance& compiler) {
  std::lock_guard<std::mutex> lock(runtimes_mutex);
  runtimes.erase(&compiler);
}

bool use_clang_value_capture(clang::CompilerInstance& compiler, clang::TopLevelStmtDecl& statement,
                             clang::Expr& expression) {
  const Capture decision = classify(expression);
  if (decision == Capture::Native) return true;
  // Whatever happens next, Clang must not build its own capture for this one.
  statement.setSemiMissing(false);
  if (decision == Capture::None) return false;

  ValueRuntime* runtime = nullptr;
  {
    std::lock_guard<std::mutex> lock(runtimes_mutex);
    const auto found = runtimes.find(&compiler);
    if (found != runtimes.end()) runtime = found->second;
  }
  const clang::QualType type = expression.getType();
  // A full-expression with cleanups or an incomplete type cannot be bound by
  // the forwarding reference.
  if (!runtime || !runtime->ready() || llvm::isa<clang::ExprWithCleanups>(&expression) ||
      type->isIncompleteType())
    return false;

  clang::Sema& sema = compiler.getSema();
  clang::ASTContext& context = sema.getASTContext();
  clang::LookupResult found(sema, &context.Idents.get("__cpp_repl_capture"), clang::SourceLocation(),
                            clang::Sema::LookupOrdinaryName);
  sema.LookupQualifiedName(found, context.getTranslationUnitDecl());
  if (found.empty()) return false;
  clang::CXXScopeSpec scope;
  clang::ExprResult function = sema.BuildDeclarationNameExpr(scope, found, /*NeedsADL=*/false);
  if (function.isInvalid()) return false;

  auto integer = [&](std::uintptr_t value) -> clang::Expr* {
    const llvm::APInt bits(context.getTypeSize(context.UnsignedLongTy), value);
    return clang::IntegerLiteral::Create(context, bits, context.UnsignedLongTy,
                                         clang::SourceLocation());
  };
  auto pointer = [&](std::uintptr_t value, clang::QualType target) -> clang::Expr* {
    clang::TypeSourceInfo* info =
        context.getTrivialTypeSourceInfo(context.getPointerType(target), clang::SourceLocation());
    clang::ExprResult cast = sema.BuildCStyleCastExpr(clang::SourceLocation(), info,
                                                      clang::SourceLocation(), integer(value));
    return cast.isInvalid() ? nullptr : cast.get();
  };
  clang::Expr* host = pointer(runtime->host_address(), context.VoidTy);
  clang::Expr* tag = pointer(reinterpret_cast<std::uintptr_t>(type.getCanonicalType().getAsOpaquePtr()),
                             context.VoidTy.withConst());
  if (!host || !tag) return false;
  const auto size = static_cast<std::uintptr_t>(context.getTypeSizeInChars(type).getQuantity());
  // A bit-field has no address: its value is copied by an explicit conversion.
  clang::Expr* value = &expression;
  if (expression.refersToBitField()) {
    clang::TypeSourceInfo* info = context.getTrivialTypeSourceInfo(
        type.getUnqualifiedType(), clang::SourceLocation());
    clang::ExprResult cast = sema.BuildCStyleCastExpr(clang::SourceLocation(), info,
                                                      clang::SourceLocation(), &expression);
    if (cast.isInvalid()) return false;
    value = cast.get();
  }
  llvm::SmallVector<clang::Expr*, 4> arguments{host, tag, integer(size), value};
  clang::ExprResult call = sema.ActOnCallExpr(nullptr, function.get(), expression.getBeginLoc(),
                                              arguments, expression.getEndLoc());
  if (call.isInvalid()) return false;
  // Close the full-expression: Sema otherwise carries the cleanup state of
  // the call into the next input.
  call = sema.ActOnFinishFullExpr(call.get(), /*DiscardedValue=*/true);
  if (call.isInvalid()) return false;
  statement.setStmt(call.get());
  return false;
}

std::string ValueRuntime::prelude() const {
  std::ostringstream text;
  text << "template <class T> void __cpp_repl_capture(void* h, const void* t, unsigned long n, "
          "T&& v) {\n"
       << "  ((void (*)(void*, const void*, const void*, unsigned long, int))0x" << std::hex
       << reinterpret_cast<std::uintptr_t>(&host_capture) << "UL)(h, t, "
       << "(const void*)__builtin_addressof(v), n, __is_lvalue_reference(T) ? 1 : 0);\n}\n";
  return text.str();
}

void ValueRuntime::reset_capture() { has_capture_ = false; }

void ValueRuntime::store_capture(const void* type, const void* address, unsigned long size,
                                 bool lvalue) {
  captured_type_ = clang::QualType::getFromOpaquePtr(type);
  if (lvalue) {
    captured_address_ = address;
  } else if (size <= sizeof(captured_bytes_)) {
    std::memcpy(captured_bytes_, address, size);
    captured_address_ = captured_bytes_;
  } else {
    has_capture_ = false;
    return;
  }
  has_capture_ = true;
}

bool ValueRuntime::take_capture(std::string& text) {
  if (!has_capture_) return false;
  has_capture_ = false;
  text = format(captured_type_, captured_address_);
  return true;
}

}  // namespace example
