#include "ir_inspection.hpp"

#include <cctype>
#include <map>
#include <set>
#include <sstream>
#include <vector>

#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/GlobalDecl.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Interpreter/Interpreter.h"
#include "codegen_support.hpp"
#include "cpp_interpreter.hpp"
#include "cpp_symbols.hpp"
#include "execution_guard.hpp"
#include "inspection_output.hpp"
#include "interpreter_symbols.hpp"
#include "llvm/IR/LLVMContext.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/raw_ostream.h"
#include "runtime_inspection.hpp"

namespace example {
namespace {

std::vector<std::string> split_lines(const std::string& text) {
  std::vector<std::string> lines;
  std::size_t begin = 0;
  while (begin < text.size()) {
    auto end = text.find('\n', begin);
    if (end == std::string::npos) end = text.size();
    lines.push_back(text.substr(begin, end - begin));
    begin = end + 1;
  }
  return lines;
}

// Numbers written as `<sigil><digits>` in a line ("#3" attribute groups, "!7"
// metadata nodes).
void numbered_references(const std::string& line, char sigil, std::set<unsigned>& out) {
  for (std::size_t i = 0; i + 1 < line.size(); ++i) {
    if (line[i] != sigil || !std::isdigit(static_cast<unsigned char>(line[i + 1]))) continue;
    unsigned number = 0;
    std::size_t end = i + 1;
    for (; end < line.size() && std::isdigit(static_cast<unsigned char>(line[end])); ++end)
      number = number * 10 + static_cast<unsigned>(line[end] - '0');
    out.insert(number);
    i = end - 1;
  }
}

// Private string constants (`@.str`, `@.str.1`) a body refers to.
void constant_references(const std::string& line, std::set<std::string>& out) {
  for (std::size_t at = line.find("@."); at != std::string::npos; at = line.find("@.", at + 2)) {
    std::size_t end = at + 2;
    while (end < line.size() &&
           (std::isalnum(static_cast<unsigned char>(line[end])) || line[end] == '.' ||
            line[end] == '_'))
      ++end;
    out.insert(line.substr(at, end - at));
  }
}

unsigned leading_number(const std::string& line, std::size_t offset) {
  unsigned number = 0;
  for (; offset < line.size() && std::isdigit(static_cast<unsigned char>(line[offset])); ++offset)
    number = number * 10 + static_cast<unsigned>(line[offset] - '0');
  return number;
}

bool starts_with(const std::string& text, const std::string& prefix) {
  return text.compare(0, prefix.size(), prefix) == 0;
}

bool defines_function(const std::string& line, const std::string& name) {
  return starts_with(line, "define ") &&
         (line.find("@" + name + "(") != std::string::npos ||
          line.find("@\"" + name + "\"(") != std::string::npos);
}

// A reference to `GlobalDecl` the way the AST names a function's code.
clang::GlobalDecl global_of(const clang::FunctionDecl& function) {
  if (const auto* constructor = llvm::dyn_cast<clang::CXXConstructorDecl>(&function))
    return clang::GlobalDecl(constructor, clang::Ctor_Complete);
  if (const auto* destructor = llvm::dyn_cast<clang::CXXDestructorDecl>(&function))
    return clang::GlobalDecl(destructor, clang::Dtor_Complete);
  return clang::GlobalDecl(&function);
}

// Colour changes of an AST dump as ANSI escapes, like a terminal stream.
class AnsiStringStream : public llvm::raw_string_ostream {
 public:
  using llvm::raw_string_ostream::raw_string_ostream;
  raw_ostream& changeColor(enum Colors color, bool bold, bool background) override {
    const char* code = color == SAVEDCOLOR
        ? llvm::sys::Process::OutputBold(background)
        : llvm::sys::Process::OutputColor(static_cast<char>(color), bold, background);
    if (code) *this << code;
    return *this;
  }
  raw_ostream& resetColor() override {
    *this << llvm::sys::Process::ResetColor();
    return *this;
  }
};

const clang::Decl* dumped_declaration(const clang::NamedDecl* declaration) {
  if (const auto* function = llvm::dyn_cast<clang::FunctionDecl>(declaration)) {
    if (const auto* body = function->getDefinition()) return body;
  } else if (const auto* variable = llvm::dyn_cast<clang::VarDecl>(declaration)) {
    if (const auto* body = variable->getDefinition()) return body;
  } else if (const auto* tag = llvm::dyn_cast<clang::TagDecl>(declaration)) {
    if (const auto* body = tag->getDefinition()) return body;
  }
  return declaration;
}

}  // namespace

std::string extract_function_ir(const std::string& module_text, const std::string& name) {
  const auto lines = split_lines(module_text);
  std::map<unsigned, std::string> groups, metadata;
  std::map<std::string, std::string> constants;
  std::size_t first = lines.size(), last = lines.size();
  for (std::size_t i = 0; i < lines.size(); ++i) {
    const auto& line = lines[i];
    if (first == lines.size() && defines_function(line, name)) {
      first = i;
    } else if (first != lines.size() && last == lines.size() && line == "}") {
      last = i;
    } else if (starts_with(line, "attributes #")) {
      groups[leading_number(line, 12)] = line;
    } else if (starts_with(line, "!") && line.size() > 1 &&
               std::isdigit(static_cast<unsigned char>(line[1]))) {
      metadata[leading_number(line, 1)] = line;
    } else if (starts_with(line, "@.")) {
      constants[line.substr(0, line.find(' '))] = line;
    }
  }
  if (first == lines.size() || last == lines.size()) return "";
  std::string result;
  std::set<unsigned> wanted_groups, wanted_metadata;
  std::set<std::string> wanted_constants;
  for (std::size_t i = first; i <= last; ++i) {
    result += lines[i] + '\n';
    numbered_references(lines[i], '#', wanted_groups);
    numbered_references(lines[i], '!', wanted_metadata);
    constant_references(lines[i], wanted_constants);
  }
  // Metadata nodes refer to further nodes.
  std::set<unsigned> visited;
  for (bool grown = true; grown;) {
    grown = false;
    for (const unsigned number : std::set<unsigned>(wanted_metadata)) {
      if (!visited.insert(number).second || !metadata.count(number)) continue;
      numbered_references(metadata[number].substr(metadata[number].find('=')), '!', wanted_metadata);
      grown = true;
    }
  }
  std::string trailer;
  for (const auto& group : groups)
    if (wanted_groups.count(group.first)) trailer += group.second + '\n';
  for (const auto& constant : constants)
    if (wanted_constants.count(constant.first)) trailer += constant.second + '\n';
  for (const auto& node : metadata)
    if (wanted_metadata.count(node.first)) trailer += node.second + '\n';
  if (!trailer.empty()) result += '\n' + trailer;
  return result;
}

std::optional<std::string> function_ir(clang::CompilerInstance& compiler,
                                       const clang::FunctionDecl& function,
                                       const std::string& mangled, std::string& error) {
  const auto* definition = function.getDefinition();
  if (!definition) {
    error = "the function has no definition";
    return std::nullopt;
  }
  auto& ast = compiler.getASTContext();
  std::string text, code = mangled;
  auto failure = guarded_call(GuardScope::Compile, [&]() -> llvm::Error {
    llvm::LLVMContext context;
    auto generator = make_codegen(compiler, "__cpp_repl_ir", context);
    generator->Initialize(ast);
    // Emit the definition as the session does, but into a module of its own;
    // an inline function is deferred until its address is requested.
    generator->HandleTopLevelDecl(clang::DeclGroupRef(const_cast<clang::FunctionDecl*>(definition)));
    generator->GetAddrOfGlobal(global_of(*definition), false);
    generator->HandleTranslationUnit(ast);
    if (const auto module = release_module(*generator)) {
      // Clang emits the complete-object constructor or destructor as an alias
      // of the base variant, or only as the base variant, when they are the
      // same code; the base variant is the one that holds the body.
      if (const auto* alias = module->getNamedAlias(mangled)) {
        if (const auto* target = alias->getAliaseeObject()) code = target->getName().str();
      } else if (!module->getFunction(mangled)) {
        for (const char* variant : {"C1", "D1"}) {
          const auto at = mangled.rfind(variant);
          if (at == std::string::npos) continue;
          auto base = mangled;
          base[at + 1] = '2';
          if (module->getFunction(base)) code = base;
        }
      }
      llvm::raw_string_ostream stream(text);
      module->print(stream, nullptr);
    }
    return llvm::Error::success();
  });
  if (failure) {
    error = llvm::toString(std::move(failure));
    return std::nullopt;
  }
  auto ir = extract_function_ir(text, code);
  if (ir.empty()) {
    error = "Clang emits no code for it (a trivial or defaulted member nothing calls)";
    return std::nullopt;
  }
  return ir;
}

std::string ast_dump(clang::ASTContext& context, const clang::Decl& declaration, bool colors) {
  // The dumper takes its colour choice from the diagnostics engine.
  auto& diagnostics = context.getDiagnostics();
  const bool saved = diagnostics.getShowColors();
  diagnostics.setShowColors(colors);
  std::string text;
  {
    AnsiStringStream stream(text);
    declaration.dump(stream);
  }
  diagnostics.setShowColors(saved);
  return text;
}

std::optional<std::string> CppInterpreter::symbol_ir(const std::string& name, std::string& error) {
  error.clear();
  auto& compiler = *interp_->getCompilerInstance();
  auto& context = interp_->getASTContext();
  const auto declarations = find_declarations(context, name, &compiler.getSema());
  if (declarations.empty()) {
    error = native_symbol_details(name).empty()
        ? "no function or method named '" + name + "'"
        : "'" + name + "' is defined in a loaded library; there is no IR for it (see %asm)";
    return std::nullopt;
  }
  std::ostringstream out;
  bool available = false;
  std::string other;
  for (const auto* declaration : declarations) {
    const auto symbol = describe_declaration(context, declaration, &compiler.getSema());
    const auto* function = llvm::dyn_cast<clang::FunctionDecl>(declaration);
    if (!function) {
      other = llvm::isa<clang::FunctionTemplateDecl>(declaration)
          ? "'" + name + "' is a function template; it has IR only for an instantiation"
          : "'" + name + "' is not a function or method";
      continue;
    }
    out << "IR: " << symbol.name << ' ' << symbol.type_summary << '\n';
    if (!function->getDefinition()) {
      auto address = lookup_symbol(jit_, symbol.mangled);
      if (address)
        out << "  IR unavailable: defined in a loaded library, not compiled by this session "
               "(see %asm)\n\n";
      else {
        llvm::consumeError(address.takeError());
        out << "  IR unavailable: declared but not defined\n\n";
      }
      continue;
    }
    // User definitions are routed through hook trampolines; the IR is the body
    // Clang generated for the definition, which is also what runs when a hook
    // is restored or bypassed.
    const auto details = hooks_.symbol_details(symbol.mangled);
    if (!details.original_symbol.empty()) out << "Code symbol: " << details.original_symbol << '\n';
    for (const auto& hook : details.hooks)
      out << "Hook: " << (hook.kind == HookKind::Mock ? "%mock" : hook.kind == HookKind::Pre ? "%pre" : "%post")
          << (hook.caller.empty() ? " (global)" : " in " + hook.caller) << '\n';
    std::string reason;
    const auto ir = function_ir(compiler, *function, symbol.mangled, reason);
    if (ir) {
      out << *ir << '\n';
      available = true;
    } else {
      out << "  IR unavailable: " << reason << "\n\n";
    }
  }
  if (!available) {
    error = out.str();
    if (error.empty()) error = other;
    return std::nullopt;
  }
  return out.str();
}

std::optional<std::string> CppInterpreter::symbol_ast(const std::string& name, std::string& error,
                                                      bool colors) {
  error.clear();
  auto& compiler = *interp_->getCompilerInstance();
  auto& context = interp_->getASTContext();
  const auto declarations = find_declarations(context, name, &compiler.getSema());
  if (declarations.empty()) {
    error = native_symbol_details(name).empty()
        ? "no declaration named '" + name + "'"
        : "'" + name + "' is defined in a loaded library; it has no AST";
    return std::nullopt;
  }
  std::string out;
  for (const auto* declaration : declarations) {
    if (llvm::isa<clang::NamespaceDecl>(declaration)) {
      error = "'" + name + "' is a namespace; its AST is not dumped (name a member)";
      continue;
    }
    std::string text;
    auto failure = guarded_call(GuardScope::Compile, [&]() -> llvm::Error {
      text = ast_dump(context, *dumped_declaration(declaration), colors);
      return llvm::Error::success();
    });
    if (failure) {
      error = llvm::toString(std::move(failure));
      return std::nullopt;
    }
    if (!out.empty()) out += '\n';
    out += text;
  }
  if (out.empty()) return std::nullopt;
  error.clear();
  return out;
}

}  // namespace example
