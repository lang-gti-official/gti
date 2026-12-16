#pragma once

#include "gti/macro_inputs.h"
#include "gti/mir_constant_evaluator.h"
#include "gti/procedural_syntax.h"

#include <array>

namespace lang {

// A separate admission/publication profile of the same MIR executor. Neither
// arguments nor results are ordinary persistent constants. The caller owns the
// arena for the duration of execution; only the sealed result may outlive it.
struct MirProceduralRequest {
  SyntaxArena &arena;
  SyntaxTokens input;
  // Trusted declaration identities in SyntaxCategory order.
  std::array<SemanticType, static_cast<std::size_t>(SyntaxCategory::Count)>
      types;
  std::function<bool()> cancelled;
  // std.macro file input (RFC 0018). The executor records each observation
  // here; null when this invocation has no file input.
  MacroInputAccess *inputs = nullptr;
  // A successful top-level dependency invocation may leave a reference to
  // its checked program. No invocation tokens or arena handles go into it.
  std::string programReference;
};

struct MirProceduralEvaluation {
  MirConstantEvaluation execution;
  std::optional<SealedSyntaxExpression> expression;
  std::optional<Diagnostic> diagnostic;
};

[[nodiscard]] MirProceduralEvaluation evaluateMirProceduralFunction(
    const MirProgram &program, HirFunctionInstanceId function,
    MirProceduralRequest &request, MirConstantLimits limits = {});

} // namespace lang
