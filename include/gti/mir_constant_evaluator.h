#pragma once

#include "gti/object_layout.h"

#include <functional>

#include "gti/compile_limits.h"
#include "gti/mir.h"

#include <span>

namespace lang {

// The remaining budget of one constant request. Semantic staging derives it
// from the compilation's CompileLimits; the defaults are those limits'
// defaults for direct (test) callers.
struct MirConstantLimits {
  std::size_t steps = CompileLimits{}.constexprSteps;
  std::size_t callDepth = 64;
  // Deterministic logical storage bounds, independent of host/target layout.
  // One unit per value/aggregate node plus one per text byte. Allocation IDs
  // are not recycled within a request, so stale identities cannot alias reuse.
  std::size_t allocations = 1024;
  std::size_t heapUnits = 65536;
  // Target object layout for layout queries and raw-region typing. Supplied by
  // the frontend's checked layout evaluation; absent, layout queries fail.
  std::function<std::optional<ObjectLayout>(const SemanticType &)> objectLayout;
};

struct MirConstantEvaluation {
  std::optional<ConstantValue> value;
  // Successful void execution has no persistable constant value. This is an
  // execution result, not a new language constant or a null-pointer value.
  bool voidResult = false;
  ConstantEvaluationFailure failure = ConstantEvaluationFailure::None;
  // Retained typed-body provenance. The staging caller maps these identities
  // to source spans; execution never needs an AST pointer.
  HirFunctionInstanceId function = 0;
  MirBodyAddress body;
  MirBlockId block = 0;
  // Instruction 0 is the block's terminator, unless `entered` is false: a
  // failure on entry to the body (its call-depth check) ran none of it and
  // has no location inside it.
  MirInstructionId instruction = 0;
  bool entered = true;
  std::size_t steps = 0;
  // The per-request limit a ResourceLimit failure exhausted, when it is one
  // of the configurable CompileLimits; null for internal storage bounds.
  std::size_t CompileLimits::*exhaustedLimit = nullptr;
  std::string detail;
  // The program does not have the storage it reached: a runtime variable, or a
  // constant that only the source interpreter knows.
  bool outsideStorage = false;
  // For RuntimeOnlyCall, the signature-only callee execution reached.
  HirFunctionInstanceId runtimeCallee = 0;
  // The same if that is a constructor.
  HirConstructorInstanceId runtimeConstructor = 0;
  struct CallSite {
    MirBodyAddress body;
    MirBlockId block = 0;
    MirInstructionId instruction = 0;
  };
  // Inner-to-outer executed calls, retaining the innermost four and outermost
  // four when necessary. Failure-only evidence; no AST or source ownership.
  std::vector<CallSite> calls;
  std::size_t omittedCalls = 0;
  void recordCaller(CallSite site) {
    constexpr std::size_t limit = 8;
    if (calls.empty())
      calls.reserve(limit);
    if (calls.size() == limit) {
      calls.erase(calls.begin() + limit / 2);
      ++omittedCalls;
    }
    calls.push_back(site);
  }

  [[nodiscard]] explicit operator bool() const {
    return failure == ConstantEvaluationFailure::None &&
           (value.has_value() || voidResult);
  }
};

// Development foundation for staged constexpr lowering, not a post-semantics
// replacement for early type-forming evaluation. Executes canonical MIR only;
// ordinary verification precedes the additional bounded const profile.
[[nodiscard]] MirConstantEvaluation evaluateMirConstantFunction(
    const MirProgram &program, HirFunctionInstanceId function,
    std::span<const ConstantValue> arguments, MirConstantLimits limits = {},
    const std::optional<ConstantValue> &receiver = {});

[[nodiscard]] MirConstantEvaluation evaluateMirConstantConstructor(
    const MirProgram &program, HirConstructorInstanceId constructor,
    std::span<const ConstantValue> arguments, MirConstantLimits limits = {});

} // namespace lang
