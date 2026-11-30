#include "value_format.hpp"

#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>
#include <string_view>

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/RecordLayout.h"
#include "clang/AST/Type.h"
#include "definition_shadowing.hpp"
#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"

namespace example {

namespace {

// ---------------------------------------------------------------------------
// Memory access that cannot fault: the kernel validates the source of write().

std::size_t safe_read(const void* address, void* buffer, std::size_t size) {
  struct Probe {
    int fds[2] = {-1, -1};
    Probe() {
      if (pipe(fds) != 0) {
        fds[0] = fds[1] = -1;
        return;
      }
      for (const int fd : fds) {
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        fcntl(fd, F_SETFD, FD_CLOEXEC);
      }
    }
    ~Probe() {
      if (fds[0] >= 0) close(fds[0]);
      if (fds[1] >= 0) close(fds[1]);
    }
  };
  static Probe probe;
  if (probe.fds[0] < 0 || address == nullptr || reinterpret_cast<std::uintptr_t>(address) < 4096)
    return 0;
  std::size_t done = 0;
  while (done < size) {
    const std::size_t chunk = std::min<std::size_t>(size - done, 4096);
    const ssize_t written =
        write(probe.fds[1], static_cast<const char*>(address) + done, chunk);
    if (written <= 0) break;
    std::size_t drained = 0;
    while (drained < static_cast<std::size_t>(written)) {
      const ssize_t count = read(probe.fds[0], static_cast<char*>(buffer) + done + drained,
                                 static_cast<std::size_t>(written) - drained);
      if (count <= 0) return done + drained;
      drained += static_cast<std::size_t>(count);
    }
    done += drained;
    if (static_cast<std::size_t>(written) < chunk) break;
  }
  return done;
}

bool readable(const void* address, std::size_t size) {
  char byte;
  if (size == 0) size = 1;
  return safe_read(address, &byte, 1) == 1 &&
         safe_read(static_cast<const char*>(address) + size - 1, &byte, 1) == 1;
}

// ---------------------------------------------------------------------------
// The compiled helpers walk containers through user-visible APIs. A damaged
// container can still fault inside them, so they run behind a handler of
// their own that unwinds to the caller; it does not depend on any other
// crash guard being installed, and restores whatever handlers were present.

using PrinterFn = void (*)(const void* object, void* sink);

sigjmp_buf* g_fault_jump = nullptr;

void fault_handler(int) {
  if (g_fault_jump) siglongjmp(*g_fault_jump, 1);
}

bool call_printer(PrinterFn function, const void* object, void* sink) {
  const int signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE};
  struct sigaction action;
  std::memset(&action, 0, sizeof(action));
  action.sa_handler = fault_handler;
  sigemptyset(&action.sa_mask);
  action.sa_flags = SA_NODEFER;
  struct sigaction previous_actions[4];
  for (int index = 0; index < 4; ++index) sigaction(signals[index], &action, &previous_actions[index]);
  sigjmp_buf jump;
  sigjmp_buf* previous_jump = g_fault_jump;
  g_fault_jump = &jump;
  volatile bool ok = true;
  if (sigsetjmp(jump, 1) == 0) {
    function(object, sink);
  } else {
    ok = false;
  }
  g_fault_jump = previous_jump;
  for (int index = 0; index < 4; ++index) sigaction(signals[index], &previous_actions[index], nullptr);
  return ok;
}

// ---------------------------------------------------------------------------
// Text helpers

template <class Number>
std::string native_floating(Number number) {
  std::ostringstream text;
  text.precision(std::numeric_limits<Number>::max_digits10);
  text << number;
  std::string data = text.str();
  if (data.find_first_of(".eEinfNaINF") == std::string::npos) data += ".0";
  return data;
}

std::string hex_address(const void* pointer) {
  std::ostringstream text;
  text << "0x" << std::hex << reinterpret_cast<std::uintptr_t>(pointer);
  return text.str();
}

void append_utf8(std::string& out, std::uint32_t code) {
  if (code < 0x80) {
    out += static_cast<char>(code);
  } else if (code < 0x800) {
    out += static_cast<char>(0xC0 | (code >> 6));
    out += static_cast<char>(0x80 | (code & 0x3F));
  } else if (code < 0x10000) {
    out += static_cast<char>(0xE0 | (code >> 12));
    out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (code & 0x3F));
  } else {
    out += static_cast<char>(0xF0 | (code >> 18));
    out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (code & 0x3F));
  }
}

// One code unit inside a quoted literal. `width` is the size of a unit in bytes.
void append_escaped(std::string& out, std::uint32_t code, char quote, int width) {
  switch (code) {
    case '\\': out += "\\\\"; return;
    case '\n': out += "\\n"; return;
    case '\t': out += "\\t"; return;
    case '\r': out += "\\r"; return;
    case '\0': out += "\\0"; return;
    default: break;
  }
  if (code == static_cast<std::uint32_t>(quote)) {
    out += '\\';
    out += quote;
  } else if (code >= 32 && code < 127) {
    out += static_cast<char>(code);
  } else if (width == 1 && code >= 0x80) {
    out += static_cast<char>(code);  // keep UTF-8 bytes of narrow strings intact
  } else if (code >= 0x80 && code <= 0x10FFFF && width > 1 &&
             !(code >= 0xD800 && code < 0xE000)) {
    append_utf8(out, code);
  } else {
    std::ostringstream text;
    text << "\\x" << std::hex << code;
    out += text.str();
  }
}

