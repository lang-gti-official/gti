#pragma once

// Which borrow checker decides, and what is reported beside it. Everything that
// asks takes the answer from one object: `CompilationRequest` carries it
// through the driver and `FrontendOptions` through an analysis. Only
// `fromEnvironment` and `settleRegionCheckSetting`, which validates the
// variables at the start of a program, read the environment.

#include <optional>
#include <string>
#include <string_view>

namespace lang {

// What a build with `records` among its words keeps for accepted bodies.
enum class RegionRecordMode { Disabled, CompareOnly, Store };

struct BorrowCheckOptions {
  // GTI_REGION_PROOF=1: each error also names its body and its verdict, for the
  // tools that compare the check with others. No verdict changes.
  bool proofHints = false;
  // GTI_REGION_CHECK: the check also reports, in the words of this value.
  std::optional<std::string> report;

  [[nodiscard]] static BorrowCheckOptions fromEnvironment();

  // Whether a build analyses every target for the report: the cache does not
  // say whether this check judged what it holds.
  [[nodiscard]] bool reports() const { return report.has_value(); }
  // Whether a build may use no earlier result. A report has to see every body
  // itself. Any other build only stores what this check accepted, under keys
  // that name `regionRulesVersion` and the compiler, so it can use that again.
  [[nodiscard]] bool needsFreshAnalysis() const { return reports(); }
  // Whether `word` is among those of the report.
  [[nodiscard]] bool asks(std::string_view word) const;
  // Whether `records` is among them: a build then keeps a row for each accepted
  // body, uses the rows for what an edit leaves alone, and prints both, so that
  // they can be compared with a check of everything. Its cache has keys of its
  // own. The verdicts of a build still come from a check of the whole program.
  [[nodiscard]] RegionRecordMode records() const;
};

} // namespace lang
