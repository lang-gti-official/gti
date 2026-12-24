#pragma once

// The RFC 0021 borrow check. It runs beside today's checker only when a
// developer asks for it, and never changes what the compiler accepts.

#include "gti/diagnostic.h"
#include "gti/frontend.h"
#include "gti/mir.h"
#include "gti/region_scheme.h"

#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <string>
#include <vector>

namespace lang {

enum class RegionVerdict : std::uint8_t { Accepted, Rejected, Unsupported };

struct RegionCheckError {
  std::string message;
  MirInstructionId instruction = 0;
  std::optional<SourceSpan> source;
  // The steps that carry the borrow to where it is needed.
  std::vector<std::string> path;
};

inline constexpr std::size_t staticSlotPosition =
    std::numeric_limits<std::size_t>::max();

struct RegionBodyReport {
  MirBodyAddress address;
  std::string name;
  RegionVerdict verdict = RegionVerdict::Accepted;
  std::vector<RegionCheckError> errors;
  // Why the body could not be checked, with how often.
  std::map<std::string, std::size_t> unsupported;
  // Set when the independent verifier refuses the solver's answer.
  std::optional<std::string> verification;
  // Relations callers must satisfy (LC-7), between positions in the
  // signature's list of slots.
  // The second is `staticSlotPosition` when a type argument must be static.
  std::vector<std::pair<std::size_t, std::size_t>> inferred;

  std::size_t instructions = 0;
  std::size_t points = 0;
  std::size_t regions = 0;
  std::size_t flows = 0;
  std::size_t loans = 0;
  std::size_t accesses = 0;
  std::uint64_t nodeVisits = 0;
  // How often the fixed point over recursive functions checked the body.
  std::size_t rounds = 0;
  double generateMicroseconds = 0;
  double solveMicroseconds = 0;
  double verifyMicroseconds = 0;
};

struct RegionCheckReport {
  std::vector<RegionBodyReport> bodies;
  // False when the program was rejected before it had MIR.
  bool hasMir = false;
  // All of the check, its shared tables included.
  double microseconds = 0;
};

[[nodiscard]] RegionCheckReport checkRegions(const HirProgram &hir,
                                             const MirProgram &mir,
                                             RegionSchemeProvider &schemes);

// One line that shows the check ran, whatever it found. Tools read it, so its
// fields keep their names and order.
[[nodiscard]] std::string formatRegionSummary(const RegionCheckReport &report);

// The summary, then what was found.
[[nodiscard]] std::string formatRegionReport(const RegionCheckReport &report,
                                             bool everyBody);

// For compiler developers: with GTI_REGION_CHECK=1 in the environment, runs
// `analyze` once more with its own options, checks that program and prints the
// report to standard error. `all` lists accepted bodies too. Nothing is shared
// with the caller's analysis, so its result cannot change. Without the
// variable this does nothing.
void printRegionCheck(
    FrontendOptions options,
    const std::function<FrontendResult(const FrontendOptions &)> &analyze);

} // namespace lang
