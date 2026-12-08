#pragma once

#include "gti/mir.h"

#include "mir_body_verification_key.h"

namespace lang::mir_detail {
// A cache artifact for the staged MIR interpreter. The driver authenticates
// the bytes. Only a verified staging request may publish or accept them.
// The current HIR supplies the target and failure metadata; sealed intrinsic
// contracts are reissued by the current semantic model.
struct StagedProgramCodec {
  static std::string encode(const MirProgram &program,
                            const SemanticModel &model,
                            const StagedLocals &locals);
  static std::optional<MirProgram> decode(std::string_view bytes,
                                          const HirProgram &hir,
                                          const FailureMetadata &metadata,
                                          const SemanticModel &model,
                                          const StagedLocals &locals);

private:
  template <class Program, class Archive>
  static void contents(Program &program, Archive &archive);
};
} // namespace lang::mir_detail
