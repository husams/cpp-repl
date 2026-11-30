#pragma once

#include <string>
#include <vector>

namespace clang {
class LangOptions;
}

namespace example {

struct LanguageOptionChange {
  std::string name;
  std::string description;
};

// Every language option whose value differs between two option sets, by
// Clang's own option table (LangOptions.def) plus the few members outside it.
std::vector<LanguageOptionChange> language_option_changes(
    const clang::LangOptions& live, const clang::LangOptions& configured);

// Empty when `configured` can be applied to a session that was built with
// `live`. Otherwise a message naming what cannot change.
//
// Most language options are read for each input, so changing them mid-session
// works (-std upward, -fno-exceptions, -fno-rtti, -fshort-enums, -fpack-struct,
// -fms-extensions, -ffast-math, visibility, ...). These are not:
//  - the source language and its feature subsystems (C, Objective-C, OpenCL,
//    CUDA, HIP, SYCL, HLSL, OpenMP, Clang modules, pointer authentication):
//    Sema, the Preprocessor and CodeGen set them up once, so a later change
//    crashes or corrupts the session;
//  - sanitizers and the exception-handling model: the generated code needs
//    runtime support that is not in the process (__asan_*, personality
//    routines);
//  - properties baked into the ASTContext and builtin tables when the session
//    starts (char signedness, wchar_t, long double, builtin availability,
//    MSVC compatibility): a change is silently ignored;
//  - lowering the standard below C++11, which changes the exception
//    specification model of declarations already in the AST.
std::string live_language_conflict(const clang::LangOptions& live,
                                   const clang::LangOptions& configured);

}  // namespace example
