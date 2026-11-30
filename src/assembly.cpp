#include "assembly.hpp"

#include <dlfcn.h>

#include <iomanip>
#include <sstream>

#include "cpp_interpreter.hpp"
#include "cpp_symbols.hpp"
#include "interpreter_symbols.hpp"
#include "runtime_inspection.hpp"
#include "clang/Interpreter/Interpreter.h"
#include "llvm-c/Disassembler.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/ExecutionEngine/Orc/ObjectTransformLayer.h"
#include "llvm/Object/MachOUniversal.h"
#include "llvm/Object/MachO.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/Object/SymbolSize.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/TargetSelect.h"

namespace example {
namespace {

bool is_function(const SymbolDescription& symbol) {
  for (const auto& field : symbol.fields)
    if (field.first == "Kind") return field.second == "function" || field.second == "method";
  return false;
}

std::map<std::string, std::uint64_t> function_sizes(
    const llvm::object::ObjectFile& object) {
  std::map<std::string, std::uint64_t> result;
  for (const auto& item : llvm::object::computeSymbolSizes(object)) {
    const auto& symbol = item.first;
    auto type = symbol.getType();
    if (!type) { llvm::consumeError(type.takeError()); continue; }
    if (*type != llvm::object::SymbolRef::ST_Function || !item.second) continue;
    auto section = symbol.getSection();
    if (!section) { llvm::consumeError(section.takeError()); continue; }
    if (*section == object.section_end() || !(*section)->isText()) continue;
    auto address = symbol.getAddress();
    if (!address) { llvm::consumeError(address.takeError()); continue; }
    const auto start = (*section)->getAddress();
    const auto size = (*section)->getSize();
    if (*address < start || *address - start >= size ||
        item.second > size - (*address - start)) continue;
    auto name = symbol.getName();
    if (!name) { llvm::consumeError(name.takeError()); continue; }
    result[name->str()] = item.second;
  }
  return result;
}

std::uint64_t native_size(const std::string& name, std::uintptr_t address) {
  Dl_info info{};
  if (!dladdr(reinterpret_cast<void*>(address), &info) || !info.dli_fname)
    return 0;
  auto binary = llvm::object::createBinary(info.dli_fname);
  if (!binary) { llvm::consumeError(binary.takeError()); return 0; }
  auto* object = llvm::dyn_cast<llvm::object::ObjectFile>(binary->getBinary());
  std::unique_ptr<llvm::object::ObjectFile> slice;
  if (auto* universal = llvm::dyn_cast<llvm::object::MachOUniversalBinary>(binary->getBinary())) {
    auto selected = universal->getMachOObjectForArch(
        llvm::Triple(llvm::sys::getProcessTriple()).getArchName());
    if (!selected) { llvm::consumeError(selected.takeError()); return 0; }
    slice = std::move(*selected);
    object = slice.get();
  }
  if (!object) return 0;
  const auto sizes = function_sizes(*object);
  const auto found = sizes.find(name);
  return found == sizes.end() ? 0 : found->second;
}

}  // namespace

std::shared_ptr<AssemblyCatalog> AssemblyCatalog::attach(llvm::orc::LLJIT& jit) {
  auto catalog = std::make_shared<AssemblyCatalog>();
  jit.getObjTransformLayer().setTransform(
      [catalog](std::unique_ptr<llvm::MemoryBuffer> buffer)
          -> llvm::Expected<std::unique_ptr<llvm::MemoryBuffer>> {
        auto object = llvm::object::ObjectFile::createObjectFile(buffer->getMemBufferRef());
        if (object) {
          const auto sizes = function_sizes(**object);
          std::lock_guard<std::mutex> lock(catalog->mutex_);
          for (const auto& item : sizes) catalog->sizes_[item.first] = item.second;
        } else {
          // Inspection metadata must never prevent a valid session from running.
          llvm::consumeError(object.takeError());
        }
        return std::move(buffer);
      });
  return catalog;
}

std::optional<std::string> AssemblyCatalog::disassemble(
    const std::string& linker_name, std::uintptr_t address, std::string& error) const {
  std::uint64_t size = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = sizes_.find(linker_name);
    if (found != sizes_.end()) size = found->second;
  }
  if (!size) size = native_size(linker_name, address);
  if (!size) {
    error = "function bounds unavailable for '" + linker_name + "'";
    return std::nullopt;
  }
  static std::once_flag init;
  std::call_once(init, [] { llvm::InitializeNativeTargetDisassembler(); });
  auto* decoder = LLVMCreateDisasmCPUFeatures(llvm::sys::getProcessTriple().c_str(),
      llvm::sys::getHostCPUName().str().c_str(), "", nullptr, 0, nullptr, nullptr);
  if (!decoder) {
    error = "no disassembler for the current target";
    return std::nullopt;
  }
  LLVMSetDisasmOptions(decoder, LLVMDisassembler_Option_PrintImmHex);
  std::ostringstream out;
  out << "Address: 0x" << std::hex << address << std::dec
      << " (" << size << " bytes)\n";
  auto* bytes = reinterpret_cast<std::uint8_t*>(address);
  for (std::uint64_t offset = 0; offset < size;) {
    char instruction[1024]{};
    auto length = LLVMDisasmInstruction(decoder, bytes + offset, size - offset,
                                        address + offset, instruction, sizeof(instruction));
    out << "  0x" << std::hex << address + offset << " <+" << std::dec << offset << ">:";
    if (length) {
      out << instruction << '\n';
    } else {
      out << "\t.byte 0x" << std::hex << std::setw(2) << std::setfill('0')
          << static_cast<unsigned>(bytes[offset]) << "\n";
      length = 1;
    }
    offset += length;
  }
  LLVMDisasmDispose(decoder);
  return out.str();
}

std::optional<std::string> CppInterpreter::symbol_assembly(
    const std::string& name, std::string& error) {
  error.clear();
  auto symbols = describe_symbols(interp_->getASTContext(), name);
  if (symbols.empty()) symbols = native_symbol_details(name);
  if (symbols.empty()) {
    error = "no function or method named '" + name + "'";
    return std::nullopt;
  }
  std::ostringstream out;
  bool available = false;
  for (const auto& symbol : symbols) {
    if (!is_function(symbol) || symbol.mangled.empty()) continue;
    out << "Assembly: " << symbol.name << ' ' << symbol.type_summary << '\n';
    // User definitions are routed through hook trampolines. Show the actual
    // compiled body, and identify it explicitly even while a hook is active.
    const auto details = hooks_.symbol_details(symbol.mangled);
    const auto code = details.original_symbol.empty() ? symbol.mangled : details.original_symbol;
    out << "Code symbol: " << code << '\n';
    auto address = lookup_symbol(jit_, code);
    if (!address) {
      out << "  assembly unavailable (not emitted or unresolved): "
          << llvm::toString(address.takeError()) << "\n\n";
      continue;
    }
    std::string reason;
    const auto result = assembly_->disassemble(jit_.mangle(code), address->getValue(), reason);
    if (result) { out << *result << '\n'; available = true; }
    else out << "  assembly unavailable: " << reason << "\n\n";
  }
  if (!available) {
    error = out.str();
    if (error.empty()) error = "'" + name + "' is not a function or method";
    return std::nullopt;
  }
  return out.str();
}

}  // namespace example
