// The keyword table moves between language modes the way a full scan of every
// identifier does, but without visiting identifiers that are not keywords.
#include <random>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "clang/Basic/IdentifierTable.h"
#include "clang/Basic/LangOptions.h"
#include "clang/Basic/LangStandard.h"
#include "keyword_table.hpp"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

namespace example {
namespace {

clang::LangOptions language(clang::LangStandard::Kind standard) {
  clang::LangOptions options;
  std::vector<std::string> includes;
  clang::LangOptions::setLangDefaults(options, clang::Language::CXX,
                                      llvm::Triple(llvm::sys::getProcessTriple()), includes,
                                      standard);
  return options;
}

// The previous implementation: every identifier of the table is visited.
void reference_set_keywords(clang::IdentifierTable& table, const clang::LangOptions& language) {
  clang::IdentifierTable desired(language);
  std::vector<std::string> names;
  for (const auto& entry : table) names.push_back(entry.getKey().str());
  for (const auto& entry : desired) names.push_back(entry.getKey().str());
  for (const auto& name : names) {
    const auto& from = desired.get(name);
    if (table.get(name).hasRevertedTokenIDToIdentifier()) continue;
    auto& to = table.get(name, from.getTokenID());
    to.setIsExtensionToken(from.isExtensionToken());
    to.setIsFutureCompatKeyword(from.isFutureCompatKeyword());
    to.setIsCPlusPlusOperatorKeyword(from.isCPlusPlusOperatorKeyword());
  }
}

TEST(KeywordTableTest, MatchesFullTableScanAcrossLanguageModes) {
  using Kind = clang::LangStandard::Kind;
  const std::vector<Kind> modes = {Kind::lang_cxx17, Kind::lang_cxx20, Kind::lang_cxx11,
                                   Kind::lang_cxx23, Kind::lang_gnucxx17, Kind::lang_cxx17};
  auto start = language(modes[0]);
  clang::IdentifierTable reference(start), incremental(start);
  std::mt19937 random(7);
  const std::vector<std::string> interesting = {"concept", "requires", "co_await", "char8_t",
                                                "consteval", "constinit", "typeof", "and", "or",
                                                "not_eq", "decltype", "nullptr", "final", "import"};
  for (const auto& name : interesting) {
    reference.get(name);
    incremental.get(name);
  }
  for (int i = 0; i < 5000; ++i) {
    const auto name = "ident_" + std::to_string(random() % 100000);
    reference.get(name);
    incremental.get(name);
  }
  auto current = start;
  for (std::size_t step = 1; step < modes.size(); ++step) {
    const auto next = language(modes[step]);
    reference_set_keywords(reference, next);
    change_keywords(incremental, current, next);
    current = next;
    std::vector<std::string> names;
    for (const auto& entry : reference) names.push_back(entry.getKey().str());
    for (const auto& entry : incremental) names.push_back(entry.getKey().str());
    for (const auto& name : names) {
      auto& left = reference.get(name);
      auto& right = incremental.get(name);
      EXPECT_EQ(left.getTokenID(), right.getTokenID()) << name << " in mode " << step;
      EXPECT_EQ(left.isExtensionToken(), right.isExtensionToken()) << name;
      EXPECT_EQ(left.isFutureCompatKeyword(), right.isFutureCompatKeyword()) << name;
      EXPECT_EQ(left.isCPlusPlusOperatorKeyword(), right.isCPlusPlusOperatorKeyword()) << name;
    }
  }
}


}  // namespace
}  // namespace example
