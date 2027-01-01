#pragma once

#include "gti/mir_effects.h"

namespace lang::mir_detail {
void addressTakenTargets(const MirProgram &program,
                         std::vector<MirBodyAddress> &addresses);

// One traversal of an immutable MIR program. Each invocation still resolves
// its own effects and boundaries. Only the program-wide scan for function
// pointers is shared. Keep this local to a single analysis and thread.
class MirInvocationQueries {
public:
  explicit MirInvocationQueries(const MirProgram &program) : program(program) {}
  [[nodiscard]] MirInvocationTargets targets(const MirBody &body,
                                             const MirInstruction &instruction);
  [[nodiscard]] MirEffectTraits traits(const MirBody &body,
                                       const MirInstruction &instruction);

private:
  const MirProgram &program;
  std::optional<std::vector<MirBodyAddress>> pointerTargets;
};
} // namespace lang::mir_detail
