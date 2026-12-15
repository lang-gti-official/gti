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

using Site = ProceduralLowering::ServiceSite;

// Only the macro root can issue syntax calls. Their types are checked
// against the trusted declarations of this particular extracted unit.
Site service(const MirBody &body, const MirInstruction &op,
             const VerifiedMacroUnit &unit) {
  const auto &t = unit.syntaxTypes();
  const SemanticType index = SemanticType::UInt64;
  Site site{
      op.id, op.intrinsic, static_cast<unsigned>(op.operands.size()), 0, {}};
  auto require = [&](SemanticType result, std::vector<SemanticType> args) {
    if (!op.result || op.info.type != result ||
        op.operands.size() != args.size())
      reject("invalid syntax signature");
    for (size_t i = 0; i < args.size(); ++i)
      if (op.operands[i].type != args[i])
        reject("invalid syntax argument");
  };
  switch (op.intrinsic) {
  case IntrinsicKind::SyntaxSize:
    require(index, {t[0]});
    break;
  case IntrinsicKind::SyntaxSpan:
    require(t[2], {t[0], index, index});
    break;
  case IntrinsicKind::SyntaxSlice:
    require(t[0], {t[0], index, index});
    break;
  case IntrinsicKind::SyntaxParse:
    require(t[1], {t[0]});
    break;
  case IntrinsicKind::SyntaxFail: {
    require(t[1], {t[2], SemanticType::StringView});
    const auto *v = body.findValue(op.operands[1].value);
    if (v)
      for (const auto &row : body.findBlock(v->definitionBlock)->instructions)
        if (row.id == v->definition && row.operation == MirOperation::Literal &&
            row.literal)
          if (auto *s = std::get_if<std::string>(&*row.literal)) {
            site.messageId = row.id;
            site.message = *s;
            return site;
          }
    reject("requires literal diagnostic text");
  }
  default:
    reject("unsupported syntax service");
  }
  return site;
}

void admit(const MirInstruction &op, const ProceduralLowering &plan,
           bool root) {
  const bool syntax = root && op.intrinsic != IntrinsicKind::None;
  if (op.tombstone ||
      (op.literalProvenance.kind != MirLiteralProvenanceKind::None &&
       op.literalProvenance.kind != MirLiteralProvenanceKind::Source) ||
      op.tracksCaller || op.rawMemoryAccess ||
      op.unsafeOperation != UnsafeOperationKind::None ||
      (!syntax && op.intrinsic != IntrinsicKind::None) || op.receiver ||
      op.bodyTarget || op.constructorTarget || op.lambdaTarget ||
      op.functionPointerFunctionTarget || op.functionPointerLambdaTarget ||
      op.nativeCalleeType || op.callableInvocation ||
      op.nativeCallbackAdapter || op.threadTaskAdapter ||
      op.threadLocalStorage ||
      op.synchronization.kind != SynchronizationOperationKind::None ||
      op.dispatch != CallDispatch::Static ||
      (op.kind == MirInstructionKind::Call) !=
          (op.functionTarget.has_value() || syntax) ||
      (syntax && op.functionTarget))
    reject("unsupported operation or non-static dependency");
  for (const auto &operand : op.operands)
    if (!scalar(operand.type) &&
        !(root && (plan.isHandle(operand.type) ||
                   operand.type == SemanticType::UInt64 ||
                   (syntax && operand.type == SemanticType::StringView))))
      reject("non-scalar operand");
  switch (op.kind) {
  case MirInstructionKind::Drop:
    if (!root || op.replacementCleanup)
      reject("unsupported cleanup");
    break;
  case MirInstructionKind::Compute:
    if (op.info.type == SemanticType::StringView &&
        (op.operation != MirOperation::Literal || !op.literal ||
         !std::holds_alternative<std::string>(*op.literal)))
      reject("unsupported text producer");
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

void admit(const MirFunctionInstance &fn, const ProceduralLowering &plan,
           bool root, std::vector<Site> &services) {
  auto local = [&](const SemanticType &t) {
    return scalar(t) ||
           (root && (plan.isHandle(t) || t == SemanticType::UInt64));
  };
  const auto &body = fn.body;
  if (fn.definitionKind != MirDefinitionKind::Source ||
      (!root && !fn.constexprFunction) || fn.proceduralFunction != root ||
      fn.virtualMethod || fn.entryKind != ProgramEntryKind::None ||
      fn.cThreadOperation != CThreadRuntimeOperation::None ||
      fn.processMemoryOperation != ProcessMemoryRuntimeOperation::None ||
      fn.owner || fn.async || fn.requiresUnsafe || fn.tracksCaller ||
      fn.linkage != LanguageLinkage::Gti || !body.entry ||
      !body.findBlock(body.entry) || !local(fn.returnType) ||
      !std::all_of(fn.parameterTypes.begin(), fn.parameterTypes.end(), local))
    reject("requires a complete, free scalar constexpr definition");
  for (const auto &drop : body.dropObligations)
    if (!root || drop.kind != MirDropObligationKind::Binding ||
        !plan.isHandle(drop.dropType.type) ||
        drop.dropType.requiresActiveCleanup)
      reject("unsupported cleanup obligation");
  if (!body.loans.empty())
    reject("unsupported loan or cleanup obligation");
  for (const auto &place : body.places)
    if (place.root != MirPlaceRootKind::Binding || !place.projections.empty() ||
        !local(place.type) || place.foreignStorage)
      reject("requires local scalar storage");
  for (const auto &value : body.values)
    if (!local(value.info.type) &&
        !(root && value.info.type == SemanticType::StringView))
      reject("non-scalar value");
  for (const auto &block : body.blocks) {
    if (!block.parameters.empty() ||
        block.terminator.provenance.kind != MirTerminatorProvenanceKind::None)
      reject("requires canonical unoptimized control flow");
    if (block.activeFailure &&
        (std::any_of(block.instructions.begin(), block.instructions.end(),
                     [&](auto &i) {
                       return !root ||
                              (i.kind != MirInstructionKind::Drop &&
                               i.kind != MirInstructionKind::Lifecycle);
                     }) ||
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
    for (const auto &op : block.instructions) {
      admit(op, plan, root);
      if (op.intrinsic != IntrinsicKind::None)
        services.push_back(service(body, op, plan.unit()));
    }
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
    : ProceduralLowering(std::move(unit), root, false) {}
ProceduralLowering
ProceduralLowering::macro(std::shared_ptr<const VerifiedMacroUnit> unit) {
  return ProceduralLowering(unit, unit ? unit->entry() : 0, true);
}
bool ProceduralLowering::isHandle(const SemanticType &t) const {
  const auto &types = unit_->syntaxTypes();
  return macro_ && t.kind == SemanticType::Class &&
         std::find(types.begin(), types.begin() + 3, t) != types.begin() + 3;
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
    if (!entry || unit_->grammar() != SyntaxCategory::Tokens ||
        entry->parameterTypes.size() != 1 ||
        entry->parameterTypes.front() != unit_->syntaxTypes()[0] ||
        entry->returnType != unit_->syntaxTypes()[1])
      reject("requires expr(tokens)");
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
}
const MirProgram &ProceduralLowering::mir() const { return unit_->program(); }
const TargetInfo &ProceduralLowering::host() const {
  return unit_->hostTarget();
}
std::string ProceduralLowering::symbol() const {
  return (macro_ ? "gti_macro_syntax_v" : "gti_macro_v") +
         std::to_string(macro_abi::version) + "_" + unit_->producerIdentity() +
         "_" + std::to_string(root_);
}
} // namespace lang
