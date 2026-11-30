#pragma once

#include <memory>
#include <string>

#include "clang/CodeGen/ModuleBuilder.h"
#include "clang/Frontend/CompilerInstance.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/IR/Module.h"

namespace example {

// A code generator for the session's compiler, emitting into its own module.
inline std::unique_ptr<clang::CodeGenerator> make_codegen(clang::CompilerInstance& compiler,
                                                          const std::string& name,
                                                          llvm::LLVMContext& context) {
#if LLVM_VERSION_MAJOR >= 22
  return clang::CreateLLVMCodeGen(compiler, name, context);
#else
  return std::unique_ptr<clang::CodeGenerator>(clang::CreateLLVMCodeGen(
      compiler.getDiagnostics(), name, &compiler.getVirtualFileSystem(),
      compiler.getHeaderSearchOpts(), compiler.getPreprocessorOpts(), compiler.getCodeGenOpts(),
      context));
#endif
}

inline std::unique_ptr<llvm::Module> release_module(clang::CodeGenerator& generator) {
#if LLVM_VERSION_MAJOR >= 22
  return generator.ReleaseModule();
#else
  return std::unique_ptr<llvm::Module>(generator.ReleaseModule());
#endif
}

}  // namespace example
