#pragma once

#include "gti/macro_inputs.h"
#include "gti/mir_constant_evaluator.h"
#include "gti/procedural_syntax.h"

#include <array>
#include <cstdint>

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
  // The caller's trace identity for this request: the id printed in its
  // GTI_TRACE_MACRO_UNITS macro-request record and on its
  // GTI_TRACE_MACRO_STEPS lines; 0 when the caller assigns none.
  std::uint64_t traceRequest = 0;
};

struct MirProceduralEvaluation {
  MirConstantEvaluation execution;
  std::optional<SealedSyntaxExpression> expression;
  std::optional<Diagnostic> diagnostic;
  bool nativeObjectLayout = false;
  // Why a native host could not run the request (a deadline, a lost or
  // externally killed worker, a failed spawn or link). Empty when it ran.
  // Never a result of the macro: the request still fails, untranslated.
  std::string hostUnavailable;
  // Native code was never made for the unit: its lowering has no form for
  // something in the program. Nothing ran.
  bool unsupportedProgram = false;
  // The native host gave up on the request for a reason of its own, such as a
  // crashed worker or a reply that fails its checks. Not a result either.
  bool hostFailed = false;
  // How much less depth this successful execution would also fit. No
  // evidence (including a failed execution) grants no additional room.
  std::size_t callHeadroom = 0;
};

} // namespace lang
