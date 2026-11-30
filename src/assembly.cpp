#include "assembly.hpp"

#include <dlfcn.h>

#include <iomanip>
#include <mutex>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <vector>

#include "cpp_interpreter.hpp"
#include "file_stamp.hpp"
#include "cpp_symbols.hpp"
#include "interpreter_symbols.hpp"
#include "loaded_symbols.hpp"
#include "runtime_inspection.hpp"
#include "clang/Frontend/CompilerInstance.h"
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

// Function sizes of the image last asked about. Computing them reads the whole
// symbol table, so keep the result for repeated listings of one library; it is
// recomputed when the file's identity, size or modification time changes.
struct NativeSizes {
  std::string path;
  std::optional<FileStamp> stamp;
  std::unordered_map<std::string, std::uint64_t> sizes;
};

std::uint64_t native_size(const std::string& name, std::uintptr_t address) {
  Dl_info info{};
  if (!dladdr(reinterpret_cast<void*>(address), &info) || !info.dli_fname)
    return 0;
  static std::mutex mutex;
  static NativeSizes cached;
  const auto stamp = stat_file(info.dli_fname);
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (stamp && cached.path == info.dli_fname && cached.stamp == stamp) {
      const auto found = cached.sizes.find(name);
      return found == cached.sizes.end() ? 0 : found->second;
    }
  }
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
  const auto result = found == sizes.end() ? 0 : found->second;
  if (stamp) {
    std::lock_guard<std::mutex> lock(mutex);
    cached.path = info.dli_fname;
    cached.stamp = stamp;
    cached.sizes.clear();
    cached.sizes.insert(sizes.begin(), sizes.end());
  }
  return result;
}

// LLVM passes the evaluated target (including the architecture-specific PC
// adjustment) only for direct branches/calls. Use a plain identifier as a
// placeholder: the MC printer quotes arbitrary strings containing spaces.
constexpr char branch_marker[] = "__cpp_repl_branch_target";

const char* branch_lookup(void* context, std::uint64_t value,
                          std::uint64_t* type, std::uint64_t,
                          const char** name) {
  const bool branch = *type == LLVMDisassembler_ReferenceType_In_Branch;
  *type = LLVMDisassembler_ReferenceType_InOut_None;
  *name = nullptr;
  if (!branch) return nullptr;
  *static_cast<std::optional<std::uint64_t>*>(context) = value;
  return branch_marker;
}

std::string branch_operand(std::uint64_t target, std::uintptr_t start,
                           std::uint64_t size,
                           const std::function<std::string(std::uint64_t)>& resolve) {
  std::ostringstream operand;
  operand << "0x" << std::hex << target << std::dec;
  if (target >= start && target - start < size) {
    operand << " <+" << target - start << '>';
  } else {
    const auto symbol = resolve(target);
    if (!symbol.empty()) operand << " <" << symbol << '>';
  }
  return operand.str();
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
    llvm::orc::LLJIT& jit, const std::string& linker_name,
    std::uintptr_t address, std::string& error) const {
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
  // Resolve only exact symbol starts. For native images, dladdr can return a
  // preceding unrelated symbol, so do not attach its name to an interior or
  // unexported target. For JIT code, query only names in emitted objects, once
  // per dump and only if a target cannot be resolved through the native loader.
  std::optional<std::map<std::uint64_t, std::string>> jit_names;
  const auto resolve = [&](std::uint64_t target) -> std::string {
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(static_cast<std::uintptr_t>(target)), &info)) {
      if (info.dli_sname && reinterpret_cast<std::uintptr_t>(info.dli_saddr) == target)
        return readable_symbol_name(info.dli_sname);
      return {};
    }
    if (!jit_names) {
      jit_names.emplace();
      std::vector<std::string> emitted;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& item : sizes_) emitted.push_back(item.first);
      }
      llvm::orc::SymbolLookupSet names;
      for (const auto& name : emitted)
        names.add(jit.getExecutionSession().intern(name),
                  llvm::orc::SymbolLookupFlags::WeaklyReferencedSymbol);
      if (!names.empty()) {
        const llvm::orc::JITDylibSearchOrder order{
            {&jit.getMainJITDylib(), llvm::orc::JITDylibLookupFlags::MatchAllSymbols}};
        auto symbols = jit.getExecutionSession().lookup(order, std::move(names));
        if (symbols) {
          for (const auto& item : *symbols) {
            auto name = (*item.first).str();
            const char prefix = jit.getDataLayout().getGlobalPrefix();
            if (prefix && !name.empty() && name.front() == prefix) name.erase(0, 1);
            jit_names->emplace(item.second.getAddress().getValue(), readable_symbol_name(name));
          }
        } else {
          // Missing/stale/local object symbols must not prevent disassembly.
          llvm::consumeError(symbols.takeError());
        }
      }
    }
    const auto found = jit_names->find(target);
    return found == jit_names->end() ? std::string{} : found->second;
  };
  return detail::disassemble_bytes(reinterpret_cast<std::uint8_t*>(address), size,
                                   address, resolve, error);
}

std::optional<std::string> detail::disassemble_bytes(
    std::uint8_t* bytes, std::uint64_t size, std::uintptr_t address,
    const std::function<std::string(std::uint64_t)>& resolve, std::string& error) {
  static std::once_flag init;
  std::call_once(init, [] {
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetDisassembler();
  });
  std::optional<std::uint64_t> branch_target;
  std::unique_ptr<void, decltype(&LLVMDisasmDispose)> decoder(
      LLVMCreateDisasmCPUFeatures(llvm::sys::getProcessTriple().c_str(),
          llvm::sys::getHostCPUName().str().c_str(), "", &branch_target, 0, nullptr, branch_lookup),
      &LLVMDisasmDispose);
  if (!decoder) {
    error = "no disassembler for the current target";
    return std::nullopt;
  }
  LLVMSetDisasmOptions(decoder.get(), LLVMDisassembler_Option_PrintImmHex);
  std::ostringstream out;
  out << "Address: 0x" << std::hex << address << std::dec
      << " (" << size << " bytes)\n";
  for (std::uint64_t offset = 0; offset < size;) {
    branch_target.reset();
    char instruction[1024]{};
    auto length = LLVMDisasmInstruction(decoder.get(), bytes + offset, size - offset,
                                        address + offset, instruction, sizeof(instruction));
    out << "  0x" << std::hex << address + offset << " <+" << std::dec << offset << ">:";
    if (length) {
      std::string rendered(instruction);
      if (branch_target) {
        const auto pos = rendered.find(branch_marker);
        if (pos != std::string::npos)
          rendered.replace(pos, sizeof(branch_marker) - 1,
                           branch_operand(*branch_target, address, size, resolve));
      }
      out << rendered << '\n';
    } else {
      out << "\t.byte 0x" << std::hex << std::setw(2) << std::setfill('0')
          << static_cast<unsigned>(bytes[offset]) << "\n";
      length = 1;
    }
    offset += length;
  }
  return out.str();
}

std::optional<std::string> CppInterpreter::symbol_assembly(
    const std::string& name, std::string& error) {
  error.clear();
  auto symbols = describe_symbols(interp_->getASTContext(), name,
                                  &interp_->getCompilerInstance()->getSema());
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
    const auto result = assembly_->disassemble(jit_, jit_.mangle(code), address->getValue(), reason);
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
