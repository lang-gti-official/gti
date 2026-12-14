#pragma once

#include "gti/mir.h"
#include "gti/object_layout.h"

#include "mir_body_verification_key.h"

namespace lang {
class StagedMirProgram;
}
namespace lang::mir_detail {
struct MacroInvocation {
  std::string key;
  StagedLocals locals;
  std::uint64_t placeSnapshot = 0;
  HirFunctionInstanceId root = 0;
  std::size_t steps = 0;
  bool nativeLayout = false;
  std::vector<std::pair<SemanticType, ObjectLayout>> layouts;
};
// A cache artifact for the staged MIR interpreter. The driver authenticates
// the bytes. Only a verified staging request may publish or accept them.
// The current HIR supplies the target and failure metadata; sealed intrinsic
// contracts are reissued by the current semantic model.
struct StagedProgramCodec {
  static std::string reference(MacroInvocation &);
  static std::optional<MacroInvocation> invocation(std::string_view);
  static std::string encode(const MirProgram &program,
                            const SemanticModel &model,
                            const StagedLocals &locals);
  static std::optional<MirProgram> decode(std::string_view bytes,
                                          const HirProgram &hir,
                                          const FailureMetadata &metadata,
                                          const SemanticModel &model,
                                          const StagedLocals &locals);

private:
  friend class ::lang::StagedMirProgram;
  // Interpreter-only restoration. This program lacks fresh diagnostic
  // metadata and must never cross the staging boundary.
  static std::optional<MirProgram> restore(std::string_view,
                                           const SemanticModel &,
                                           const StagedLocals &,
                                           std::uint64_t placeSnapshot);
  template <class Program, class Archive>
  static void contents(Program &program, Archive &archive);
};
} // namespace lang::mir_detail
