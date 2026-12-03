#pragma once

#include <functional>

#include "llvm/ADT/StringRef.h"

namespace clang {
class CompilerInstance;
class TranslationUnitDecl;
struct PartialTranslationUnit;
}  // namespace clang

namespace example {

// A variable without external linkage (`static`, a member of an anonymous
// namespace, a static data member of a class declared in one) is one object in
// C++. Each input is its own LLVM module, though, and Clang's incremental mode
// emits such a variable again, initializer included, in every module that
// uses it: a later input then reads and writes a private copy, and the
// variable's initializer and destructor run once more for each of them.
//
// Sharing gives the first definition a symbol the JIT can resolve, and from
// then on tells Clang that the variable is defined elsewhere, which is how it
// already refers to a variable another module unit owns: later modules only
// declare it. A variable is left as it was when two declarations in the
// session share one linker name (two files of a block add can each declare
// `static int scale`), since nothing in a module tells them apart.

// Call once, after the interpreter exists and before the first input.
// `defined` tells whether the JIT has a definition of a symbol.
void share_internal_variables(clang::CompilerInstance& compiler,
                              std::function<bool(llvm::StringRef)> defined);

// After an input is parsed: lets later modules link to the internal-linkage
// variables its module defines. Takes effect when the input is committed.
void export_internal_variables(clang::CompilerInstance& compiler,
                               clang::PartialTranslationUnit& input);

// The input was undone, and its module with it.
void discard_internal_variables(clang::CompilerInstance& compiler,
                                const clang::TranslationUnitDecl* input);

// The inputs parsed so far, and not undone, have run.
void commit_internal_variables(clang::CompilerInstance& compiler);

}  // namespace example
