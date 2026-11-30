#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace llvm::orc {
class LLJIT;
}

namespace example {

namespace detail {
// Decode a bounded byte range at its runtime address. The resolver returns an
// optional name (empty if unknown) for direct targets outside the range.
std::optional<std::string> disassemble_bytes(
    std::uint8_t* bytes, std::uint64_t size, std::uintptr_t address,
    const std::function<std::string(std::uint64_t)>& resolve, std::string& error);
}  // namespace detail

// Record emitted function bounds, so disassembly never guesses where code ends.
class AssemblyCatalog {
 public:
  static std::shared_ptr<AssemblyCatalog> attach(llvm::orc::LLJIT& jit);
  std::optional<std::string> disassemble(llvm::orc::LLJIT& jit,
                                        const std::string& linker_name,
                                        std::uintptr_t address,
                                        std::string& error) const;

 private:
  mutable std::mutex mutex_;
  std::map<std::string, std::uint64_t> sizes_;
};

}  // namespace example
