#include "exception_spec.hpp"

#include "clang/AST/Decl.h"
#include "clang/AST/Type.h"
#include "clang/Sema/Sema.h"

namespace example {

bool is_nothrow(clang::Sema* sema, const clang::FunctionDecl& function) {
  const auto* prototype = function.getType()->getAs<clang::FunctionProtoType>();
  if (!prototype) return false;
  if (clang::isUnresolvedExceptionSpec(prototype->getExceptionSpecType())) {
    // Null when the specification cannot be resolved.
    if (!sema) return false;
    prototype = sema->ResolveExceptionSpec(function.getLocation(), prototype);
    if (!prototype ||
        clang::isUnresolvedExceptionSpec(prototype->getExceptionSpecType()))
      return false;
  }
  return prototype->isNothrow();
}

}  // namespace example
