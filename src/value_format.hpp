#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "clang/AST/Type.h"

namespace clang {
class ASTContext;
class CompilerInstance;
class Expr;
class TopLevelStmtDecl;
}  // namespace clang

namespace example {

struct ValuePrintOptions {
  std::size_t depth = 3;       // nesting levels printed before an aggregate shows {...}
  std::size_t elements = 100;  // elements per array or container before "... +N more"
  std::size_t characters = 4000;  // total length of one printed value
};

// Value printing for the interpreter: reads session objects by their AST type
// (no user code runs), and asks small compiled helpers to walk the standard
// containers through their public API. Also owns the value captured by the
// expression rewrite in value_capture.cpp for types clang::Value cannot hold.
class ValueRuntime {
 public:
  // Compiles `source` into the session and stores the address of each named
  // function in `addresses`. Returns false when it does not compile.
  using Compiler = std::function<bool(const std::string& source,
                                      const std::vector<std::string>& names,
                                      std::vector<void*>& addresses)>;

  ValueRuntime(clang::ASTContext& context, clang::CompilerInstance& compiler,
               Compiler compile);
  ~ValueRuntime();
  ValueRuntime(const ValueRuntime&) = delete;
  ValueRuntime& operator=(const ValueRuntime&) = delete;

  void set_limits(std::size_t depth, std::size_t elements);

  // Declarations the rewritten capture calls need; parse them once, then
  // call set_ready().
  std::string prelude() const;
  void set_ready() { ready_ = true; }
  bool ready() const { return ready_; }
  std::uintptr_t host_address() const { return reinterpret_cast<std::uintptr_t>(this); }

  // True when print_value() should leave `type` to format().
  static bool formats(clang::QualType type);
  // "(type) contents\n" for the object at `address`.
  std::string format(clang::QualType type, const void* address);

  // The value of the last rewritten expression, formatted; false when the
  // expression did not run or none was captured since reset_capture().
  void reset_capture();
  bool take_capture(std::string& text);
  void store_capture(const void* type, const void* address, unsigned long size, bool lvalue);

  clang::ASTContext& context() { return context_; }

 struct Impl;

 private:
  clang::ASTContext& context_;
  clang::CompilerInstance& compiler_;
  Compiler compile_;
  ValuePrintOptions options_;
  bool ready_ = false;
  clang::QualType captured_type_;
  const void* captured_address_ = nullptr;
  alignas(16) unsigned char captured_bytes_[4096];
  bool has_capture_ = false;
  std::map<const void*, void*> printers_;
  unsigned printer_count_ = 0;
};

// Consumer side of the capture: decide how the value of the expression
// statement is kept. Returns true when Clang's own capture should run, false
// when the statement was rewritten or left uncaptured.
bool use_clang_value_capture(clang::CompilerInstance& compiler, clang::TopLevelStmtDecl& statement,
                             clang::Expr& expression);

void register_value_runtime(clang::CompilerInstance& compiler, ValueRuntime* runtime);
void unregister_value_runtime(clang::CompilerInstance& compiler);

}  // namespace example
