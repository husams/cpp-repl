#include "keyword_table.hpp"

#include <string>
#include <vector>

#include "clang/Basic/IdentifierTable.h"
#include "clang/Basic/LangOptions.h"

namespace example {

void change_keywords(clang::IdentifierTable& table, const clang::LangOptions& from,
                     const clang::LangOptions& to) {
  clang::IdentifierTable previous(from);
  clang::IdentifierTable desired(to);
  std::vector<std::string> names;
  for (const auto& entry : previous) names.push_back(entry.getKey().str());
  for (const auto& entry : desired) names.push_back(entry.getKey().str());
  for (const auto& name : names) {
    const auto& wanted = desired.get(name);
    // Clang deliberately turns some builtin-trait keywords into identifiers
    // for libstdc++ compatibility. Keep that parser decision across scopes.
    if (table.get(name).hasRevertedTokenIDToIdentifier()) continue;
    auto& current = table.get(name, wanted.getTokenID());
    current.setIsExtensionToken(wanted.isExtensionToken());
    current.setIsFutureCompatKeyword(wanted.isFutureCompatKeyword());
    current.setIsCPlusPlusOperatorKeyword(wanted.isCPlusPlusOperatorKeyword());
  }
}

}  // namespace example
