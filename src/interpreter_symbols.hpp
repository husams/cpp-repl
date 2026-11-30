#pragma once

#include <string>
#include <vector>

#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ExecutionEngine/Orc/Shared/ExecutorAddress.h"
#include "llvm/Support/Error.h"

namespace llvm {
class Module;
}
namespace llvm::orc {
class LLJIT;
}

namespace example {

// Clang's public lookup only matches exported symbols. Internal REPL lookups
// must also see hidden definitions in this interpreter's own JITDylib.
llvm::Expected<llvm::orc::ExecutorAddr> lookup_symbol(
    llvm::orc::LLJIT& jit, llvm::StringRef name);

// The external symbols `module` refers to that the JIT cannot resolve, demangled;
// names in `staged` count as resolved (another module that will be added with it).
// A symbol that exists but failed to materialize goes to `failures` when given.
std::vector<std::string> missing_symbols(llvm::orc::LLJIT& jit, const llvm::Module& module,
                                         const llvm::StringSet<>* staged,
                                         std::vector<std::string>* failures);
// Bind the module's RTTI to the native copies the process already has.
void reuse_native_rtti(llvm::orc::LLJIT& jit, llvm::Module& module);

}  // namespace example
