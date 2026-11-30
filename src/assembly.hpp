#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace llvm::orc {
class LLJIT;
}

namespace example {

// Record emitted function bounds, so disassembly never guesses where code ends.
class AssemblyCatalog {
 public:
  static std::shared_ptr<AssemblyCatalog> attach(llvm::orc::LLJIT& jit);
  std::optional<std::string> disassemble(const std::string& linker_name,
                                        std::uintptr_t address,
                                        std::string& error) const;

 private:
  mutable std::mutex mutex_;
  std::map<std::string, std::uint64_t> sizes_;
};

}  // namespace example
