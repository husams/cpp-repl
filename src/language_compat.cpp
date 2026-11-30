#include "language_compat.hpp"

#include <algorithm>
#include <array>
#include <cstddef>

#include "clang/Basic/LangOptions.h"
#include "clang/Basic/Sanitizers.h"

namespace example {
namespace {

bool has_prefix(const std::string& name, const char* prefix) {
  return name.rfind(prefix, 0) == 0;
}

struct FixedGroup {
  const char* prefix;  // matches the start of an option name
  bool exact;          // the whole name must equal prefix
  const char* label;   // how the message names the group
};

// Options that cannot change in a running session; see the header.
constexpr std::array<FixedGroup, 24> kFixedGroups = {{
    {"CPlusPlus", true, "the source language (-x)"},
    {"C99", true, "the source language (-x)"},
    {"C11", true, "the source language (-x)"},
    {"C17", true, "the source language (-x)"},
    {"C23", true, "the source language (-x)"},
    {"C2y", true, "the source language (-x)"},
    {"ObjC", false, "Objective-C (-x objective-c++)"},
    {"EncodeCXXClassTemplateSpec", true, "Objective-C (-x objective-c++)"},
    {"OpenCL", false, "OpenCL (-x cl)"},
    {"ConvergentFunctions", true, "OpenCL (-x cl)"},
    {"CUDA", false, "CUDA (-x cuda)"},
    {"HIP", false, "HIP (-x hip)"},
    {"SYCL", false, "SYCL"},
    {"HLSL", false, "HLSL"},
    {"OpenMP", false, "OpenMP (-fopenmp)"},
    {"PointerAuth", false, "pointer authentication"},
    {"Sanitize", false, "sanitizers (-fsanitize)"},
    {"ExceptionHandling", false, "the exception-handling model (-fsjlj-exceptions, ...)"},
    {"NoBuiltin", false, "-fno-builtin or -ffreestanding"},
    {"Freestanding", false, "-fno-builtin or -ffreestanding"},
    {"MSVCCompat", false, "-fms-compatibility"},
    {"CharIsSigned", false, "-funsigned-char"},
    {"WChar", false, "the wchar_t type (-fshort-wchar)"},
    {"LongDoubleSize", false, "-mlong-double-*"},
}};

// The group a changed option belongs to, or null when it can change.
const char* fixed_group(const std::string& name) {
  if (name == "NoBuiltinFuncs") return nullptr;
  for (const auto& group : kFixedGroups) {
    if (group.exact ? name == group.prefix : has_prefix(name, group.prefix))
      return group.label;
  }
  return nullptr;
}

// -fmodules. The C++20 standard turns Modules on as well, and that works.
bool clang_modules(const clang::LangOptions& options) {
  return options.Modules && !options.CPlusPlusModules;
}

}  // namespace

std::vector<LanguageOptionChange> language_option_changes(
    const clang::LangOptions& live, const clang::LangOptions& configured) {
  std::vector<LanguageOptionChange> changes;
#define LANGOPT(Name, Bits, Default, Compatibility, Description) \
  if (live.Name != configured.Name) changes.push_back({#Name, Description});
#define ENUM_LANGOPT(Name, Type, Bits, Default, Compatibility, Description) \
  if (live.get##Name() != configured.get##Name())                           \
    changes.push_back({#Name, Description});
#include "clang/Basic/LangOptions.def"
  if (live.LangStd != configured.LangStd)
    changes.push_back({"LangStd", "language standard"});
  if (live.Sanitize.Mask != configured.Sanitize.Mask)
    changes.push_back({"Sanitize", "enabled sanitizers"});
  if (live.NoBuiltinFuncs != configured.NoBuiltinFuncs)
    changes.push_back({"NoBuiltinFuncs", "-fno-builtin-* function names"});
  if (!(live.ObjCRuntime == configured.ObjCRuntime))
    changes.push_back({"ObjCRuntime", "Objective-C runtime"});
  return changes;
}

std::string live_language_conflict(const clang::LangOptions& live,
                                   const clang::LangOptions& configured) {
  std::vector<std::string> fixed;
  const auto add = [&](const char* label) {
    if (std::find(fixed.begin(), fixed.end(), label) == fixed.end())
      fixed.push_back(label);
  };
  for (const auto& change : language_option_changes(live, configured)) {
    if (const char* label = fixed_group(change.name)) add(label);
  }
  if (clang_modules(live) != clang_modules(configured)) add("Clang modules (-fmodules)");
  if (!fixed.empty()) {
    std::string message =
        "compile options change language settings that are fixed when cpp-repl "
        "starts: ";
    for (std::size_t i = 0; i < fixed.size(); ++i)
      message += (i ? ", " : "") + fixed[i];
    return message + "; start cpp-repl with these flags instead";
  }
  if (live.CPlusPlus11 && !configured.CPlusPlus11)
    return "compile options lower the language standard below C++11, which a "
           "running session cannot do; start cpp-repl with that -std flag "
           "instead";
  return {};
}

}  // namespace example
