#include "procedural_lowering.h"
#include "gti/backend.h"
#include "procedural_services.h"
#include "verified_macro_unit.h"
#include <algorithm>
#include <set>

namespace lang {
namespace {
[[noreturn]] void reject(const char *what) {
  throw BackendUnsupportedError(std::string("procedural host: ") + what);
}
bool scalar(const SemanticType &type, const ProceduralLowering &plan) {
  if (plan.isMacro() &&
      (constantIntegerDomain(type) || type == SemanticType::Char ||
       type == SemanticType::StringView || plan.isHandle(type)))
    return true;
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

using Site = ProceduralLowering::ServiceSite;

// Local instruction IDs can repeat in other helpers. Bind the dense
// service number to its verified caller and instruction as well as its type.
Site service(HirFunctionInstanceId owner, MirBlockId block, MirInstructionId id,
             const MirInstruction &op, const VerifiedMacroUnit &unit) {
  const auto &t = unit.syntaxTypes();

  const auto sig = procedural::serviceSignature(op.intrinsic);
  const auto terminal = intrinsicTerminalFailureOutcome(op.intrinsic);
  if (terminal &&
      (op.definedFailure.localOrigins.size() != 1 ||
       op.definedFailure.localOrigins.front().outcomes.size() != 1 ||
       op.definedFailure.localOrigins.front().outcomes.front() != *terminal))
    reject("unknown terminal failure");
  if ((!terminal && (!op.result || op.info.type != sig.type(sig.result, t))) ||
      op.operands.size() != sig.arity())
    reject("invalid syntax signature");
  for (size_t i = 0; i < op.operands.size(); ++i)
    if (op.operands[i].type != sig.type(sig.parameters[i], t))
      reject("invalid syntax argument");

  return {id, op.intrinsic, sig.arity(), owner, block, op.id};
}

void admit(const MirInstruction &op, const ProceduralLowering &plan) {
  const bool syntax =
      plan.isMacro() && (syntaxIntrinsic(op.intrinsic) ||
                         intrinsicTerminalFailureOutcome(op.intrinsic));
  const bool size = plan.isMacro() &&
                    (op.intrinsic == IntrinsicKind::StringViewSize ||
                     op.intrinsic == IntrinsicKind::StringViewEmpty) &&
                    op.receiver && op.operands.empty() &&
                    op.receiver->type == SemanticType::StringView;
  if (op.receiver && !size) {
    auto *method = op.functionTarget
                       ? plan.mir().findFunctionInstance(*op.functionTarget)
                       : nullptr;
    auto *owner = method && method->owner
                      ? plan.mir().findClassInstance(*method->owner)
                      : nullptr;
    if (!owner || method->staticMember || !plan.isHandle(owner->type) ||
        op.receiver->type != owner->type)
      reject("unsupported method receiver");
  }
  if (op.tombstone ||
      (op.literalProvenance.kind != MirLiteralProvenanceKind::None &&
       op.literalProvenance.kind != MirLiteralProvenanceKind::Source) ||
      (op.tracksCaller && !plan.isMacro()) || op.rawMemoryAccess ||
      op.unsafeOperation != UnsafeOperationKind::None ||
      (!syntax && !size && op.intrinsic != IntrinsicKind::None) ||
      op.bodyTarget || op.constructorTarget || op.lambdaTarget ||
      op.functionPointerFunctionTarget || op.functionPointerLambdaTarget ||
      op.nativeCalleeType || op.callableInvocation ||
      op.nativeCallbackAdapter || op.threadTaskAdapter ||
      op.threadLocalStorage ||
      op.synchronization.kind != SynchronizationOperationKind::None ||
      op.dispatch != CallDispatch::Static ||
      (op.kind == MirInstructionKind::Call) !=
          (op.functionTarget.has_value() || syntax || size) ||
      (syntax && op.functionTarget))
    reject("unsupported operation or non-static dependency");
  for (const auto &operand : op.operands)
    if (!scalar(operand.type, plan))
      reject("non-scalar operand");
  switch (op.kind) {
  case MirInstructionKind::Drop:
    if (!plan.isMacro() || op.replacementCleanup)
      reject("unsupported cleanup");
    break;
  case MirInstructionKind::Compute:
    if (op.info.type == SemanticType::StringView &&
        (op.operation != MirOperation::Literal || !op.literal ||
         !std::holds_alternative<std::string>(*op.literal)))
      reject("unsupported text producer");
    break;
  case MirInstructionKind::EndBorrow:
    if (!plan.isMacro())
      reject("unsupported loan");
    break;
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
    break;
  case MirOperation::Convert:
  case MirOperation::BitwiseAnd:
  case MirOperation::BitwiseOr:
  case MirOperation::BitwiseXor:
  case MirOperation::BitwiseNot:
  case MirOperation::ShiftLeft:
  case MirOperation::ShiftRight:
    if (!plan.isMacro())
      reject("unsupported scalar operation");
    break;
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
    if (intrinsicTerminalFailureOutcome(op.intrinsic))
      continue;
    for (auto outcome : op.definedFailure.localOrigins[i].outcomes)
      (void)proceduralFailure(outcome.code);
  }
}

void admit(const MirFunctionInstance &fn, const ProceduralLowering &plan,
           bool root, std::vector<Site> &services) {
  auto local = [&](const SemanticType &t) { return scalar(t, plan); };
  const auto &body = fn.body;
  if (fn.definitionKind != MirDefinitionKind::Source ||
      (!root && !fn.constexprFunction) || fn.proceduralFunction != root ||
      fn.virtualMethod || fn.entryKind != ProgramEntryKind::None ||
      fn.cThreadOperation != CThreadRuntimeOperation::None ||
      fn.processMemoryOperation != ProcessMemoryRuntimeOperation::None ||
      (fn.owner &&
       (!plan.isMacro() || !plan.mir().findClassInstance(*fn.owner) ||
        !plan.isHandle(plan.mir().findClassInstance(*fn.owner)->type))) ||
      fn.async || fn.requiresUnsafe || (fn.tracksCaller && !plan.isMacro()) ||
      fn.linkage != LanguageLinkage::Gti || !body.entry ||
      !body.findBlock(body.entry) ||
      (!local(fn.returnType) &&
       !(plan.isMacro() && fn.returnType == SemanticType::Void)) ||
      !std::all_of(fn.parameterTypes.begin(), fn.parameterTypes.end(), local))
    reject("requires a complete, free scalar constexpr definition");
  for (const auto &drop : body.dropObligations)
    if (!plan.isMacro() ||
        (drop.kind != MirDropObligationKind::Binding &&
         drop.kind != MirDropObligationKind::PreparedParameter &&
         drop.kind != MirDropObligationKind::Value &&
         drop.kind != MirDropObligationKind::ReturnResult) ||
        !plan.isHandle(drop.dropType.type) ||
        drop.dropType.requiresActiveCleanup)
      reject("unsupported cleanup obligation");
  // EndBorrow also retires verifier-only dependencies on borrowed text.
  // The admitted scalar and handle cells have request-long backing.
  if (!plan.isMacro() && !body.loans.empty())
    reject("unsupported loan or cleanup obligation");
  for (const auto &place : body.places)
    if ((place.root != MirPlaceRootKind::Binding &&
         !(plan.isMacro() && (place.root == MirPlaceRootKind::This ||
                              place.root == MirPlaceRootKind::Temporary ||
                              place.root == MirPlaceRootKind::Value))) ||
        !place.projections.empty() || !local(place.type) ||
        place.foreignStorage)
      reject("requires local scalar storage");
  for (const auto &value : body.values)
    if (!local(value.info.type))
      reject("non-scalar value");
  for (const auto &block : body.blocks) {
    if (!block.parameters.empty() ||
        block.terminator.provenance.kind != MirTerminatorProvenanceKind::None)
      reject("requires canonical unoptimized control flow");
    if (block.activeFailure &&
        (std::any_of(block.instructions.begin(), block.instructions.end(),
                     [&](auto &i) {
                       return !plan.isMacro() ||
                              (i.kind != MirInstructionKind::Drop &&
                               i.kind != MirInstructionKind::Lifecycle &&
                               i.kind != MirInstructionKind::EndBorrow);
                     }) ||
         (block.terminator.kind != MirTerminatorKind::PropagateFailure &&
          (!plan.isMacro() ||
           block.terminator.kind != MirTerminatorKind::ContinueFailure))))
      reject("requires propagation-only failure edges");
    switch (block.terminator.kind) {
    case MirTerminatorKind::Return:
    case MirTerminatorKind::Branch:
    case MirTerminatorKind::Goto:
    case MirTerminatorKind::Invoke:
    case MirTerminatorKind::ContinueFailure:
    case MirTerminatorKind::PropagateFailure:
    case MirTerminatorKind::Unreachable:
      break;
    default:
      reject("unsupported terminator");
    }
    for (const auto &op : block.instructions) {
      admit(op, plan);
      if (syntaxIntrinsic(op.intrinsic) ||
          intrinsicTerminalFailureOutcome(op.intrinsic))
        services.push_back(service(
            fn.id, block.id, static_cast<MirInstructionId>(services.size() + 1),
            op, plan.unit()));
    }
  }
}
} // namespace
ConstantEvaluationFailure proceduralFailure(DefinedFailureCode code) {
  switch (code) {
  case DefinedFailureCode::NegativeShiftCount:
    return ConstantEvaluationFailure::NegativeShiftCount;
  case DefinedFailureCode::ShiftCountOutOfRange:
    return ConstantEvaluationFailure::ShiftCountOutOfRange;
  case DefinedFailureCode::NumericConversionOutOfRange:
    return ConstantEvaluationFailure::ConversionOutOfRange;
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
    : ProceduralLowering(std::move(unit), root, false) {}
ProceduralLowering
ProceduralLowering::macro(std::shared_ptr<const VerifiedMacroUnit> unit) {
  return ProceduralLowering(unit, unit ? unit->entry() : 0, true);
}
bool ProceduralLowering::isHandle(const SemanticType &t) const {
  const auto &types = unit_->syntaxTypes();
  return macro_ && t.kind == SemanticType::Class &&
         std::find(types.begin(), types.end(), t) != types.end();
}
ProceduralLowering::ProceduralLowering(
    std::shared_ptr<const VerifiedMacroUnit> unit, HirFunctionInstanceId root,
    bool macro)
    : macro_(macro), unit_(std::move(unit)), root_(root) {
  if (!unit_ || !root ||
      (!macro && (root == unit_->entry() || !reachable(*unit_, root))))
    reject("expected a reachable macro helper");
  const auto *entry = mir().findFunctionInstance(root);
  if (macro) {
    if (!entry ||
        (unit_->grammar() != SyntaxCategory::Tokens &&
         unit_->grammar() != SyntaxCategory::Source) ||
        entry->parameterTypes.size() != 1 ||
        entry->parameterTypes.front() !=
            unit_->syntaxTypes()[static_cast<size_t>(unit_->grammar())] ||
        entry->returnType != unit_->syntaxTypes()[1])
      reject("requires expr(tokens) or expr(source)");
  } else if (!entry || entry->parameterTypes.size() != 1 ||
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
    admit(*fn, *this, macro && root == id, services_);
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
  std::set<std::string> seen;
  for (auto address : bodies_)
    for (const auto &block :
         mir().findFunctionInstance(address.owner)->body.blocks)
      for (const auto &op : block.instructions)
        if (op.literal)
          if (auto *text = std::get_if<std::string>(&*op.literal);
              text && seen.insert(*text).second)
            literals_.push_back(*text);
}
const ProceduralLowering::ServiceSite &
ProceduralLowering::serviceSite(HirFunctionInstanceId owner,
                                MirInstructionId op) const {
  auto it = std::find_if(services_.begin(), services_.end(), [&](auto &site) {
    return site.owner == owner && site.instruction == op;
  });
  if (it == services_.end())
    reject("missing service site");
  return *it;
}
const MirProgram &ProceduralLowering::mir() const { return unit_->program(); }
const TargetInfo &ProceduralLowering::host() const {
  return unit_->hostTarget();
}
std::string ProceduralLowering::symbol() const {
  return (macro_ ? "gti_macro_syntax_v" : "gti_macro_v") +
         std::to_string(macro_ ? macro_abi::syntaxVersion
                               : macro_abi::version) +
         "_" + unit_->producerIdentity() + "_" + std::to_string(root_);
}
} // namespace lang
