#include "procedural_lowering.h"
#include "gti/backend.h"
#include "verified_macro_unit.h"
#include <algorithm>
#include <set>

namespace lang {
namespace {
[[noreturn]] void reject(const char *what) {
  throw BackendUnsupportedError(std::string("procedural host: ") + what);
}
bool scalar(const SemanticType &type) {
  return type == SemanticType::Int32 || type == SemanticType::Bool;
}

// Walk concrete edges, including those in untaken branches. The macro itself
// establishes provenance only. Its syntax operations are never host roots.
bool reachable(const VerifiedMacroUnit &unit, HirFunctionInstanceId root) {
  std::vector<HirFunctionInstanceId> work{unit.entry()};
  std::set<HirFunctionInstanceId> seen;
  while (!work.empty()) {
    const auto id = work.back();
    work.pop_back();
    if (!seen.insert(id).second)
      continue;
    const auto *fn = unit.program().findFunctionInstance(id);
    if (!fn)
      continue;
    for (const auto &block : fn->body.blocks)
      for (const auto &op : block.instructions)
        if (op.kind == MirInstructionKind::Call && op.functionTarget &&
            op.dispatch == CallDispatch::Static) {
          if (*op.functionTarget == root)
            return true;
          work.push_back(*op.functionTarget);
        }
  }
  return false;
}

void admit(const MirInstruction &op) {
  if (op.tombstone ||
      (op.literalProvenance.kind != MirLiteralProvenanceKind::None &&
       op.literalProvenance.kind != MirLiteralProvenanceKind::Source) ||
      op.tracksCaller || op.rawMemoryAccess ||
      op.unsafeOperation != UnsafeOperationKind::None ||
      op.intrinsic != IntrinsicKind::None || op.receiver || op.bodyTarget ||
      op.constructorTarget || op.lambdaTarget ||
      op.functionPointerFunctionTarget || op.functionPointerLambdaTarget ||
      op.nativeCalleeType || op.callableInvocation ||
      op.nativeCallbackAdapter || op.threadTaskAdapter ||
      op.threadLocalStorage ||
      op.synchronization.kind != SynchronizationOperationKind::None ||
      op.dispatch != CallDispatch::Static ||
      (op.kind == MirInstructionKind::Call) != op.functionTarget.has_value())
    reject("unsupported operation or non-static dependency");
  for (const auto &operand : op.operands)
    if (!scalar(operand.type))
      reject("non-scalar operand");
  switch (op.kind) {
  case MirInstructionKind::Compute:
  case MirInstructionKind::Load:
  case MirInstructionKind::Initialize:
  case MirInstructionKind::Assign:
  case MirInstructionKind::CallInput:
  case MirInstructionKind::Call:
  case MirInstructionKind::Lifecycle:
    break;
  default:
    reject("unsupported instruction");
  }
  switch (op.operation) {
  case MirOperation::None:
  case MirOperation::Literal:
  case MirOperation::Identity:
  case MirOperation::Add:
  case MirOperation::Subtract:
  case MirOperation::Multiply:
  case MirOperation::Divide:
  case MirOperation::Remainder:
  case MirOperation::Equal:
  case MirOperation::NotEqual:
  case MirOperation::Less:
  case MirOperation::LessEqual:
  case MirOperation::Greater:
  case MirOperation::GreaterEqual:
  case MirOperation::Positive:
  case MirOperation::Negate:
  case MirOperation::LogicalNot:
  case MirOperation::Assign:
    break;
  default:
    reject("unsupported scalar operation");
  }
  for (size_t i = 0; i < op.definedFailure.localOrigins.size(); ++i) {
    if (!op.localFailureSites.at(i))
      reject("missing failure site");
    for (auto outcome : op.definedFailure.localOrigins[i].outcomes)
      (void)proceduralFailure(outcome.code);
  }
}

void admit(const MirFunctionInstance &fn) {
  const auto &body = fn.body;
  if (fn.definitionKind != MirDefinitionKind::Source || !fn.constexprFunction ||
      fn.proceduralFunction || fn.virtualMethod ||
      fn.entryKind != ProgramEntryKind::None ||
      fn.cThreadOperation != CThreadRuntimeOperation::None ||
      fn.processMemoryOperation != ProcessMemoryRuntimeOperation::None ||
      fn.owner || fn.async || fn.requiresUnsafe || fn.tracksCaller ||
      fn.linkage != LanguageLinkage::Gti || !body.entry ||
      !body.findBlock(body.entry) || !scalar(fn.returnType) ||
      !std::all_of(fn.parameterTypes.begin(), fn.parameterTypes.end(), scalar))
    reject("requires a complete, free scalar constexpr definition");
  if (!body.loans.empty() || !body.dropObligations.empty())
    reject("unsupported loan or cleanup obligation");
  for (const auto &place : body.places)
    if (place.root != MirPlaceRootKind::Binding || !place.projections.empty() ||
        !scalar(place.type) || place.foreignStorage)
      reject("requires local scalar storage");
  for (const auto &value : body.values)
    if (!scalar(value.info.type))
      reject("non-scalar value");
  for (const auto &block : body.blocks) {
    if (!block.parameters.empty() ||
        block.terminator.provenance.kind != MirTerminatorProvenanceKind::None)
      reject("requires canonical unoptimized control flow");
    if (block.activeFailure &&
        (!block.instructions.empty() ||
         block.terminator.kind != MirTerminatorKind::PropagateFailure))
      reject("requires propagation-only failure edges");
    switch (block.terminator.kind) {
    case MirTerminatorKind::Return:
    case MirTerminatorKind::Branch:
    case MirTerminatorKind::Goto:
    case MirTerminatorKind::Invoke:
    case MirTerminatorKind::PropagateFailure:
    case MirTerminatorKind::Unreachable:
      break;
    default:
      reject("unsupported terminator");
    }
    for (const auto &op : block.instructions)
      admit(op);
  }
}
} // namespace
ConstantEvaluationFailure proceduralFailure(DefinedFailureCode code) {
  switch (code) {
  case DefinedFailureCode::IntegerOverflow:
    return ConstantEvaluationFailure::IntegerOverflow;
  case DefinedFailureCode::DivisionByZero:
    return ConstantEvaluationFailure::DivisionByZero;
  case DefinedFailureCode::ModuloByZero:
    return ConstantEvaluationFailure::ModuloByZero;
  default:
    reject("unsupported failure outcome");
  }
}

ProceduralLowering::ProceduralLowering(
    std::shared_ptr<const VerifiedMacroUnit> unit, HirFunctionInstanceId root)
    : unit_(std::move(unit)), root_(root) {
  if (!unit_ || !root || root == unit_->entry() || !reachable(*unit_, root))
    reject("expected a reachable macro helper");
  const auto *entry = mir().findFunctionInstance(root);
  if (!entry || entry->parameterTypes.size() != 1 ||
      entry->parameterTypes.front() != SemanticType::Int32 ||
      entry->returnType != SemanticType::Int32)
    reject("private entry requires int(int)");
  // Bound static frame chains even if the caller supplies an excessive
  // depth budget. Reuse completed subgraphs, including their longest path.
  std::vector<unsigned> heights(mir().functionInstances().size() + 1);
  const auto visit = [&](auto &&self, HirFunctionInstanceId id,
                         unsigned depth) -> unsigned {
    const auto *fn = mir().findFunctionInstance(id);
    if (!fn || depth >= macro_abi::maxFrames)
      reject("incomplete or too deep call graph");
    auto &height = heights.at(id);
    if (height > macro_abi::maxFrames)
      reject("recursive helper dependency");
    if (height)
      return height;
    height = macro_abi::maxFrames + 1;
    admit(*fn);
    bodies_.push_back({MirBodyKind::Function, id});
    unsigned longest = 1;
    for (const auto &block : fn->body.blocks)
      for (const auto &op : block.instructions)
        if (op.functionTarget)
          longest =
              std::max(longest, 1 + self(self, *op.functionTarget, depth + 1));
    if (longest > macro_abi::maxFrames)
      reject("too deep call graph");
    return height = longest;
  };
  visit(visit, root, 0);
}
const MirProgram &ProceduralLowering::mir() const { return unit_->program(); }
const TargetInfo &ProceduralLowering::host() const {
  return unit_->hostTarget();
}
std::string ProceduralLowering::symbol() const {
  return "gti_macro_v" + std::to_string(macro_abi::version) + "_" +
         unit_->producerIdentity() + "_" + std::to_string(root_);
}
} // namespace lang