// prefix: 0 none, 1 L, 2 u8, 3 u, 4 U
const char* literal_prefix(int prefix) {
  static const char* const names[] = {"", "L", "u8", "u", "U"};
  return names[prefix];
}

int char_prefix(clang::QualType type) {
  const auto* builtin = type.getCanonicalType()->getAs<clang::BuiltinType>();
  if (!builtin) return -1;
  switch (builtin->getKind()) {
    case clang::BuiltinType::Char_S:
    case clang::BuiltinType::Char_U:
    case clang::BuiltinType::SChar:
    case clang::BuiltinType::UChar: return 0;
    case clang::BuiltinType::WChar_S:
    case clang::BuiltinType::WChar_U: return 1;
    case clang::BuiltinType::Char8: return 2;
    case clang::BuiltinType::Char16: return 3;
    case clang::BuiltinType::Char32: return 4;
    default: return -1;
  }
}

// ---------------------------------------------------------------------------
// Standard library types the compiled helpers know how to walk.

enum class StdKind {
  None, String, Sequence, Map, Pair, Tuple, Optional, Variant, UniquePtr, SharedPtr,
  WeakPtr, Wrapper, Atomic, Complex, Bitset, Function, Monostate
};

void flatten(const clang::TemplateArgument& argument, std::vector<clang::QualType>& out) {
  if (argument.getKind() == clang::TemplateArgument::Type) {
    out.push_back(argument.getAsType().getCanonicalType());
  } else if (argument.getKind() == clang::TemplateArgument::Pack) {
    for (const auto& element : argument.pack_elements()) flatten(element, out);
  }
}

std::vector<clang::QualType> type_arguments(const clang::CXXRecordDecl* record) {
  std::vector<clang::QualType> result;
  if (const auto* specialization =
          llvm::dyn_cast_or_null<clang::ClassTemplateSpecializationDecl>(record)) {
    const auto& arguments = specialization->getTemplateArgs();
    for (unsigned index = 0; index < arguments.size(); ++index)
      flatten(arguments.get(index), result);
  }
  return result;
}

StdKind std_kind(const clang::CXXRecordDecl* record) {
  if (!record || !record->getIdentifier() || !record->getDeclContext()->isStdNamespace() ||
      !record->hasDefinition())
    return StdKind::None;
  const llvm::StringRef name = record->getName();
  const auto arguments = type_arguments(record);
  if (name == "monostate") return StdKind::Monostate;
  if (!llvm::isa<clang::ClassTemplateSpecializationDecl>(record)) return StdKind::None;
  if (name == "basic_string" || name == "basic_string_view") {
    return !arguments.empty() && char_prefix(arguments[0]) >= 0 ? StdKind::String : StdKind::None;
  }
  for (const char* sequence :
       {"vector", "deque", "list", "forward_list", "array", "set", "multiset", "unordered_set",
        "unordered_multiset", "initializer_list", "span"}) {
    if (name == sequence) return arguments.empty() ? StdKind::None : StdKind::Sequence;
  }
  for (const char* map : {"map", "multimap", "unordered_map", "unordered_multimap"}) {
    if (name == map) return arguments.size() < 2 ? StdKind::None : StdKind::Map;
  }
  if (name == "pair") return arguments.size() == 2 ? StdKind::Pair : StdKind::None;
  if (name == "tuple") return StdKind::Tuple;
  if (name == "optional") return arguments.size() == 1 ? StdKind::Optional : StdKind::None;
  if (name == "variant") return arguments.empty() ? StdKind::None : StdKind::Variant;
  if (name == "unique_ptr") return arguments.empty() ? StdKind::None : StdKind::UniquePtr;
  if (name == "shared_ptr") return arguments.empty() ? StdKind::None : StdKind::SharedPtr;
  if (name == "weak_ptr") return StdKind::WeakPtr;
  if (name == "reference_wrapper") return arguments.empty() ? StdKind::None : StdKind::Wrapper;
  if (name == "atomic") return arguments.empty() ? StdKind::None : StdKind::Atomic;
  if (name == "complex") return arguments.empty() ? StdKind::None : StdKind::Complex;
  if (name == "bitset") return StdKind::Bitset;
  if (name == "function") return StdKind::Function;
  return StdKind::None;
}

// Types whose values the compiled helper hands back to the formatter.
std::vector<clang::QualType> std_components(const clang::CXXRecordDecl* record, StdKind kind) {
  auto arguments = type_arguments(record);
  switch (kind) {
    case StdKind::Sequence: case StdKind::Optional: case StdKind::Wrapper:
    case StdKind::Atomic: case StdKind::Complex:
      arguments.resize(1);
      return arguments;
    case StdKind::Map: case StdKind::Pair:
      arguments.resize(2);
      return arguments;
    case StdKind::Tuple: case StdKind::Variant: return arguments;
    case StdKind::UniquePtr: case StdKind::SharedPtr:
      arguments.resize(1);
      if (arguments[0]->isArrayType() || arguments[0]->isVoidType() ||
          arguments[0]->isFunctionType() || arguments[0]->isIncompleteType())
        arguments.clear();
      return arguments;
    default: return {};
  }
}

clang::QualType canonical(clang::QualType type) {
  return type.getCanonicalType().getUnqualifiedType();
}

