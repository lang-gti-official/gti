#pragma once

#include "gti/mir_effects.h"
#include "mir_function_summary.h"

namespace lang::mir_detail {

enum class FailureTarget { Function, Constructor, Destructor };

struct FailureInput {
  FailureTarget kind;
  std::size_t id;
  bool mayRaise;
};

// Body lowering can see the failure fixed point only through these queries.
// An absent summary is conservative. Record even a read of an absent summary:
// the next round may prove that target cannot raise.
class BodyFailureInputs {
public:
  BodyFailureInputs(const MirDefinedFailureEffects &effects,
                    std::vector<FailureInput> *reads)
      : effects(effects), reads(reads) {}

  bool mayRaise(FailureTarget kind, std::size_t id) const {
    const auto &table = kind == FailureTarget::Function ? effects.functions
                        : kind == FailureTarget::Constructor
                            ? effects.constructors
                            : effects.destructors;
    const bool result = !id || id > table.size() || table[id - 1];
    if (reads)
      reads->push_back({kind, id, result});
    return result;
  }

private:
  const MirDefinedFailureEffects &effects;
  std::vector<FailureInput> *reads;
};

struct LoweringInputs {
  std::span<const MirFunctionSummary> functions;
  OwnedContentInputs owned;
  std::vector<FailureInput> reads;
};
} // namespace lang::mir_detail
