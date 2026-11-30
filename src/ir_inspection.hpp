#pragma once

#include <optional>
#include <string>

namespace clang {
class ASTContext;
class CompilerInstance;
class Decl;
class FunctionDecl;
}  // namespace clang

namespace example {

// The LLVM IR Clang generates for a function definition: the `define` block,
// then the attribute groups, metadata and string constants it refers to. The
// function is emitted again from the retained AST into a module of its own, so
// nothing is kept per input and the JIT is not touched. `mangled` is the
// function's symbol. Returns nullopt and sets `error` if no IR is produced.
std::optional<std::string> function_ir(clang::CompilerInstance& compiler,
                                       const clang::FunctionDecl& function,
                                       const std::string& mangled, std::string& error);

// The `define` block of `name` in printed module text, with the groups,
// metadata and constants it refers to. Empty if the module has no such function.
std::string extract_function_ir(const std::string& module_text, const std::string& name);

// Clang's AST dump of a declaration. Colours (ANSI escapes) only if `colors`.
std::string ast_dump(clang::ASTContext& context, const clang::Decl& declaration, bool colors);

}  // namespace example