std::string spell(clang::ASTContext& context, clang::QualType type) {
  clang::PrintingPolicy policy(context.getPrintingPolicy());
  policy.FullyQualifiedName = true;
  policy.SuppressDefaultTemplateArgs = true;
  // A redefined type is named by its version namespace; the plain name would
  // find the newest definition instead.
  policy.SuppressInlineNamespace = 0;
  return canonical(type).getAsString(policy);
}

bool spellable(const std::string& name) {
  for (const char* bad : {"(anonymous", "(lambda", "(unnamed", "<dependent", "(unknown"}) {
    if (name.find(bad) != std::string::npos) return false;
  }
  return true;
}

void collect_std_types(clang::ASTContext& context, clang::QualType type,
                       std::set<const void*>& seen, std::vector<clang::QualType>& out,
                       int level) {
  type = canonical(type);
  if (level > 8 || !seen.insert(type.getAsOpaquePtr()).second) return;
  if (const auto* array = context.getAsArrayType(type)) {
    collect_std_types(context, array->getElementType(), seen, out, level + 1);
    return;
  }
  const clang::RecordDecl* record = type->getAsRecordDecl();
  if (!record || !record->getDefinition()) return;
  const auto* cxx = llvm::dyn_cast<clang::CXXRecordDecl>(record);
  const StdKind kind = std_kind(cxx);
  if (kind != StdKind::None && kind != StdKind::Monostate) {
    out.push_back(type);
    for (const auto component : std_components(cxx, kind))
      collect_std_types(context, component, seen, out, level + 1);
    return;
  }
  if (cxx && cxx->isLambda()) return;
  for (const auto* field : record->fields())
    collect_std_types(context, field->getType(), seen, out, level + 1);
  if (cxx) {
    for (const auto& base : cxx->bases()) collect_std_types(context, base.getType(), seen, out, level + 1);
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// The formatter. One Impl per printed value; compiled helpers receive it as
// their opaque sink.

struct ValueRuntime::Impl {
  ValueRuntime& runtime;
  clang::ASTContext& context;
  std::string out;
  bool truncated = false;
  std::size_t depth = 0;

  explicit Impl(ValueRuntime& owner) : runtime(owner), context(owner.context_) {}

  std::size_t string_limit() const {
    return std::min<std::size_t>(std::max<std::size_t>(runtime.options_.elements * 4, 16), 4096);
  }

  void put(std::string_view text) {
    if (truncated) return;
    const std::size_t room = runtime.options_.characters;
    if (out.size() + text.size() > room) {
      out.append(text.substr(0, room > out.size() ? room - out.size() : 0));
      out += "...";
      truncated = true;
      return;
    }
    out.append(text);
  }

  bool need_room(std::size_t index) const {
    return index < runtime.options_.elements && !truncated;
  }

  // -- scalars ---------------------------------------------------------------

  bool read(const void* address, void* buffer, std::size_t size) {
    return safe_read(address, buffer, size) == size;
  }

  std::string character_literal(std::uint32_t code, int prefix) {
    std::string text = literal_prefix(prefix);
    text += '\'';
    if (prefix == 0 && code >= 0x80)
      text += "\\x" + llvm::utohexstr(code & 0xFF, true);
    else
      append_escaped(text, code, '\'', prefix == 0 ? 1 : 4);
    text += '\'';
    return text;
  }

  void print_integral(clang::QualType type, const llvm::APInt& value) {
    type = canonical(type);
    if (const auto* declaration = llvm::dyn_cast_or_null<clang::EnumDecl>(type->getAsTagDecl())) {
      print_enumerator(*declaration, value);
      return;
    }
    const auto* builtin = type->getAs<clang::BuiltinType>();
    if (builtin && builtin->getKind() == clang::BuiltinType::Bool) {
      put(value.isZero() ? "false" : "true");
      return;
    }
    const bool is_signed = type->isSignedIntegerType();
    put(llvm::toString(value, 10, is_signed));
    const int prefix = builtin && builtin->getKind() != clang::BuiltinType::SChar &&
                               builtin->getKind() != clang::BuiltinType::UChar
                           ? char_prefix(type)
                           : -1;
    if (prefix >= 0 && value.getActiveBits() <= 32) {
      put(" ");
      put(character_literal(static_cast<std::uint32_t>(value.getZExtValue()), prefix));
    }
  }

  void print_enumerator(const clang::EnumDecl& declaration, const llvm::APInt& raw) {
    const clang::QualType underlying = declaration.getIntegerType();
    const bool is_signed = !underlying.isNull() && underlying->isSignedIntegerType();
    const llvm::APSInt value(raw, !is_signed);
    if (declaration.getIdentifier() && declaration.getName() == "byte" &&
        declaration.getDeclContext()->isStdNamespace()) {
      std::ostringstream text;
      text << "0x" << std::hex << std::setw(2) << std::setfill('0') << raw.getZExtValue();
      put(text.str());
      return;
    }
    for (const auto* enumerator : declaration.enumerators()) {
      if (llvm::APSInt::compareValues(enumerator->getInitVal(), value) != 0) continue;
      std::string name = enumerator->getNameAsString();
      if (declaration.isScoped() && declaration.getIdentifier())
        name = declaration.getNameAsString() + "::" + name;
      put(name);
      return;
    }
    std::string name = declaration.getIdentifier() ? declaration.getNameAsString() : "enum";
    put("(" + name + ")" + llvm::toString(raw, 10, is_signed));
  }

  void print_floating(clang::QualType type, const unsigned char* bytes, std::size_t size) {
    const auto kind = type->getAs<clang::BuiltinType>()->getKind();
    if (kind == clang::BuiltinType::Float && size == sizeof(float)) {
      float number;
      std::memcpy(&number, bytes, sizeof(number));
      put(native_floating(number));
    } else if (kind == clang::BuiltinType::Double && size == sizeof(double)) {
      double number;
      std::memcpy(&number, bytes, sizeof(number));
      put(native_floating(number));
    } else if (kind == clang::BuiltinType::LongDouble && size == sizeof(long double)) {
      long double number = 0;
      std::memcpy(&number, bytes, std::min(sizeof(number), size));
      put(native_floating(number));
    } else {
      const llvm::fltSemantics& semantics = context.getFloatTypeSemantics(type);
      const unsigned bits = llvm::APFloat::getSizeInBits(semantics);
      std::vector<std::uint64_t> words((bits + 63) / 64, 0);
      std::memcpy(words.data(), bytes, std::min<std::size_t>(size, words.size() * 8));
      llvm::SmallString<64> text;
      llvm::APFloat(semantics, llvm::APInt(bits, words)).toString(text);
      put(std::string(text.str()));
    }
  }

  llvm::APInt integer_from(const unsigned char* bytes, std::size_t size, unsigned bits) {
    std::vector<std::uint64_t> words((std::max<std::size_t>(size, 1) + 7) / 8, 0);
    std::memcpy(words.data(), bytes, size);
    return llvm::APInt(bits, words);
  }

  // -- dispatch --------------------------------------------------------------

  void print(clang::QualType type, const void* address) {
    if (truncated) return;
    if (type->isReferenceType()) {
      const void* target = nullptr;
      if (!read(address, &target, sizeof(target))) return put("<unreadable>");
      type = type.getNonReferenceType();
      address = target;
    }
    type = canonical(type);
    if (const auto* atomic = type->getAs<clang::AtomicType>()) type = canonical(atomic->getValueType());
    if (type->isFunctionType()) return put("<function> " + hex_address(address));
    if (type->isVoidType()) return put("void");
    const auto size = static_cast<std::size_t>(context.getTypeSizeInChars(type).getQuantity());
    unsigned char scalar[64];
    if (type->isNullPtrType()) return put("nullptr");
    if (const auto* builtin = type->getAs<clang::BuiltinType>()) {
      if (size > sizeof(scalar) || !read(address, scalar, size)) return put("<unreadable>");
      if (builtin->isFloatingPoint()) return print_floating(type, scalar, size);
      if (builtin->isInteger())
        return print_integral(type, integer_from(scalar, size, static_cast<unsigned>(size * 8)));
      return put("<unsupported builtin>");
    }
    if (type->isEnumeralType()) {
      if (size > sizeof(scalar) || !read(address, scalar, size)) return put("<unreadable>");
      return print_integral(type, integer_from(scalar, size, static_cast<unsigned>(size * 8)));
    }
    if (const auto* bit_int = type->getAs<clang::BitIntType>()) {
      if (size > sizeof(scalar) || !read(address, scalar, size)) return put("<unreadable>");
      const llvm::APInt value = integer_from(scalar, size, bit_int->getNumBits());
      return put(llvm::toString(value, 10, bit_int->isSigned()));
    }
    if (type->isPointerType()) return print_pointer(type, address);
    if (const auto* member = type->getAs<clang::MemberPointerType>())
      return print_member_pointer(*member, address);
    if (context.getAsConstantArrayType(type)) return print_array(type, address);
    if (context.getAsArrayType(type)) return put("<array of unknown size>");
    if (const auto* complex = type->getAs<clang::ComplexType>()) {
      const auto element = complex->getElementType();
      const auto step = static_cast<std::size_t>(context.getTypeSizeInChars(element).getQuantity());
      print(element, address);
      put(" + ");
      print(element, static_cast<const char*>(address) + step);
      return put("i");
    }
    if (const auto* vector = type->getAs<clang::VectorType>()) {
      const auto element = vector->getElementType();
      const auto step = static_cast<std::size_t>(context.getTypeSizeInChars(element).getQuantity());
      put("{");
      for (unsigned index = 0; index < vector->getNumElements(); ++index) {
        if (!need_room(index)) {
          put(", … +" + std::to_string(vector->getNumElements() - index) + " more");
          break;
        }
        if (index) put(", ");
        print(element, static_cast<const char*>(address) + index * step);
      }
      return put("}");
    }
    if (type->isRecordType()) return print_record(type, address);
    put("<" + type.getAsString() + ">");
  }

  void print_child(clang::QualType type, const void* address) {
    ++depth;
    print(type, address);
    --depth;
  }

  // -- strings and pointers --------------------------------------------------

  // Reads a NUL-terminated string of `width`-byte units. Returns false when
  // the memory is unreadable before a terminator and the limit.
  bool read_units(const void* address, int width, std::size_t limit, std::vector<std::uint32_t>& units,
                  bool& terminated, bool bounded_by_array = false) {
    std::vector<unsigned char> bytes(limit * width);
    const std::size_t count = safe_read(address, bytes.data(), bytes.size()) / width;
    terminated = false;
    for (std::size_t index = 0; index < count; ++index) {
      std::uint32_t unit = 0;
      std::memcpy(&unit, bytes.data() + index * width, width);
      if (unit == 0) {
        terminated = true;
        return true;
      }
      units.push_back(unit);
    }
    return count == limit || bounded_by_array;
  }

  void put_units(const std::vector<std::uint32_t>& units, int prefix, int width, bool more) {
    std::string text = literal_prefix(prefix);
    text += '"';
    for (const auto unit : units) append_escaped(text, unit, '"', width);
    text += '"';
    if (more) text += "...";
    put(text);
  }

  void print_pointer(clang::QualType type, const void* address) {
    const void* pointer = nullptr;
    if (!read(address, &pointer, sizeof(pointer))) return put("<unreadable>");
    if (!pointer) return put("nullptr");
    const auto pointee = type->getPointeeType();
    const int prefix = char_prefix(pointee);
    if (prefix >= 0) {
      const int width = static_cast<int>(context.getTypeSizeInChars(pointee).getQuantity());
      std::vector<std::uint32_t> units;
      bool terminated = false;
      const std::size_t limit = string_limit();
      if (read_units(pointer, width, limit, units, terminated) && (terminated || units.size() == limit))
        return put_units(units, prefix, width, !terminated);
    }
    put(hex_address(pointer));
  }

  void print_member_pointer(const clang::MemberPointerType& type, const void* address) {
    if (type.isMemberFunctionPointer()) {
      std::uintptr_t words[2] = {0, 0};
      if (!read(address, words, sizeof(words))) return put("<unreadable>");
      return put(words[0] ? "<member function> " + hex_address(reinterpret_cast<void*>(words[0]))
                          : std::string("nullptr"));
    }
    std::ptrdiff_t offset = 0;
    if (!read(address, &offset, sizeof(offset))) return put("<unreadable>");
    if (offset == -1) return put("nullptr");
    const clang::CXXRecordDecl* record = type.getMostRecentCXXRecordDecl();
    if (record && record->hasDefinition()) {
      const auto& layout = context.getASTRecordLayout(record);
      unsigned index = 0;
      for (const auto* field : record->fields()) {
        if (layout.getFieldOffset(index++) / 8 == static_cast<std::uint64_t>(offset) &&
            field->getIdentifier()) {
          return put("&" + record->getNameAsString() + "::" + field->getNameAsString());
        }
      }
    }
    put("<member at offset " + std::to_string(offset) + ">");
  }

  void print_array(clang::QualType type, const void* address) {
    const auto* array = context.getAsConstantArrayType(type);
    const auto element = array->getElementType();
    const std::uint64_t count = array->getSize().getZExtValue();
    const auto step = static_cast<std::size_t>(context.getTypeSizeInChars(element).getQuantity());
    const int prefix = char_prefix(element);
    if (prefix >= 0 && count > 0) {
      const std::size_t limit = static_cast<std::size_t>(std::min<std::uint64_t>(count, string_limit()));
      std::vector<std::uint32_t> units;
      bool terminated = false;
      if (!read_units(address, static_cast<int>(step), limit, units, terminated, true))
        return put("<unreadable>");
      return put_units(units, prefix, static_cast<int>(step), !terminated && limit < count);
    }
    if (depth >= runtime.options_.depth) return put("{...}");
    put("{");
    ++depth;
    for (std::uint64_t index = 0; index < count; ++index) {
      if (!need_room(index)) {
        put(std::string(index ? ", " : "") + "… +" + std::to_string(count - index) + " more");
        break;
      }
      if (index) put(", ");
      print(element, static_cast<const char*>(address) + index * step);
    }
    --depth;
    put("}");
  }

  // -- records ---------------------------------------------------------------

  void print_record(clang::QualType type, const void* address) {
    const clang::RecordDecl* record = type->getAsRecordDecl();
    if (!record || !record->getDefinition()) return put("<incomplete type>");
    const auto* cxx = llvm::dyn_cast<clang::CXXRecordDecl>(record);
    if (cxx && cxx->isLambda()) return put("<lambda>");
    const StdKind kind = std_kind(cxx);
    if (kind == StdKind::Monostate) return put("monostate");
    if (depth >= runtime.options_.depth) return put("{...}");
    if (kind != StdKind::None) {
      const auto found = runtime.printers_.find(type.getAsOpaquePtr());
      if (found != runtime.printers_.end() && found->second) {
        const auto size = static_cast<std::size_t>(context.getTypeSizeInChars(type).getQuantity());
        if (!readable(address, size)) return put("<unreadable>");
        const std::size_t mark = out.size();
        if (!call_printer(reinterpret_cast<PrinterFn>(found->second), address, this)) {
          out.resize(std::min(out.size(), mark));
          put("<fault while printing>");
        }
        return;
      }
    }
    if (kind != StdKind::None) {
      // No helper could be built for this type; its members are library internals.
      return put("<" + type.getAsString(context.getPrintingPolicy()) + " at " + hex_address(address) +
                 ">");
    }
    print_fields(*record, cxx, address);
  }

  void print_fields(const clang::RecordDecl& record, const clang::CXXRecordDecl* cxx,
                    const void* address) {
    const auto& layout = context.getASTRecordLayout(&record);
    const char* base_address = static_cast<const char*>(address);
    bool first = true;
    auto separator = [&] {
      if (!first) put(", ");
      first = false;
    };
    put("{");
    ++depth;
    if (cxx) {
      for (const auto& base : cxx->bases()) {
        const auto* declaration = base.getType()->getAsCXXRecordDecl();
        if (!declaration || declaration->isEmpty()) continue;
        separator();
        put("<" + declaration->getNameAsString() + "> = ");
        const auto offset = base.isVirtual() ? layout.getVBaseClassOffset(declaration)
                                             : layout.getBaseClassOffset(declaration);
        print(base.getType(), base_address + offset.getQuantity());
      }
    }
    unsigned index = 0;
    for (const auto* field : record.fields()) {
      const std::uint64_t bit_offset = layout.getFieldOffset(index++);
      if (field->isUnnamedBitField()) continue;
      separator();
      if (field->getIdentifier()) put(field->getNameAsString() + " = ");
      if (field->isBitField()) {
        print_bit_field(*field, base_address, bit_offset);
      } else {
        print(field->getType(), base_address + bit_offset / 8);
      }
      if (truncated) break;
    }
    --depth;
    put("}");
  }

  void print_bit_field(const clang::FieldDecl& field, const char* base, std::uint64_t bit_offset) {
    const unsigned width = field.getBitWidthValue();
    const unsigned shift = bit_offset % 8;
    const std::size_t count = (shift + width + 7) / 8;
    unsigned char bytes[16] = {};
    if (count > sizeof(bytes) || !read(base + bit_offset / 8, bytes, count)) return put("<unreadable>");
    llvm::APInt value = integer_from(bytes, count, static_cast<unsigned>(count * 8));
    value.lshrInPlace(shift);
    value = value.trunc(width);
    const auto type = canonical(field.getType());
    // A signed field keeps its sign; widen to the declared type's width for printing.
    if (type->isSignedIntegerType() && width > 0) {
      print_integral(type, value.sext(std::max<unsigned>(width, 1)));
    } else {
      print_integral(type, value);
    }
  }
};

// ---------------------------------------------------------------------------
// Compiled helpers for standard types. The formatter hands out the sink; the
// helper calls back through these functions.

namespace {

using Sink = ValueRuntime::Impl;

void value_host_text(void* sink, const char* text, unsigned long size) {
  static_cast<Sink*>(sink)->put(std::string_view(text, size));
}
int value_host_more(void* sink, unsigned long index) {
  return static_cast<Sink*>(sink)->need_room(index) ? 1 : 0;
}
void value_host_rest(void* sink, unsigned long printed, unsigned long remaining) {
  static_cast<Sink*>(sink)->put(std::string(printed ? ", " : "") + "… +" +
                                std::to_string(remaining) + " more");
}
void value_host_child(void* sink, const void* type, const void* address) {
  static_cast<Sink*>(sink)->print_child(clang::QualType::getFromOpaquePtr(type), address);
}
void value_host_chars(void* sink, const void* data, unsigned long size, int width, int prefix) {
  auto* impl = static_cast<Sink*>(sink);
  const std::size_t limit = std::min<std::size_t>(size, impl->string_limit());
  std::vector<unsigned char> bytes(limit * width);
  const std::size_t count = safe_read(data, bytes.data(), bytes.size()) / width;
  if (count < limit) return impl->put("<unreadable>");
  std::vector<std::uint32_t> units;
  for (std::size_t index = 0; index < count; ++index) {
    std::uint32_t unit = 0;
    std::memcpy(&unit, bytes.data() + index * width, width);
    units.push_back(unit);
  }
  impl->put_units(units, prefix, width, limit < size);
}
void value_host_pointer(void* sink, const void* pointer) {
  static_cast<Sink*>(sink)->put(pointer ? hex_address(pointer) : std::string("nullptr"));
}
void value_host_number(void* sink, long long number) {
  static_cast<Sink*>(sink)->put(std::to_string(number));
}

std::string pointer_literal(const void* pointer) {
  std::ostringstream text;
  text << "0x" << std::hex << reinterpret_cast<std::uintptr_t>(pointer) << "UL";
  return text.str();
}

std::string type_literal(clang::QualType type) {
  return "(const void*)" + pointer_literal(canonical(type).getAsOpaquePtr());
}

std::string function_preamble() {
  std::ostringstream text;
  text << "  typedef void (*__Tx)(void*, const char*, unsigned long);\n"
       << "  typedef int (*__Mr)(void*, unsigned long);\n"
       << "  typedef void (*__Rs)(void*, unsigned long, unsigned long);\n"
       << "  typedef void (*__Ch)(void*, const void*, const void*);\n"
       << "  typedef void (*__Cs)(void*, const void*, unsigned long, int, int);\n"
       << "  typedef void (*__Pt)(void*, const void*);\n"
       << "  typedef void (*__Nm)(void*, long long);\n"
       << "  __Tx __text = (__Tx)" << pointer_literal(reinterpret_cast<const void*>(&value_host_text)) << ";\n"
       << "  __Mr __more = (__Mr)" << pointer_literal(reinterpret_cast<const void*>(&value_host_more)) << ";\n"
       << "  __Rs __rest = (__Rs)" << pointer_literal(reinterpret_cast<const void*>(&value_host_rest)) << ";\n"
       << "  __Ch __child = (__Ch)" << pointer_literal(reinterpret_cast<const void*>(&value_host_child)) << ";\n"
       << "  __Cs __chars = (__Cs)" << pointer_literal(reinterpret_cast<const void*>(&value_host_chars)) << ";\n"
       << "  __Pt __ptr = (__Pt)" << pointer_literal(reinterpret_cast<const void*>(&value_host_pointer)) << ";\n"
       << "  __Nm __num = (__Nm)" << pointer_literal(reinterpret_cast<const void*>(&value_host_number)) << ";\n";
  return text.str();
}

std::string text_call(const std::string& text) {
  std::string escaped;
  for (const char c : text) {
    if (c == '"' || c == '\\') escaped += '\\';
    escaped += c;
  }
  return "__text(__s, \"" + escaped + "\", " + std::to_string(text.size()) + ");";
}

std::string child_call(clang::QualType type, const std::string& expression) {
  return "__child(__s, " + type_literal(type) + ", (const void*)__builtin_addressof(" + expression +
         "));";
}

// C++ source of the function `name` that prints a value of `type`, or "" when
// the type cannot be spelled or has no helper.
std::string generate_printer(clang::ASTContext& context, clang::QualType type,
                             const std::string& name) {
  const auto* record = type->getAsCXXRecordDecl();
  const StdKind kind = std_kind(record);
  if (kind == StdKind::None || kind == StdKind::Monostate) return "";
  const std::string spelled = spell(context, type);
  if (!spellable(spelled)) return "";
  const auto arguments = type_arguments(record);
  const auto components = std_components(record, kind);
  std::ostringstream body;
  switch (kind) {
    case StdKind::String: {
      const int width =
          static_cast<int>(context.getTypeSizeInChars(arguments[0]).getQuantity());
      body << "  __chars(__s, (const void*)__v.data(), (unsigned long)__v.size(), " << width
           << ", " << char_prefix(arguments[0]) << ");\n";
      break;
    }
    case StdKind::Sequence: {
      const bool is_bool = record->getName() == "vector" && arguments[0]->isBooleanType();
      const bool sized = record->getName() != "forward_list";
      if (!components.empty() && !spellable(spell(context, components[0]))) return "";
      body << "  unsigned long __n = 0;\n  " << text_call("{") << "\n"
           << "  auto __it = __v.begin();\n"
           << "  for (; __it != __v.end(); ++__it) {\n"
           << "    if (!__more(__s, __n)) break;\n"
           << "    if (__n) " << text_call(", ") << "\n";
      if (is_bool) {
        body << "    bool __b = *__it; " << child_call(arguments[0], "__b") << "\n";
      } else {
        body << "    auto&& __e = *__it; " << child_call(arguments[0], "__e") << "\n";
      }
      body << "    ++__n;\n  }\n";
      if (sized) {
        body << "  if (__it != __v.end()) __rest(__s, __n, (unsigned long)__v.size() - __n);\n";
      } else {
        body << "  { unsigned long __r = 0; for (; __it != __v.end() && __r < 1000000; ++__it) ++__r;\n"
             << "    if (__r) __rest(__s, __n, __r); }\n";
      }
      body << "  " << text_call("}") << "\n";
      break;
    }
    case StdKind::Map:
      body << "  unsigned long __n = 0;\n  " << text_call("{") << "\n"
           << "  auto __it = __v.begin();\n"
           << "  for (; __it != __v.end(); ++__it) {\n"
           << "    if (!__more(__s, __n)) break;\n"
           << "    if (__n) " << text_call(", ") << "\n"
           << "    auto&& __e = *__it;\n"
           << "    " << child_call(arguments[0], "__e.first") << " " << text_call(": ") << " "
           << child_call(arguments[1], "__e.second") << "\n"
           << "    ++__n;\n  }\n"
           << "  if (__it != __v.end()) __rest(__s, __n, (unsigned long)__v.size() - __n);\n"
           << "  " << text_call("}") << "\n";
      break;
    case StdKind::Pair:
      body << "  " << text_call("(") << " " << child_call(arguments[0], "__v.first") << " "
           << text_call(", ") << " " << child_call(arguments[1], "__v.second") << " "
           << text_call(")") << "\n";
      break;
    case StdKind::Tuple:
      body << "  " << text_call("(") << "\n";
      for (std::size_t index = 0; index < arguments.size(); ++index) {
        if (index) body << "  " << text_call(", ") << "\n";
        body << "  " << child_call(arguments[index], "std::get<" + std::to_string(index) + ">(__v)")
             << "\n";
      }
      body << "  " << text_call(")") << "\n";
      break;
    case StdKind::Optional:
      body << "  if (__v.has_value()) { " << text_call("optional(") << " "
           << child_call(arguments[0], "*__v") << " " << text_call(")") << " } else { "
           << text_call("nullopt") << " }\n";
      break;
    case StdKind::Variant:
      body << "  switch (__v.index()) {\n";
      for (std::size_t index = 0; index < arguments.size(); ++index) {
        body << "  case " << index << ": " << text_call("variant#" + std::to_string(index) + "(")
             << " " << child_call(arguments[index], "std::get<" + std::to_string(index) + ">(__v)")
             << " " << text_call(")") << " break;\n";
      }
      body << "  default: " << text_call("valueless variant") << "\n  }\n";
      break;
    case StdKind::UniquePtr:
    case StdKind::SharedPtr: {
      const bool shared = kind == StdKind::SharedPtr;
      body << "  " << text_call(shared ? "shared_ptr(" : "unique_ptr(") << "\n"
           << "  const void* __p = (const void*)__v.get(); __ptr(__s, __p);\n";
      if (!components.empty()) {
        body << "  if (__p) { " << text_call(" -> ") << " __child(__s, " << type_literal(components[0])
             << ", __p); }\n";
      }
      if (shared) {
        body << "  " << text_call(", use_count=") << " __num(__s, (long long)__v.use_count());\n";
      }
      body << "  " << text_call(")") << "\n";
      break;
    }
    case StdKind::WeakPtr:
      body << "  if (__v.expired()) { " << text_call("weak_ptr(expired)") << " } else { "
           << text_call("weak_ptr(use_count=") << " __num(__s, (long long)__v.use_count()); "
           << text_call(")") << " }\n";
      break;
    case StdKind::Wrapper:
      body << "  " << child_call(arguments[0], "__v.get()") << "\n";
      break;
    case StdKind::Atomic: {
      const std::string element = spell(context, arguments[0]);
      if (!spellable(element)) return "";
      body << "  " << element << " __t = __v.load(); " << child_call(arguments[0], "__t") << "\n";
      break;
    }
    case StdKind::Complex:
      body << "  auto __re = __v.real(); auto __im = __v.imag();\n  "
           << child_call(arguments[0], "__re") << " " << text_call(" + ") << " "
           << child_call(arguments[0], "__im") << " " << text_call("i") << "\n";
      break;
    case StdKind::Bitset:
      body << "  { unsigned long __total = (unsigned long)__v.size(); char __b[1];\n"
           << "    for (unsigned long __i = 0; __i < __total; ++__i) {\n"
           << "      if (!__more(__s, __i)) { __rest(__s, __i, __total - __i); break; }\n"
           << "      __b[0] = __v.test(__total - 1 - __i) ? '1' : '0'; __text(__s, __b, 1);\n"
           << "    } }\n";
      break;
    case StdKind::Function:
      body << "  if (__v) { " << text_call("function(set)") << " } else { "
           << text_call("function(empty)") << " }\n";
      break;
    default: return "";
  }
  std::ostringstream text;
  text << "extern \"C\" void " << name << "(const void* __o, void* __s) {\n"
       << function_preamble() << "  typedef " << spelled << " __T;\n"
       << "  const __T& __v = *static_cast<const __T*>(__o);\n"
       << "  try {\n"
       << body.str() << "  } catch (...) { " << text_call("<exception>") << " }\n}\n";
  return text.str();
}

}  // namespace

// ---------------------------------------------------------------------------

ValueRuntime::ValueRuntime(clang::ASTContext& context, clang::CompilerInstance& compiler,
                           Compiler compile)
    : context_(context), compiler_(compiler), compile_(std::move(compile)) {
  register_value_runtime(compiler_, this);
}

ValueRuntime::~ValueRuntime() { unregister_value_runtime(compiler_); }

void ValueRuntime::set_limits(std::size_t depth, std::size_t elements) {
  options_.depth = depth;
  options_.elements = elements;
}

bool ValueRuntime::formats(clang::QualType type) {
  const auto canonical_type = type.getNonReferenceType().getCanonicalType();
  return canonical_type->isRecordType() || canonical_type->isArrayType() ||
         canonical_type->isEnumeralType() || canonical_type->isAnyComplexType() ||
         canonical_type->isVectorType() || canonical_type->isMemberPointerType() ||
         canonical_type->isBitIntType();
}

std::string ValueRuntime::format(clang::QualType type, const void* address) {
  const auto value_type = canonical(type.getNonReferenceType());
  // Compile the helpers for every standard type reachable from this value
  // first; printing then only calls them.
  std::set<const void*> seen;
  std::vector<clang::QualType> needed;
  collect_std_types(context_, value_type, seen, needed, 0);
  needed.erase(std::remove_if(needed.begin(), needed.end(),
                              [&](clang::QualType candidate) {
                                return printers_.count(candidate.getAsOpaquePtr()) != 0;
                              }),
               needed.end());
  if (!needed.empty()) {
    std::string source;
    std::vector<std::string> names;
    std::vector<clang::QualType> compiled;
    for (const auto candidate : needed) {
      const std::string name = "__cpp_repl_print_" + std::to_string(printer_count_++);
      const std::string code = generate_printer(context_, candidate, name);
      if (code.empty()) {
        printers_[candidate.getAsOpaquePtr()] = nullptr;
        continue;
      }
      source += code;
      names.push_back(name);
      compiled.push_back(candidate);
    }
    std::vector<void*> addresses;
    if (!names.empty()) {
      if (compile_(source, names, addresses) && addresses.size() == names.size()) {
        for (std::size_t index = 0; index < names.size(); ++index)
          printers_[compiled[index].getAsOpaquePtr()] = addresses[index];
      } else {
        // One bad type must not take the others down with it.
        for (std::size_t index = 0; index < names.size(); ++index) {
          std::vector<void*> single;
          const std::string code = generate_printer(context_, compiled[index], names[index]);
          printers_[compiled[index].getAsOpaquePtr()] =
              compile_(code, {names[index]}, single) && single.size() == 1 ? single[0] : nullptr;
        }
      }
    }
  }
  Impl impl(*this);
  impl.print(value_type, address);
  clang::PrintingPolicy policy = context_.getPrintingPolicy();
  std::string name = unversioned_name(type.getNonReferenceType().getCanonicalType().getAsString(policy));
  if (name.empty() || name[0] != '(') name = "(" + name + ")";
  return name + " " +
         unversioned_name(impl.out) + "\n";
}

}  // namespace example
