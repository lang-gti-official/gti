#include "gti/mir.h"
#include "preparation_identity.h"
#include "gti/mir_dominance.h"
#include "gti/mir_editor.h"
#include "gti/mir_effects.h"
#include "gti/mir_verifier.h"
#include "gti/optimization/coverage.h"
#include "gti/optimization/safety.h"
#include "gti/optimization/sccp.h"
#include "gti/work_census.h"
#include "mir_body_verification_key.h"
#include "mir_carrier_flow.h"
#include "mir_flow_array.h"
#include "mir_source_debug.h"
#include "mir_storage_effects.h"
#include "mir_verification_queries.h"
#include "mir_verification_session.h"
#include "mir_verification_support.h"
#include <cstdlib>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <queue>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace lang {

namespace {
[[nodiscard]] std::vector<MirLoanId>
additionalLoanAuthorities(const MirBody &body, const MirLoan &loan);

// Only this typed aggregate producer participates in the ordinary ordered
// invocation protocol. The program verifier separately seals its field types
// against the selected variant; this body query establishes no borrow origin.
[[nodiscard]] bool
stagedPayloadConstruction(const MirInstruction &instruction) {
  return instruction.kind == MirInstructionKind::Compute &&
         instruction.operation == MirOperation::PayloadConstruct &&
         instruction.enumOwner && instruction.enumVariant &&
         instruction.info.type.kind == SemanticType::Enum &&
         instruction.info.type.enumId == *instruction.enumOwner &&
         instruction.result && !instruction.receiver &&
         instruction.callSite != 0 &&
         instruction.callSite == instruction.hirValue &&
         instruction.parameterTypes.size() == instruction.operands.size();
}

[[nodiscard]] bool orderedInvocation(const MirInstruction &instruction) {
  return instruction.kind == MirInstructionKind::Call ||
         instruction.kind == MirInstructionKind::Construct ||
         instruction.kind == MirInstructionKind::InitializeBase ||
         stagedPayloadConstruction(instruction);
}
} // namespace

bool isMirExactReceiverPresentation(const MirProgram &program,
                                    const MirInstruction &instruction,
                                    const SemanticType &receiverType) {
  const MirFunctionInstance *target =
      instruction.kind == MirInstructionKind::Call &&
              instruction.dispatch == CallDispatch::Static &&
              instruction.receiver && instruction.functionTarget
          ? program.findFunctionInstance(*instruction.functionTarget)
          : nullptr;
  const MirClassInstance *owner =
      target != nullptr && target->owner && !target->staticMember
          ? program.findClassInstance(*target->owner)
          : nullptr;
  if (owner == nullptr || instruction.dispatchOwner != owner->type ||
      receiverType == owner->type) {
    return false;
  }
  return std::any_of(owner->bases.begin(), owner->bases.end(),
                     [&](const HirBaseInstance &base) {
                       const MirClassInstance *instance =
                           program.findClassInstance(base.instance);
                       return base.type == receiverType &&
                              instance != nullptr &&
                              instance->kind == ClassKind::Interface;
                     });
}

bool isMirNativeIndirectCall(const MirProgram &program, const MirBody &body,
                             const MirInstruction &instruction) {
  if (!instruction.nativeCalleeType ||
      !instruction.nativeCalleeType->hasNativeFunctionShape())
    return false;
  const SemanticType &signature = *instruction.nativeCalleeType;
  const auto abiType = [&](const auto &self, const SemanticType &type,
                           bool result, std::size_t depth) -> bool {
    if (depth > 256)
      return false;
    switch (type.kind) {
    case SemanticType::Void:
      return result;
    case SemanticType::Bool:
    case SemanticType::Int8:
    case SemanticType::Int16:
    case SemanticType::Int32:
    case SemanticType::Int64:
    case SemanticType::UInt8:
    case SemanticType::UInt16:
    case SemanticType::UInt32:
    case SemanticType::UInt64:
    case SemanticType::Float:
    case SemanticType::Double:
    case SemanticType::CString:
      return true;
    case SemanticType::StringView:
      return !result;
    case SemanticType::RawPointer:
      if (type.arguments.size() != 1)
        return false;
      if (type.arguments.front().kind == SemanticType::Class) {
        return std::any_of(program.classInstances().begin(),
                           program.classInstances().end(), [&](const auto &c) {
                             return c.type == type.arguments.front() &&
                                    (c.cAbiRecord || c.cOpaqueHandle);
                           });
      }
      return self(self, type.arguments.front(), true, depth + 1);
    case SemanticType::Class:
      return std::any_of(program.classInstances().begin(),
                         program.classInstances().end(), [&](const auto &c) {
                           return c.type == type && c.cAbiRecord &&
                                  c.traits.copyable &&
                                  !c.traits.containsBorrowedState;
                         });
    case SemanticType::NativeFunction:
      if (!type.hasNativeFunctionShape() ||
          !self(self, *type.nativeFunctionReturnType(), true, depth + 1))
        return false;
      return std::all_of(
          type.nativeFunctionParameterTypes().begin(),
          type.nativeFunctionParameterTypes().end(),
          [&](const auto &p) { return self(self, p, false, depth + 1); });
    default:
      return false;
    }
  };
  const auto parameters = signature.nativeFunctionParameterTypes();
  if (!abiType(abiType, signature, false, 0) ||
      instruction.kind != MirInstructionKind::Call ||
      instruction.unsafeOperation != UnsafeOperationKind::ForeignPointerCall ||
      instruction.rawMemoryAccess || instruction.callSite == 0 ||
      instruction.callInputRole || instruction.destination ||
      !instruction.receiver || instruction.functionTarget ||
      instruction.constructorTarget || instruction.lambdaTarget ||
      instruction.bodyTarget || instruction.nativeCallbackAdapter ||
      instruction.intrinsic != IntrinsicKind::None ||
      instruction.dispatch != CallDispatch::Static ||
      instruction.dispatchOwner != SemanticType::Unknown ||
      instruction.callableInvocation != CallableInvocationCapability::Read ||
      !instruction.callableArguments.empty() || instruction.loan ||
      instruction.borrowOrigin != BorrowOriginKind::None ||
      !instruction.definedFailure.empty() ||
      !instruction.localFailureSites.empty() || instruction.neverReturns ||
      instruction.tracksCaller ||
      instruction.parameterTypes.size() != parameters.size() ||
      !std::equal(parameters.begin(), parameters.end(),
                  instruction.parameterTypes.begin()) ||
      instruction.operands.size() != parameters.size() ||
      instruction.info.type != *signature.nativeFunctionReturnType() ||
      (instruction.info.type == SemanticType::Void
           ? instruction.result.has_value()
           : !instruction.result))
    return false;
  const auto staged = [&](const MirOperand &operand, MirCallInputRole role,
                          std::size_t index, const SemanticType &type) -> bool {
    const auto *value = operand.kind == MirOperandKind::Value
                            ? body.findValue(operand.value)
                            : nullptr;
    if (!value || operand.type != type || value->info.type != type)
      return false;
    for (const auto &block : body.blocks)
      for (const auto &input : block.instructions)
        if (input.id == value->definition)
          return input.kind == MirInstructionKind::CallInput &&
                 input.callSite == instruction.callSite &&
                 input.callInputRole == role && input.callInputIndex == index &&
                 input.info.type == type &&
                 (role != MirCallInputRole::Receiver ||
                  (input.callInputKind == HirCallInputKind::Value &&
                   input.operands.size() == 1 &&
                   input.operands.front().type == type));
    return false;
  };
  if (!staged(*instruction.receiver, MirCallInputRole::Receiver, 0, signature))
    return false;
  for (std::size_t index = 0; index < parameters.size(); ++index)
    if (!staged(instruction.operands[index], MirCallInputRole::Argument, index,
                parameters[index]))
      return false;
  return true;
}

std::vector<MirPlaceId> mirLoanProtectedSources(const MirBody &body,
                                                MirLoanId id) {
  const MirLoan *loan = body.findLoan(id);
  if (loan == nullptr || loan->id != id)
    return {};
  std::vector<MirPlaceId> sources;
  const auto append = [&](MirPlaceId source) {
    if (body.findPlace(source) == nullptr)
      return false;
    if (std::find(sources.begin(), sources.end(), source) == sources.end())
      sources.push_back(source);
    return true;
  };
  const auto appendLoan = [&](const MirLoan &record) {
    return append(record.source) &&
           std::all_of(record.additionalDependencies.begin(),
                       record.additionalDependencies.end(),
                       [&](const auto &dependency) {
                         return dependency.source == 0 ||
                                append(dependency.source);
                       });
  };
  std::unordered_set<MirLoanId> visited;
  while (loan != nullptr) {
    if (!visited.insert(loan->id).second || !appendLoan(*loan))
      return {};
    const MirLoanId dependency = loan->storedDependency;
    if (dependency == 0)
      break;
    loan = body.findLoan(dependency);
    if (loan == nullptr || loan->id != dependency ||
        loan->kind != MirLoanKind::Stored)
      return {};
  }
  return sources;
}

const std::vector<MirValueUse> &MirBody::usesOf(MirValueId id) const {
  static const std::vector<MirValueUse> empty;
  return id == 0 || id > valueUses.size() ? empty : valueUses[id - 1];
}

bool mirCallInputAbandonedByTerminal(const MirBody &body,
                                     const MirInstruction &input) {
  if (input.kind != MirInstructionKind::CallInput || !input.result ||
      !body.usesOf(*input.result).empty())
    return false;
  const MirValue *value = body.findValue(*input.result);
  const MirBlock *start =
      value == nullptr ? nullptr : body.findBlock(value->definitionBlock);
  if (start == nullptr || value->definition != input.id)
    return false;
  const auto position = std::find_if(
      start->instructions.begin(), start->instructions.end(),
      [&](const MirInstruction &candidate) { return &candidate == &input; });
  if (position == start->instructions.end())
    return false;
  std::unordered_set<MirBlockId> visiting;
  std::unordered_map<MirBlockId, bool> complete;
  const auto visit = [&](const auto &self, const MirBlock &block,
                         std::size_t begin) -> bool {
    if (begin == 0) {
      if (const auto found = complete.find(block.id); found != complete.end())
        return found->second;
    }
    if (!visiting.insert(block.id).second)
      return false;
    const auto finish = [&](bool result) {
      visiting.erase(block.id);
      if (begin == 0)
        complete.emplace(block.id, result);
      return result;
    };
    for (std::size_t index = begin; index < block.instructions.size();
         ++index) {
      const auto &instruction = block.instructions[index];
      if (instruction.tombstone)
        continue;
      // A later, unrelated statement's panic cannot excuse a lost call input.
      if (instruction.fullExpressionEnd != 0)
        return finish(false);
      if (instruction.kind == MirInstructionKind::Call &&
          instruction.neverReturns)
        return finish(true);
    }
    const auto edge = [&](MirBlockId id) {
      const auto *target = body.findBlock(id);
      return target != nullptr && self(self, *target, 0);
    };
    const auto &term = block.terminator;
    switch (term.kind) {
    case MirTerminatorKind::Goto:
    case MirTerminatorKind::Invoke:
      // Invoke's failure edge already owns cleanup; only its normal successor
      // could reach an invocation that consumes the prepared input.
      return finish(edge(term.target));
    case MirTerminatorKind::Branch:
      return finish(edge(term.target) && edge(term.elseTarget));
    case MirTerminatorKind::Switch:
      return finish(term.target != 0 && edge(term.target) &&
                    std::all_of(term.switchTargets.begin(),
                                term.switchTargets.end(),
                                [&](const MirSwitchTarget &target) {
                                  return edge(target.target);
                                }));
    default:
      // Neither a bare Unreachable nor a return is a terminal-call witness.
      return finish(false);
    }
  };
  return visit(
      visit, *start,
      static_cast<std::size_t>(position - start->instructions.begin()) + 1);
}

std::size_t MirBody::instructionCount() const {
  std::size_t result = 0;
  for (const MirBlock &block : blocks) {
    result += block.instructions.size();
  }
  return result;
}

std::size_t MirProgram::blockCount() const {
  std::size_t result = 0;
  for (const MirBodyAddress address : enumerateMirBodyAddresses(*this)) {
    if (const MirBody *body = findMirBody(*this, address)) {
      result += body->blocks.size();
    }
  }
  return result;
}

std::vector<MirBodyAddress>
enumerateMirBodyAddresses(const MirProgram &program) {
  std::vector<MirBodyAddress> result;
  result.reserve(1 + program.classInstances().size() * 2 +
                 program.functionInstances().size() +
                 program.constructorInstances().size() +
                 program.destructorInstances().size() +
                 program.lambdaInstances().size() +
                 (program.hostedStartup() == nullptr ? 0 : 1));
  result.push_back({.kind = MirBodyKind::Module});
  for (const auto &storage : program.threadLocalStorage())
    result.push_back(
        {.kind = MirBodyKind::ThreadLocalInitializer, .owner = storage.symbol});
  for (const MirClassInstance &instance : program.classInstances()) {
    result.push_back(
        {.kind = MirBodyKind::FieldInitializers, .owner = instance.id});
    result.push_back(
        {.kind = MirBodyKind::StaticFieldInitializers, .owner = instance.id});
  }
  for (const MirFunctionInstance &instance : program.functionInstances()) {
    result.push_back({.kind = MirBodyKind::Function, .owner = instance.id});
  }
  for (const MirConstructorInstance &instance :
       program.constructorInstances()) {
    result.push_back({.kind = MirBodyKind::Constructor, .owner = instance.id});
  }
  for (const MirDestructorInstance &instance : program.destructorInstances()) {
    result.push_back({.kind = MirBodyKind::Destructor, .owner = instance.id});
  }
  for (const MirLambdaInstance &instance : program.lambdaInstances()) {
    result.push_back({.kind = MirBodyKind::Lambda, .owner = instance.id});
  }
  if (const std::optional<MirHostedStartupPlan> &hosted =
          program.hostedStartupPlan();
      hosted && program.hostedStartup() != nullptr) {
    result.push_back(
        {.kind = MirBodyKind::HostedStartup, .owner = hosted->entry});
  }
  return result;
}

const MirBody *findMirBody(const MirProgram &program, MirBodyAddress address) {
  switch (address.kind) {
  case MirBodyKind::ThreadLocalInitializer:
    if (const auto *storage = program.findThreadLocalStorage(address.owner))
      return &storage->initializer;
    return nullptr;
  case MirBodyKind::Module:
    return address.owner == 0 ? &program.module() : nullptr;
  case MirBodyKind::FieldInitializers:
  case MirBodyKind::StaticFieldInitializers:
    if (const MirClassInstance *instance =
            program.findClassInstance(address.owner);
        instance != nullptr && instance->id == address.owner) {
      return address.kind == MirBodyKind::FieldInitializers
                 ? &instance->fieldInitializers
                 : &instance->staticFieldInitializers;
    }
    return nullptr;
  case MirBodyKind::Function:
    if (const MirFunctionInstance *instance =
            program.findFunctionInstance(address.owner);
        instance != nullptr && instance->id == address.owner) {
      return &instance->body;
    }
    return nullptr;
  case MirBodyKind::Constructor:
    if (const MirConstructorInstance *instance =
            program.findConstructorInstance(address.owner);
        instance != nullptr && instance->id == address.owner) {
      return &instance->body;
    }
    return nullptr;
  case MirBodyKind::Destructor:
    if (const MirDestructorInstance *instance =
            program.findDestructorInstance(address.owner);
        instance != nullptr && instance->id == address.owner) {
      return &instance->body;
    }
    return nullptr;
  case MirBodyKind::Lambda:
    if (const MirLambdaInstance *instance = program.findLambda(address.owner);
        instance != nullptr && instance->id == address.owner) {
      return &instance->body;
    }
    return nullptr;
  case MirBodyKind::HostedStartup:
    return address.owner != 0 && program.hostedStartupPlan() &&
                   program.hostedStartupPlan()->entry == address.owner
               ? program.hostedStartup()
               : nullptr;
  }
  return nullptr;
}

MirBody *findMirBody(MirProgram &program, MirBodyAddress address) {
  return const_cast<MirBody *>(findMirBody(std::as_const(program), address));
}

const MirConstructorInitializer *
mirRecordPublishedConstructorInitializer(const MirProgram &program,
                                         const MirBody &body, std::size_t owner,
                                         const MirInstruction &instruction) {
  if (body.kind != MirBodyKind::Constructor || instruction.tombstone ||
      instruction.hirValue == 0 || !instruction.result) {
    return nullptr;
  }
  const MirConstructorInstance *constructor =
      program.findConstructorInstance(owner);
  if (constructor == nullptr || constructor->id != owner) {
    return nullptr;
  }
  for (std::size_t index = 0; index < constructor->initializers.size();
       ++index) {
    const MirConstructorInitializer &initializer =
        constructor->initializers[index];
    if (initializer.kind != ConstructorInitializerTargetKind::Field ||
        initializer.field == 0 || initializer.arguments.size() != 1 ||
        initializer.arguments.front() != instruction.hirValue ||
        initializer.storesReference) {
      continue;
    }
    // One source expression can produce several MIR records. An explicit
    // Initialize owns the field write for the entire source initializer, so
    // no metadata-only sibling record publishes it a second time.
    const bool staged = std::any_of(
        body.blocks.begin(), body.blocks.end(), [&](const MirBlock &block) {
          return std::any_of(
              block.instructions.begin(), block.instructions.end(),
              [&](const MirInstruction &candidate) {
                return !candidate.tombstone &&
                       candidate.kind == MirInstructionKind::Initialize &&
                       candidate.constructorInitializer == index + 1;
              });
        });
    return staged ? nullptr : &initializer;
  }
  return nullptr;
}

const MirRangeIteration *
mirRangePublishedInstruction(const MirBody &body,
                             const MirInstruction &instruction) {
  if (instruction.tombstone)
    return nullptr;
  for (const auto &range : body.rangeIterations) {
    if (range.materializesElementValue && instruction.result &&
        *instruction.result == range.elementAccessValue)
      return &range;
    if (range.elementOwner != 0 &&
        instruction.kind == MirInstructionKind::Initialize &&
        instruction.destination == range.elementOwner &&
        instruction.hirStatement == range.elementOwnerStatement)
      return &range;
  }
  return nullptr;
}

const MirRangeIteration *mirRangePublishedElementOwner(const MirBody &body,
                                                       MirPlaceId place) {
  for (const auto &range : body.rangeIterations)
    if (place != 0 && range.elementOwner == place)
      return &range;
  return nullptr;
}

bool mirTransformRecordLess(const MirTransformRecord &left,
                            const MirTransformRecord &right) {
  const auto key = [](const MirTransformRecord &record) {
    return std::tuple{
        static_cast<std::size_t>(record.body.kind),
        record.body.owner,
        record.block,
        record.instruction,
        record.place,
        static_cast<std::size_t>(record.kind),
        static_cast<std::size_t>(record.proof),
        record.sourceValue,
        record.sourceStatement,
        record.pass,
        record.safetyDischarge.has_value(),
        record.safetyDischarge
            ? static_cast<std::size_t>(record.safetyDischarge->family)
            : 0,
        record.safetyDischarge ? record.safetyDischarge->origin : 0,
        record.safetyDischarge
            ? static_cast<std::size_t>(record.safetyDischarge->outcome.code)
            : 0,
        record.safetyDischarge
            ? static_cast<std::size_t>(record.safetyDischarge->outcome.detail)
            : 0,
        record.relatedBlocks,
        record.relatedInstructions,
        record.relatedValues,
        record.relatedPlaces};
  };
  if (key(left) != key(right)) {
    return key(left) < key(right);
  }
  return std::tie(left.requiredAnalyses.valueUses,
                  left.requiredAnalyses.effects,
                  left.requiredAnalyses.reachability,
                  left.requiredAnalyses.dominance,
                  left.requiredAnalyses.scalarPromotion,
                  left.requiredAnalyses.safetyChecks,
                  left.requiredAnalyses.sparseConstants,
                  left.requiredAnalyses.closedWorld) <
         std::tie(right.requiredAnalyses.valueUses,
                  right.requiredAnalyses.effects,
                  right.requiredAnalyses.reachability,
                  right.requiredAnalyses.dominance,
                  right.requiredAnalyses.scalarPromotion,
                  right.requiredAnalyses.safetyChecks,
                  right.requiredAnalyses.sparseConstants,
                  right.requiredAnalyses.closedWorld);
}

bool hasMirSafetyDischarge(const MirInstruction &instruction,
                           MirSafetyDischarge discharge) {
  return std::find(instruction.safetyDischarges.begin(),
                   instruction.safetyDischarges.end(),
                   discharge) != instruction.safetyDischarges.end();
}

bool isMirFailureOutcomeDischarged(const MirInstruction &instruction,
                                   std::size_t origin,
                                   DefinedFailureOutcome outcome) {
  return std::any_of(
      instruction.safetyDischarges.begin(), instruction.safetyDischarges.end(),
      [&](const MirSafetyDischarge &discharge) {
        return discharge.origin == origin && discharge.outcome == outcome;
      });
}

bool allMirLocalFailuresDischarged(const MirInstruction &instruction) {
  if (instruction.definedFailure.localOrigins.empty()) {
    return false;
  }
  bool sawOutcome = false;
  for (std::size_t origin = 0;
       origin < instruction.definedFailure.localOrigins.size(); ++origin) {
    for (const DefinedFailureOutcome outcome :
         instruction.definedFailure.localOrigins[origin].outcomes) {
      sawOutcome = true;
      if (!isMirFailureOutcomeDischarged(instruction, origin, outcome)) {
        return false;
      }
    }
  }
  return sawOutcome;
}

bool isMirBlockParameterType(const SemanticType &type) {
  switch (type.kind) {
  case SemanticType::Int8:
  case SemanticType::Int16:
  case SemanticType::Int32:
  case SemanticType::Int64:
  case SemanticType::UInt8:
  case SemanticType::UInt16:
  case SemanticType::UInt32:
  case SemanticType::UInt64:
  case SemanticType::Float:
  case SemanticType::Double:
  case SemanticType::Bool:
  case SemanticType::Char:
  case SemanticType::CString:
  case SemanticType::NullPtr:
  case SemanticType::RawPointer:
  case SemanticType::Enum:
    return true;
  case SemanticType::Unknown:
  case SemanticType::Void:
  case SemanticType::StringView:
  case SemanticType::Array:
  case SemanticType::Class:
  case SemanticType::Reference:
  case SemanticType::UniqueOwner:
  case SemanticType::SharedPointer:
  case SemanticType::TypeParameter:
  case SemanticType::TypePack:
  case SemanticType::TypeName:
  case SemanticType::Function:
  case SemanticType::FunctionSignature:
  case SemanticType::FunctionItem:
  case SemanticType::NativeFunction:
  case SemanticType::Lambda:
    return false;
  }
  return false;
}

MirInstruction makeMirInstructionTombstone(const MirInstruction &instruction) {
  MirInstruction result;
  result.id = instruction.id;
  result.kind = MirInstructionKind::Compute;
  result.tombstone = true;
  result.hirValue = instruction.hirValue;
  result.hirStatement = instruction.hirStatement;
  result.result = instruction.result;
  result.info = instruction.info;
  return result;
}

namespace {
// Whether exactly one of `candidates` is a materialization of `sourceValue`
// into `place`; candidates may be any superset of that source's values.
template <typename Candidates>
MirTemporaryMaterialization
materializationAmong(const MirBody &body, const MirPlace &place,
                     HirValueId sourceValue, const Candidates &candidates) {
  MirTemporaryMaterialization result;
  for (const MirValue *candidatePointer : candidates) {
    if (candidatePointer == nullptr)
      continue;
    const MirValue &candidate = *candidatePointer;
    if (candidate.sourceValue != sourceValue ||
        (place.root == MirPlaceRootKind::Value &&
         candidate.id != place.value)) {
      continue;
    }
    const MirBlock *block = body.findBlock(candidate.definitionBlock);
    if (block == nullptr) {
      continue;
    }
    const auto matches = [&](const MirInstruction &instruction) {
      return instruction.id == candidate.definition &&
             instruction.result == candidate.id &&
             instruction.hirValue == sourceValue &&
             (instruction.kind == MirInstructionKind::Call ||
              instruction.kind == MirInstructionKind::Construct ||
              (instruction.kind == MirInstructionKind::Compute &&
               (isPassiveScalarValueType(instruction.info.type) ||
                instruction.info.type.kind == SemanticType::Enum ||
                (instruction.info.type.kind == SemanticType::StringView &&
                 instruction.operation == MirOperation::Literal) ||
                (instruction.info.type.kind == SemanticType::Class &&
                 instruction.operation == MirOperation::Literal &&
                 instruction.programConstantSubstitution))) ||
              (instruction.kind == MirInstructionKind::Compute &&
               ((instruction.operation == MirOperation::Closure &&
                 instruction.info.type.kind == SemanticType::Lambda) ||
                (instruction.operation == MirOperation::FunctionItem &&
                 instruction.info.type.kind == SemanticType::FunctionItem))) ||
              (place.root == MirPlaceRootKind::Temporary &&
               (instruction.kind == MirInstructionKind::Move ||
                instruction.kind == MirInstructionKind::Load) &&
               instruction.operands.size() == 1 &&
               instruction.operands.front().place == place.id &&
               instruction.operands.front().kind ==
                   (instruction.kind == MirInstructionKind::Move
                        ? MirOperandKind::Move
                        : MirOperandKind::Copy) &&
               !instruction.ownership && instruction.lifecycle.empty()));
    };
    const auto lookup =
        mir_detail::indexedInstruction(body, *block, candidate.definition);
    const MirInstruction *definition = nullptr;
    if (lookup) {
      if (*lookup && matches(**lookup))
        definition = *lookup;
    } else {
      const auto found = std::find_if(block->instructions.begin(),
                                      block->instructions.end(), matches);
      if (found != block->instructions.end())
        definition = &*found;
    }
    if (!definition) {
      continue;
    }
    if (result) {
      return {};
    }
    result = {.value = &candidate, .producer = &*definition};
  }
  return result;
}

bool materializationPlace(const MirPlace &place, HirValueId sourceValue) {
  if (sourceValue == 0 || place.sourceValue != sourceValue ||
      !place.projections.empty() ||
      (place.root != MirPlaceRootKind::Value &&
       place.root != MirPlaceRootKind::Temporary)) {
    return false;
  }
  if (place.root == MirPlaceRootKind::Value &&
      (place.value == 0 || place.temporary != 0)) {
    return false;
  }
  if (place.root == MirPlaceRootKind::Temporary &&
      (place.temporary == 0 || place.value != 0)) {
    return false;
  }

  return true;
}
} // namespace

MirTemporaryMaterialization
findMirTemporaryMaterialization(const MirBody &body, const MirPlace &place,
                                HirValueId sourceValue) {
  if (!materializationPlace(place, sourceValue))
    return {};
  if (const auto indexed = mir_detail::indexedSourceValues(body, sourceValue))
    return materializationAmong(body, place, sourceValue, *indexed);
  std::vector<const MirValue *> all;
  all.reserve(body.values.size());
  for (const MirValue &value : body.values)
    all.push_back(&value);
  return materializationAmong(body, place, sourceValue, all);
}

MirTemporaryMaterialization
findMirTemporaryMaterialization(const MirBody &body, const MirPlace &place,
                                HirValueId sourceValue,
                                std::span<const MirValueId> candidates) {
  if (!materializationPlace(place, sourceValue))
    return {};
  std::vector<const MirValue *> values;
  values.reserve(candidates.size());
  for (const MirValueId id : candidates)
    if (id != 0 && id <= body.values.size())
      values.push_back(&body.values[id - 1]);
  return materializationAmong(body, place, sourceValue, values);
}

MirTemporaryMaterialization
findMirMovedTemporaryMaterialization(const MirBody &body, const MirPlace &place,
                                     HirValueId sourceValue) {
  // Either the moved value roots this place directly, or a branch-only
  // temporary was promoted into one hidden slot that the Move initializes so
  // it remains nameable after the CFG merge.
  const bool valueRoot = place.root == MirPlaceRootKind::Value &&
                         place.value != 0 && place.temporary == 0;
  const bool hiddenSlot = place.root == MirPlaceRootKind::Temporary &&
                          place.temporary != 0 && place.value == 0;
  if (sourceValue == 0 || place.sourceValue != sourceValue ||
      !place.projections.empty() || (!valueRoot && !hiddenSlot)) {
    return {};
  }
  MirTemporaryMaterialization result;
  for (const MirValue &candidate : body.values) {
    if (candidate.sourceValue != sourceValue ||
        (valueRoot && candidate.id != place.value)) {
      continue;
    }
    const MirBlock *block = body.findBlock(candidate.definitionBlock);
    if (block == nullptr) {
      continue;
    }
    const auto definition =
        std::find_if(block->instructions.begin(), block->instructions.end(),
                     [&](const MirInstruction &instruction) {
                       return instruction.id == candidate.definition;
                     });
    if (definition == block->instructions.end()) {
      continue;
    }
    const MirInstruction &move = *definition;
    const MirPlace *source = move.operands.size() == 1
                                 ? body.findPlace(move.operands.front().place)
                                 : nullptr;
    if (move.kind != MirInstructionKind::Move || move.result != candidate.id ||
        move.hirValue != sourceValue || move.intrinsic != IntrinsicKind::Move ||
        (valueRoot ? move.destination.has_value()
                   : move.destination != place.id) ||
        move.operands.front().kind != MirOperandKind::Move ||
        source == nullptr || source->root != MirPlaceRootKind::Binding ||
        !source->projections.empty() || source->type != place.type ||
        !move.ownership || move.ownership->kind != OwnershipEventKind::Move) {
      continue;
    }
    if (result) {
      return {};
    }
    result = {.value = &candidate, .producer = &move};
  }
  return result;
}

// A static carrier result's stored loan (RFC 0004) is rooted at the carrier
// value its call produced: no caller owner protects its referents, which the
// callee proved are immutable static storage. Writing, moving or dropping the
// carrier's own storage cannot invalidate them.
[[nodiscard]] bool staticCarrierRootLoan(const MirBody &body,
                                         const MirLoan &loan) {
  const MirPlace *source = body.findPlace(loan.source);
  const MirValue *value =
      source != nullptr && source->root == MirPlaceRootKind::Value
          ? body.findValue(source->value)
          : nullptr;
  return loan.kind == MirLoanKind::Stored && !loan.entry && loan.parent == 0 &&
         loan.storedDependency == 0 && loan.additionalDependencies.empty() &&
         value != nullptr && source->projections.empty() &&
         source->type == value->info.type &&
         value->info.traits.containsBorrowedState &&
         loan.producedBy == value->sourceValue;
}

MirTemporaryCarrierDependency
findMirTemporaryCarrierDependency(const MirBody &body, const MirPlace &place) {
  if ((place.root != MirPlaceRootKind::Value &&
       place.root != MirPlaceRootKind::Temporary) ||
      (place.type.kind != SemanticType::Class &&
       place.type.kind != SemanticType::Lambda &&
       place.type.kind != SemanticType::StringView) ||
      !place.traits.containsBorrowedState ||
      place.access != AccessMode::Mutable) {
    return {};
  }
  const auto materialization =
      findMirTemporaryMaterialization(body, place, place.sourceValue);
  const auto *producer = materialization.producer;
  const auto *loan = producer != nullptr && producer->loan
                         ? body.findLoan(*producer->loan)
                         : nullptr;
  const auto *retained = loan != nullptr && loan->storedDependency != 0
                             ? body.findLoan(loan->storedDependency)
                             : nullptr;
  if (!materialization || producer->info.type != place.type ||
      !producer->info.traits.containsBorrowedState ||
      producer->info.category != ValueCategory::Value || loan == nullptr ||
      loan->kind != MirLoanKind::Stored || loan->entry || loan->escapes ||
      (!loan->carriers.empty() && loan->access != AccessMode::ReadOnly) ||
      (loan->storedDependency != 0 &&
       (retained == nullptr || retained->kind != MirLoanKind::Stored ||
        retained->id == loan->id)) ||
      loan->producedBy != place.sourceValue || loan->storedField != 0) {
    return {};
  }
  // A closure's complete capture group is published only by its exact Closure
  // producer. Program verification separately ties every group member to the
  // selected lambda's capture identity, origin and access.
  if (place.type.kind == SemanticType::Lambda &&
      (producer->kind != MirInstructionKind::Compute ||
       producer->operation != MirOperation::Closure ||
       !producer->lambdaTarget || producer->functionTarget ||
       producer->constructorTarget || producer->closureCaptureTypes.empty() ||
       producer->closureCaptureTypes.size() != producer->operands.size() ||
       producer->closureCaptureModes.size() != producer->operands.size()))
    return {};
  // Cleanup-bearing temporaries retain the same exact producer/value/drop
  // identity as passive carriers. Their Stored dependency is lifecycle-bound;
  // the separate CallArgument shell is not. Lifecycle and loan dataflow still
  // require the owning value's cleanup before any retained dependency ends.
  const MirDropObligation *drop = nullptr;
  for (const auto &candidate : body.dropObligations) {
    if (candidate.kind != MirDropObligationKind::Value ||
        candidate.value != place.sourceValue) {
      continue;
    }
    if (drop != nullptr || candidate.place != place.id ||
        candidate.dropType.type != place.type ||
        candidate.hirFullExpression == 0) {
      return {};
    }
    drop = &candidate;
  }
  if (drop == nullptr)
    return {};
  // A dependency may be named storage or an owner materialized in this same
  // full expression. Match the owner's exact root and construction/drop pair;
  // mere membership in a temporary place is not a lifetime proof. Loan flow
  // separately verifies that no move, mutation or cleanup invalidates the
  // dependency while the carrier (or its argument borrow) remains live.
  const auto liveOwner = [&](MirPlaceId id) {
    const auto *owner = body.findPlace(id);
    if (owner == nullptr)
      return false;
    if (owner->root != MirPlaceRootKind::Value &&
        owner->root != MirPlaceRootKind::Temporary)
      return true;
    if (id == loan->source && staticCarrierRootLoan(body, *loan))
      return true;
    // A carrier moved out of a binding relays the static root its own call
    // produced (`f(std::move(task))` where the task borrows nothing): that
    // root still designates only static storage, whichever full expression
    // produced it.
    if (std::any_of(
            body.loans.begin(), body.loans.end(), [&](const MirLoan &root) {
              return root.source == id && staticCarrierRootLoan(body, root);
            }))
      return true;
    // A by-reference switch payload is a place within its named enum, even
    // though PayloadExtract represents the selected field with an SSA value.
    // That value has no independent cleanup to pair with this carrier. Accept
    // only the exact checked extraction from an owned, named enum; ordinary
    // loan flow still protects the enum while the derived carrier is live.
    if (owner->root == MirPlaceRootKind::Value && owner->value != 0 &&
        owner->projections.empty()) {
      const MirInstruction *extraction = nullptr;
      for (const MirBlock &block : body.blocks)
        for (const MirInstruction &instruction : block.instructions)
          if (instruction.result == owner->value) {
            if (extraction != nullptr)
              return false;
            extraction = &instruction;
          }
      const MirPlace *subject =
          extraction != nullptr && extraction->operands.size() == 1
              ? body.findPlace(extraction->operands.front().place)
              : nullptr;
      if (extraction != nullptr &&
          extraction->kind == MirInstructionKind::Compute &&
          extraction->operation == MirOperation::PayloadExtract &&
          extraction->payloadExtractionKind ==
              PayloadExtractionKind::BorrowValue &&
          extraction->hirValue == owner->sourceValue &&
          extraction->info.category == ValueCategory::Place &&
          extraction->info.type == owner->type &&
          extraction->operands.front().kind == MirOperandKind::BorrowRead &&
          subject != nullptr && subject->root == MirPlaceRootKind::Binding &&
          subject->projections.empty() &&
          subject->type.kind == SemanticType::Enum &&
          subject->type.enumId == extraction->enumOwner)
        return true;
    }
    // A closure without cleanup has no drop to pair: no operation ends its
    // value, which an async lambda's task borrows.
    if (owner->root == MirPlaceRootKind::Value &&
        owner->type.kind == SemanticType::Lambda &&
        owner->projections.empty() && producer->lambdaTarget &&
        std::none_of(body.dropObligations.begin(), body.dropObligations.end(),
                     [&](const MirDropObligation &candidate) {
                       return candidate.kind == MirDropObligationKind::Value &&
                              candidate.value == owner->sourceValue;
                     })) {
      const auto closure =
          findMirTemporaryMaterialization(body, *owner, owner->sourceValue);
      if (closure && closure.value->id == owner->value &&
          (closure.producer->kind == MirInstructionKind::Call ||
           (closure.producer->kind == MirInstructionKind::Compute &&
            closure.producer->operation == MirOperation::Closure)))
        return true;
      // Nor does one moved out of its binding for this call.
      const auto moved = findMirMovedTemporaryMaterialization(
          body, *owner, owner->sourceValue);
      if (moved && moved.value->id == owner->value)
        return true;
    }
    for (const auto &ownerDrop : body.dropObligations) {
      const auto *root = body.findPlace(ownerDrop.place);
      if (ownerDrop.kind != MirDropObligationKind::Value || root == nullptr ||
          ownerDrop.hirFullExpression != drop->hirFullExpression ||
          root->root != owner->root || root->value != owner->value ||
          root->temporary != owner->temporary || !root->projections.empty() ||
          ownerDrop.value != root->sourceValue ||
          ownerDrop.dropType.type != root->type || root->id == place.id)
        continue;
      if (findMirTemporaryMaterialization(body, *root, root->sourceValue) ||
          findMirMovedTemporaryMaterialization(body, *root, root->sourceValue))
        return true;
    }
    return false;
  };
  if (!liveOwner(loan->source) ||
      std::any_of(loan->additionalDependencies.begin(),
                  loan->additionalDependencies.end(),
                  [&](const auto &dependency) {
                    return !liveOwner(dependency.source);
                  }))
    return {};
  return {materialization, loan, drop};
}

bool mirLoanRetainsDependency(const MirBody &body, MirLoanId loan,
                              MirLoanId dependency) {
  if (dependency == 0 || body.findLoan(dependency) == nullptr)
    return false;
  std::vector<MirLoanId> pending{loan};
  std::unordered_set<MirLoanId> visited;
  while (!pending.empty()) {
    const MirLoanId candidate = pending.back();
    pending.pop_back();
    if (candidate == 0 || !visited.insert(candidate).second)
      continue;
    const MirLoan *record = body.findLoan(candidate);
    if (record == nullptr)
      continue;
    if (candidate == dependency)
      return true;
    pending.push_back(record->parent);
    pending.push_back(record->storedDependency);
    const auto additional = additionalLoanAuthorities(body, *record);
    pending.insert(pending.end(), additional.begin(), additional.end());
  }
  return false;
}

// Storage only this body keeps alive or unchanged: a place it owns, or one
// it borrows for the call. Text a formal brought in outlives the call.
bool mirBodyDependency(const MirBody &body, MirLoanId id, bool writable) {
  const auto *loan = body.findLoan(id);
  if (!loan || loan->kind != MirLoanKind::Stored ||
      (loan->access != AccessMode::ReadOnly && !writable) || loan->entry ||
      loan->escapes || loan->lifecycleBound || loan->twoPhase)
    return false;
  // Parents precede their children.
  const auto fromEntry = [&](MirLoanId id) {
    for (const auto *parent = body.findLoan(id); parent;
         parent = parent->parent < parent->id ? body.findLoan(parent->parent)
                                              : nullptr)
      if (parent->kind == MirLoanKind::Stored && parent->entry)
        return true;
    return false;
  };
  return (!loan->storedDependency && !fromEntry(loan->parent)) ||
         (writable && std::any_of(loan->additionalDependencies.begin(),
                                  loan->additionalDependencies.end(),
                                  [&](const auto &dependency) {
                                    return !fromEntry(dependency.parent);
                                  }));
}

std::optional<HirBindingId> mirReferentFormalPlace(const MirBody &body,
                                                   MirPlaceId id) {
  const auto *place = body.findPlace(id);
  if (!place || place->capture)
    return std::nullopt;
  bool dereferenced = false;
  for (const auto &part : place->projections) {
    if (part.kind == MirProjectionKind::Field)
      continue;
    if (part.kind != MirProjectionKind::Dereference || dereferenced)
      return std::nullopt;
    dereferenced = true;
  }
  if (place->root == MirPlaceRootKind::Loan)
    return dereferenced ? std::nullopt : mirReferentFormal(body, place->loan);
  if (place->root != MirPlaceRootKind::Binding)
    return std::nullopt;
  // A dereference after a field follows a reference the referent holds.
  if (dereferenced &&
      place->projections.front().kind != MirProjectionKind::Dereference)
    return std::nullopt;
  const bool formal = std::any_of(
      body.places.begin(), body.places.end(), [&](const MirPlace &candidate) {
        return candidate.root == MirPlaceRootKind::Binding &&
               candidate.binding == place->binding && !candidate.capture &&
               candidate.projections.empty() && candidate.initiallyAvailable &&
               candidate.type.kind == SemanticType::Reference &&
               candidate.type.referenceAccess == AccessMode::ReadOnly;
      });
  return formal ? std::optional{place->binding} : std::nullopt;
}

std::optional<HirBindingId> mirReferentFormal(const MirBody &body,
                                              MirLoanId id) {
  const auto *loan = body.findLoan(id);
  if (!loan || loan->access != AccessMode::ReadOnly || loan->escapes ||
      loan->storedDependency || loan->lifecycleBound || loan->twoPhase ||
      !loan->additionalDependencies.empty() || loan->parent >= loan->id)
    return std::nullopt;
  const auto formal = mirReferentFormalPlace(body, loan->source);
  // A parent, when there is one, must lead to the same formal.
  if (formal && loan->parent && mirReferentFormal(body, loan->parent) != formal)
    return std::nullopt;
  return formal;
}

bool mirDeclaredReferentStore(const MirBody &body, const MirCarrierRoot &target,
                              MirLoanId loan) {
  if (body.referentStores.empty())
    return false;
  const auto source = mirReferentFormal(body, loan);
  return source &&
         std::any_of(body.referentStores.begin(), body.referentStores.end(),
                     [&](const MirReferentStore &store) {
                       return store.source == *source &&
                              (store.destination == 0
                                   ? target.kind == MirPlaceRootKind::This
                                   : target.kind == MirPlaceRootKind::Binding &&
                                         target.identity == store.destination &&
                                         !target.packElement);
                     });
}

// Storage that outlives this body: the caller's, or a capture's.
bool mirCallerStorage(const MirBody &body, const MirCarrierRoot &root) {
  if (root.kind == MirPlaceRootKind::This ||
      root.kind == MirPlaceRootKind::Symbol)
    return true;
  return root.kind == MirPlaceRootKind::Binding &&
         std::any_of(body.places.begin(), body.places.end(),
                     [&](const MirPlace &place) {
                       return place.root == MirPlaceRootKind::Binding &&
                              place.binding == root.identity &&
                              (place.capture ||
                               (place.projections.empty() &&
                                place.initiallyAvailable &&
                                place.type.kind == SemanticType::Reference));
                     });
}

// A by-value parameter this body hands on, to its caller or another owner.
bool mirMovedFormal(const MirBody &body, const MirCarrierRoot &root) {
  return root.kind == MirPlaceRootKind::Binding &&
         std::any_of(body.blocks.begin(), body.blocks.end(),
                     [&](const MirBlock &block) {
                       return std::any_of(
                           block.instructions.begin(), block.instructions.end(),
                           [&](const MirInstruction &instruction) {
                             const auto *place =
                                 !instruction.tombstone &&
                                         instruction.kind ==
                                             MirInstructionKind::Move &&
                                         instruction.operands.size() == 1
                                     ? body.findPlace(
                                           instruction.operands.front().place)
                                     : nullptr;
                             return place && place->initiallyAvailable &&
                                    place->root == MirPlaceRootKind::Binding &&
                                    place->binding == root.identity;
                           });
                     });
}

namespace {

[[nodiscard]] MirVerificationResult
failure(const MirBody &body, std::size_t owner, std::string message,
        MirBlockId block = 0, MirInstructionId instruction = 0) {
  MirVerificationResult result;
  result.errors.push_back({.bodyKind = body.kind,
                           .owner = owner,
                           .block = block,
                           .instruction = instruction,
                           .message = std::move(message)});
  return result;
}

[[nodiscard]] std::vector<bool> reachableBlocks(const MirBody &body) {
  std::vector<bool> reachable(body.blocks.size(), false);
  if (body.entry == 0 || body.entry > body.blocks.size()) {
    return reachable;
  }

  std::queue<MirBlockId> pending;
  pending.push(body.entry);
  while (!pending.empty()) {
    const MirBlockId id = pending.front();
    pending.pop();
    if (id == 0 || id > body.blocks.size() || reachable[id - 1]) {
      continue;
    }

    reachable[id - 1] = true;
    const MirTerminator &terminator = body.blocks[id - 1].terminator;
    const auto enqueue = [&](MirBlockId target) {
      if (target != 0) {
        pending.push(target);
      }
    };
    switch (terminator.kind) {
    case MirTerminatorKind::Goto:
    case MirTerminatorKind::ContinueFailure:
    case MirTerminatorKind::Suspend:
    case MirTerminatorKind::ResumeDispatch:
    case MirTerminatorKind::SuspendReturn:
      enqueue(terminator.target);
      break;
    case MirTerminatorKind::Branch:
      enqueue(terminator.target);
      enqueue(terminator.elseTarget);
      break;
    case MirTerminatorKind::Switch:
      enqueue(terminator.target);
      for (const MirSwitchTarget &target : terminator.switchTargets) {
        enqueue(target.target);
      }
      break;
    case MirTerminatorKind::Invoke:
      enqueue(terminator.target);
      enqueue(terminator.elseTarget);
      break;
    case MirTerminatorKind::None:
    case MirTerminatorKind::Return:
    case MirTerminatorKind::PropagateFailure:
    case MirTerminatorKind::Unreachable:
    case MirTerminatorKind::Exit:
    case MirTerminatorKind::ContainFailure:
    case MirTerminatorKind::TerminateCleanupFailure:
      break;
    }
  }
  return reachable;
}

void append(MirVerificationResult &destination, MirVerificationResult source) {
  destination.errors.insert(destination.errors.end(),
                            std::make_move_iterator(source.errors.begin()),
                            std::make_move_iterator(source.errors.end()));
}

// An integer literal must lie in its type's domain. The one exception is the
// lexical magnitude of a signed minimum (`128` in `-128`), one greater than
// the positive range: it is valid only where every use negates it, which the
// caller proves and passes as `negatedMinimum`.
[[nodiscard]] bool literalMatchesType(const Literal &literal,
                                      const SemanticType &type,
                                      bool negatedMinimum = false) {
  if (const auto *integer = std::get_if<std::uint64_t>(&literal)) {
    if (type == SemanticType::Unknown)
      return true;
    const std::optional<CheckedIntegerDomain> domain =
        constantIntegerDomain(type);
    if (!domain || domain->width == 0 || domain->width > 64)
      return false;
    if (!domain->signedValue)
      return domain->width == 64 ||
             *integer <= (std::uint64_t{1} << domain->width) - 1;
    const std::uint64_t maximum = (std::uint64_t{1} << (domain->width - 1)) - 1;
    return *integer <= maximum || (negatedMinimum && *integer == maximum + 1);
  }
  if (const auto *floating = std::get_if<BinaryFloat>(&literal)) {
    return validBinaryFloat(*floating) &&
           semanticFloatFormat(type) == floating->format;
  }
  if (std::holds_alternative<CharacterLiteral>(literal)) {
    return type == SemanticType::Char;
  }
  if (std::holds_alternative<std::string>(literal)) {
    return type == SemanticType::StringView;
  }
  if (std::holds_alternative<bool>(literal)) {
    return type == SemanticType::Bool;
  }
  if (std::holds_alternative<std::nullptr_t>(literal)) {
    return type == SemanticType::NullPtr;
  }
  return false;
}

[[nodiscard]] std::optional<Literal>
programConstantLiteral(const ConstantValue &constant) {
  if (const auto *integer = std::get_if<ConstantInteger>(&constant)) {
    return Literal{integer->magnitude};
  }
  if (const auto *enumerator = std::get_if<ConstantEnum>(&constant)) {
    return Literal{enumerator->value.magnitude};
  }
  if (const auto *floating = std::get_if<BinaryFloat>(&constant)) {
    return Literal{*floating};
  }
  if (const auto *character = std::get_if<CharacterLiteral>(&constant)) {
    return Literal{*character};
  }
  if (const auto *string = std::get_if<std::string>(&constant)) {
    return Literal{*string};
  }
  if (const auto *boolean = std::get_if<bool>(&constant)) {
    return Literal{*boolean};
  }
  if (std::holds_alternative<NullConstant>(constant)) {
    return Literal{nullptr};
  }
  return std::nullopt;
}

[[nodiscard]] bool
programConstantMatchesType(const ConstantValue &constant,
                           const SemanticType &type,
                           const MirProgram *program = nullptr) {
  if (const auto *integer = std::get_if<ConstantInteger>(&constant)) {
    if (type.kind == SemanticType::Enum) {
      return type.enumId != 0;
    }
    const std::optional<CheckedIntegerDomain> domain =
        constantIntegerDomain(type);
    return domain && *domain == integer->domain &&
           checkedIntegerFits(
               {.negative = integer->negative, .magnitude = integer->magnitude},
               *domain);
  }
  if (const auto *floating = std::get_if<BinaryFloat>(&constant)) {
    return semanticFloatFormat(type) == floating->format;
  }
  if (std::holds_alternative<CharacterLiteral>(constant)) {
    return type == SemanticType::Char;
  }
  if (std::holds_alternative<std::string>(constant)) {
    return type == SemanticType::StringView;
  }
  if (std::holds_alternative<bool>(constant)) {
    return type == SemanticType::Bool;
  }
  if (std::holds_alternative<NullConstant>(constant)) {
    return type == SemanticType::NullPtr ||
           (type.kind == SemanticType::RawPointer &&
            isReadOnlyConstantAddressType(type));
  }
  if (const auto *enumerator = std::get_if<ConstantEnum>(&constant)) {
    return type.kind == SemanticType::Enum && type.enumId != 0 &&
           type.enumId == enumerator->enumId;
  }
  if (const auto *aggregate = std::get_if<ConstantAggregateValue>(&constant)) {
    if (aggregate->value == nullptr || aggregate->value->exactType == nullptr ||
        *aggregate->value->exactType != type) {
      return false;
    }
    if (aggregate->value->staticAddress ||
        aggregate->value->kind == ConstantAggregateKind::StaticAddress)
      return isStaticAddressConstant(*aggregate->value, type) &&
             (!program ||
              resolveMirConstantAddress(
                  *program, *aggregate->value->staticAddress, type));
    if (aggregate->value->packedBytes)
      return aggregate->value->packedBytesMatch(type);
    if (type.kind == SemanticType::Array && type.arguments.size() == 1 &&
        type.arrayLengthParameterId == 0 &&
        aggregate->value->kind == ConstantAggregateKind::Array &&
        aggregate->value->elements.size() == type.arrayLength &&
        aggregate->value->fields.empty()) {
      return std::all_of(aggregate->value->elements.begin(),
                         aggregate->value->elements.end(),
                         [&](const ConstantValue &element) {
                           return programConstantMatchesType(
                               element, type.arguments.front(), program);
                         });
    }
    if (type.kind == SemanticType::Enum &&
        aggregate->value->kind == ConstantAggregateKind::PayloadEnum) {
      const auto &node = *aggregate->value;
      if (node.identity != type.enumId || !node.fields.empty())
        return false;
      if (!program)
        return true;
      const auto *enumeration = program->findPayloadEnum(type);
      if (!enumeration || enumeration->requiresActiveCleanup ||
          enumeration->traits.containsBorrowedState ||
          node.variant >= enumeration->variants.size())
        return false;
      const auto &variant = enumeration->variants[node.variant];
      if (node.elements.size() != variant.payloadTypes.size())
        return false;
      for (std::size_t index = 0; index < node.elements.size(); ++index)
        if (!programConstantMatchesType(node.elements[index],
                                        variant.payloadTypes[index], program))
          return false;
      return true;
    }
    if (type.kind != SemanticType::Class || type.classId == 0 ||
        aggregate->value->kind != ConstantAggregateKind::Object ||
        aggregate->value->identity != type.classId ||
        !aggregate->value->elements.empty()) {
      return false;
    }
    if (program == nullptr) {
      return true;
    }
    const auto instance = std::find_if(
        program->classInstances().begin(), program->classInstances().end(),
        [&](const MirClassInstance &candidate) {
          return candidate.declaration == type.classId &&
                 candidate.type == type;
        });
    if (instance == program->classInstances().end() ||
        instance->declaredFields.size() != aggregate->value->fields.size()) {
      return false;
    }
    for (std::size_t index = 0; index < instance->declaredFields.size();
         ++index) {
      const MirClassFieldInfo &expected = instance->declaredFields[index];
      const ConstantAggregateField &field = aggregate->value->fields[index];
      if (field.symbol != expected.symbol ||
          !programConstantMatchesType(field.value, expected.type, program)) {
        return false;
      }
    }
    return true;
  }
  return false;
}

enum class MirLoanFlowState : std::uint8_t {
  Inactive = 1,
  Active = 2,
  Suspended = 4,
  Reserved = 8,
  ParkedActive = 16,
  ParkedSuspended = 32,
  // Joins may carry these sets only for exact conditional temporary-carrier
  // dependencies and their ancestors. No executable access accepts a set.
  MaybeActive = 3,
  MaybeSuspended = 5,
  ActiveOrSuspended = 6,
  MaybeActiveOrSuspended = 7,
};

[[nodiscard]] bool loanFlowContains(MirLoanFlowState state,
                                    MirLoanFlowState member) {
  return (static_cast<unsigned>(state) & static_cast<unsigned>(member)) != 0;
}

using MirLoanState = std::vector<MirLoanFlowState>;

[[nodiscard]] bool isParkedLoan(MirLoanFlowState state) {
  return state == MirLoanFlowState::ParkedActive ||
         state == MirLoanFlowState::ParkedSuspended;
}

struct MirCanonicalPayloadSelection {
  // Inserted at this position among the ordinary field/dereference path.
  std::size_t projectionOffset = 0;
  SemanticType type = SemanticType::Unknown;
  std::size_t variant = 0;
  std::size_t field = 0;

  friend bool operator==(const MirCanonicalPayloadSelection &,
                         const MirCanonicalPayloadSelection &) = default;
};

struct MirCanonicalPlace {
  MirPlaceRootKind root = MirPlaceRootKind::Value;
  HirBindingId binding = 0;
  SymbolId symbol = 0;
  std::size_t capture = 0;
  MirTemporaryId temporary = 0;
  MirValueId value = 0;
  std::vector<MirPlaceProjection> projections;
  std::vector<MirCanonicalPayloadSelection> payloadSelections;
  // Where the path continues from what an accessor call returned: that lies
  // somewhere in the storage named so far, at no known field or element of it.
  std::vector<std::pair<std::size_t, MirLoanId>> accessors;
  MirLoanId throughLoan = 0;
  bool ambiguous = false;
};

[[nodiscard]] std::optional<MirPlaceId>
borrowSourceForValue(const MirBody &body, MirValueId valueId,
                     std::size_t depth) {
  return mir_detail::borrowSourceForValue(body, valueId, depth);
}

[[nodiscard]] MirCanonicalPlace
canonicalPlace(const MirBody &body, MirPlaceId placeId,
               const std::unordered_map<HirBindingId, std::vector<MirLoanId>>
                   &bindingLoans,
               const MirLoanState &state) {
  const auto carrierLoan = [&](HirBindingId binding) {
    const auto found = bindingLoans.find(binding);
    if (found == bindingLoans.end()) {
      return MirLoanId{0};
    }
    MirLoanId candidate = 0;
    for (const MirLoanId loan : found->second) {
      if (state[loan - 1] == MirLoanFlowState::Inactive) {
        continue;
      }
      if (candidate != 0) {
        return MirLoanId{0};
      }
      candidate = loan;
    }
    if (candidate == 0 && found->second.size() == 1) {
      candidate = found->second.front();
    }
    return candidate;
  };

  const auto resolve = [&](const auto &self, MirPlaceId id,
                           std::size_t depth) -> MirCanonicalPlace {
    const MirPlace *place = body.findPlace(id);
    if (place == nullptr ||
        depth > body.places.size() + body.values.size() + body.loans.size()) {
      return {.ambiguous = true};
    }

    if (place->root == MirPlaceRootKind::Value) {
      const MirValue *value = body.findValue(place->value);
      // A raw dereference designates pointee storage, not storage containing
      // the pointer. Following a pointer load's borrow origin here would
      // equate that unsafe pointee with the checked carrier shell and apply
      // the shell's access permissions to unrelated memory.
      const bool rawPointee = std::any_of(
          place->projections.begin(), place->projections.end(),
          [](const MirPlaceProjection &projection) {
            return projection.kind == MirProjectionKind::RawDereference ||
                   projection.kind == MirProjectionKind::RawIndex;
          });
      if (value != nullptr && value->info.category == ValueCategory::Place &&
          !rawPointee) {
        // Storage identity must retain the executable input's projections.
        // A dependency-origin query can deliberately normalize a borrowed
        // carrier back to its owner, losing a nested field in that carrier.
        // Load and borrowed payload projection are storage-alias operations.
        // A Call's argument/receiver does not prove its returned address: keep
        // calls on the separately recorded result-origin path instead.
        std::optional<MirPlaceId> source;
        const MirInstruction *definition =
            mir_detail::definitionFor(body, place->value);
        if (definition != nullptr && definition->operands.size() == 1 &&
            (definition->kind == MirInstructionKind::Load ||
             (definition->kind == MirInstructionKind::Compute &&
              definition->operation == MirOperation::PayloadExtract))) {
          const MirOperand &operand = definition->operands.front();
          if (operand.place != 0 &&
              (operand.kind == MirOperandKind::Copy ||
               operand.kind == MirOperandKind::BorrowRead ||
               operand.kind == MirOperandKind::BorrowWrite))
            source = operand.place;
        }
        if (!source)
          source = borrowSourceForValue(body, place->value, depth + 1);
        if (source && *source != id) {
          auto result = self(self, *source, depth + 1);
          if (definition != nullptr &&
              definition->kind == MirInstructionKind::Compute &&
              definition->operation == MirOperation::PayloadExtract) {
            // The operand is the enum subject, not the selected field's
            // address. Retain the exact typed selector already owned by MIR;
            // program verification separately proves its catalog row and
            // active-variant edge before this identity can authorize code.
            if (!definition->enumOwner || !definition->enumVariant ||
                !definition->payloadIndex || definition->operands.size() != 1 ||
                definition->operands.front().type.kind != SemanticType::Enum ||
                definition->operands.front().type.enumId !=
                    *definition->enumOwner)
              return {.ambiguous = true};
            result.payloadSelections.push_back(
                {.projectionOffset = result.projections.size(),
                 .type = definition->operands.front().type,
                 .variant = *definition->enumVariant,
                 .field = *definition->payloadIndex});
          }
          result.projections.insert(result.projections.end(),
                                    place->projections.begin(),
                                    place->projections.end());
          return result;
        }
      }
    }

    MirLoanId throughLoan = 0;
    std::size_t projectionOffset = 0;
    // A local carrier's reference field designates its recorded external
    // dependency, not storage physically nested below the carrier shell.
    // Preserve the executable field/dereference place, but normalize its
    // overlap identity through the exact field-to-owner publication contract.
    if (place->root == MirPlaceRootKind::Binding) {
      const auto carrier = carrierLoan(place->binding);
      const auto *loan = body.findLoan(carrier);
      if (loan != nullptr && loan->kind == MirLoanKind::Stored &&
          !loan->entry) {
        const auto project = [&](MirPlaceId source,
                                 const std::vector<SymbolId> &fields)
            -> std::optional<MirCanonicalPlace> {
          if (source == 0 || fields.empty() ||
              place->projections.size() <= fields.size())
            return std::nullopt;
          for (std::size_t index = 0; index < fields.size(); ++index)
            if (place->projections[index].kind != MirProjectionKind::Field ||
                place->projections[index].field != fields[index])
              return std::nullopt;
          if (place->projections[fields.size()].kind !=
              MirProjectionKind::Dereference)
            return std::nullopt;
          auto result = self(self, source, depth + 1);
          result.throughLoan = carrier;
          result.projections.insert(result.projections.end(),
                                    place->projections.begin() + fields.size() +
                                        1,
                                    place->projections.end());
          return result;
        };
        if (auto result = project(loan->source, loan->designatedFields))
          return *result;
        for (const auto &dependency : loan->additionalDependencies)
          if (auto result =
                  project(dependency.source, dependency.designatedFields))
            return *result;
      }
      // A by-value local carrier relayed by a reference parameter's entry
      // (its group folded into that entry) stores references into the
      // parameter's referent. A dereferenced reference field of it therefore
      // designates storage below that referent; identify it conservatively
      // as the whole referent plus any further projections.
      const auto *formal =
          loan != nullptr ? body.findPlace(loan->source) : nullptr;
      if (loan != nullptr && loan->kind == MirLoanKind::Parameter &&
          loan->entry && formal != nullptr &&
          formal->root == MirPlaceRootKind::Binding &&
          formal->projections.empty() && formal->binding != place->binding &&
          formal->type.kind == SemanticType::Reference &&
          place->projections.size() >= 2 &&
          place->projections.front().kind == MirProjectionKind::Field &&
          place->projections[1].kind == MirProjectionKind::Dereference) {
        auto result = self(self, loan->source, depth + 1);
        result.throughLoan = carrier;
        result.projections.push_back({.kind = MirProjectionKind::Dereference});
        // Fields below the stored referent are not positioned within the
        // formal's referent; stop at the whole referent.
        return result;
      }
    }
    if (place->root == MirPlaceRootKind::Loan) {
      throughLoan = place->loan;
    } else if (place->root == MirPlaceRootKind::Symbol && place->capture != 0 &&
               !place->projections.empty() &&
               place->projections.front().kind ==
                   MirProjectionKind::Dereference) {
      for (const auto &loan : body.loans) {
        const auto *origin = body.findPlace(loan.source);
        if (loan.entry && loan.kind == MirLoanKind::Parameter && origin &&
            origin->root == MirPlaceRootKind::Symbol &&
            origin->symbol == place->symbol &&
            origin->capture == place->capture && origin->projections.empty()) {
          throughLoan = loan.id;
          projectionOffset = 1;
          break;
        }
      }
    } else if (place->root == MirPlaceRootKind::Binding &&
               !place->projections.empty() &&
               place->projections.front().kind ==
                   MirProjectionKind::Dereference) {
      throughLoan = carrierLoan(place->binding);
      projectionOffset = throughLoan == 0 ? 0 : 1;
    }

    if (throughLoan != 0) {
      const MirLoan *loan = body.findLoan(throughLoan);
      if (loan == nullptr) {
        return {.ambiguous = true};
      }
      if (loan->source == id) {
        // A by-value borrowed-state parameter is an opaque owner-loan root:
        // MIR cannot name the caller's owner place, but the parameter's
        // carrier object is the exact stable root inside this body.  Copies
        // of that carrier resolve back to this same root.  Other self cycles
        // remain malformed rather than being silently accepted.
        const bool opaqueStoredEntry =
            loan->kind == MirLoanKind::Stored && loan->entry &&
            place->root == MirPlaceRootKind::Binding &&
            place->traits.containsBorrowedState &&
            std::find(loan->carriers.begin(), loan->carriers.end(),
                      place->binding) != loan->carriers.end();
        if (!opaqueStoredEntry) {
          return {.ambiguous = true};
        }
        return {.root = place->root,
                .binding = place->binding,
                .symbol = place->symbol,
                .capture = place->capture,
                .temporary = place->temporary,
                .value = place->value,
                .projections = place->projections};
      }
      MirCanonicalPlace result = self(self, loan->source, depth + 1);
      result.throughLoan = throughLoan;
      if (loan->kind == MirLoanKind::CallResult)
        result.accessors.emplace_back(result.projections.size(), loan->id);
      result.projections.insert(
          result.projections.end(),
          place->projections.begin() +
              static_cast<std::ptrdiff_t>(projectionOffset),
          place->projections.end());
      return result;
    }

    return {.root = place->root,
            .binding = place->binding,
            .symbol = place->symbol,
            .capture = place->capture,
            .temporary = place->temporary,
            .value = place->value,
            .projections = place->projections,
            .ambiguous = place->root == MirPlaceRootKind::Loan};
  };
  return resolve(resolve, placeId, 0);
}

[[nodiscard]] MirCanonicalPlace canonicalBorrowOriginPlace(
    const MirBody &body, MirPlaceId placeId,
    const std::unordered_map<HirBindingId, std::vector<MirLoanId>>
        &bindingLoans,
    bool physicalCarrier = false) {
  const auto carrierLoan = [&](HirBindingId binding) {
    const auto found = bindingLoans.find(binding);
    if (found == bindingLoans.end() || found->second.size() != 1) {
      return MirLoanId{0};
    }
    return found->second.front();
  };
  const auto resolve = [&](const auto &self, MirPlaceId id,
                           std::size_t depth) -> MirCanonicalPlace {
    const MirPlace *place = body.findPlace(id);
    if (place == nullptr ||
        depth > body.places.size() + body.values.size() + body.loans.size()) {
      return {.ambiguous = true};
    }

    MirLoanId throughLoan = 0;
    std::size_t projectionOffset = 0;
    if (place->root == MirPlaceRootKind::Loan) {
      throughLoan = place->loan;
    } else if (place->root == MirPlaceRootKind::Binding) {
      const MirLoanId carrier = carrierLoan(place->binding);
      const bool referenceProjection =
          !place->projections.empty() &&
          place->projections.front().kind == MirProjectionKind::Dereference;
      if (carrier != 0 &&
          (referenceProjection ||
           (!physicalCarrier && place->type.kind != SemanticType::Reference &&
            place->traits.containsBorrowedState))) {
        throughLoan = carrier;
        projectionOffset = referenceProjection ? 1 : 0;
      }
    }
    if (place->root == MirPlaceRootKind::Value) {
      const std::optional<MirPlaceId> source =
          borrowSourceForValue(body, place->value, depth + 1);
      if (source && *source != id) {
        MirCanonicalPlace result = self(self, *source, depth + 1);
        result.projections.insert(result.projections.end(),
                                  place->projections.begin(),
                                  place->projections.end());
        return result;
      }
    }
    if (throughLoan != 0) {
      const MirLoan *loan = body.findLoan(throughLoan);
      if (loan == nullptr) {
        return {.ambiguous = true};
      }
      if (loan->source == id) {
        // A by-value borrowed-state parameter is an opaque owner-loan root:
        // MIR cannot name the caller's owner place, but the parameter's
        // carrier object is the exact stable root inside this body.  Copies
        // of that carrier resolve back to this same root.  Other self cycles
        // remain malformed rather than being silently accepted.
        const bool opaqueStoredEntry =
            loan->kind == MirLoanKind::Stored && loan->entry &&
            place->root == MirPlaceRootKind::Binding &&
            place->traits.containsBorrowedState &&
            std::find(loan->carriers.begin(), loan->carriers.end(),
                      place->binding) != loan->carriers.end();
        if (!opaqueStoredEntry) {
          return {.ambiguous = true};
        }
        return {.root = place->root,
                .binding = place->binding,
                .symbol = place->symbol,
                .capture = place->capture,
                .temporary = place->temporary,
                .value = place->value,
                .projections = place->projections};
      }
      MirCanonicalPlace result = self(self, loan->source, depth + 1);
      result.throughLoan = throughLoan;
      result.projections.insert(
          result.projections.end(),
          place->projections.begin() +
              static_cast<std::ptrdiff_t>(projectionOffset),
          place->projections.end());
      return result;
    }
    return {.root = place->root,
            .binding = place->binding,
            .symbol = place->symbol,
            .capture = place->capture,
            .temporary = place->temporary,
            .value = place->value,
            .projections = place->projections,
            .ambiguous = place->root == MirPlaceRootKind::Loan};
  };
  return resolve(resolve, placeId, 0);
}

[[nodiscard]] bool sameCanonicalRoot(const MirCanonicalPlace &left,
                                     const MirCanonicalPlace &right) {
  if (left.ambiguous || right.ambiguous) {
    return true;
  }
  if (left.root != right.root) {
    return false;
  }
  switch (left.root) {
  case MirPlaceRootKind::Binding:
    return left.binding == right.binding;
  case MirPlaceRootKind::Symbol:
    return left.symbol == right.symbol && left.capture == right.capture;
  case MirPlaceRootKind::This:
    return true;
  case MirPlaceRootKind::Temporary:
    return left.temporary == right.temporary;
  case MirPlaceRootKind::Value:
    return left.value == right.value;
  case MirPlaceRootKind::Loan:
    return true;
  }
  return true;
}

[[nodiscard]] bool sameCanonicalPlace(const MirCanonicalPlace &left,
                                      const MirCanonicalPlace &right) {
  if (left.ambiguous || right.ambiguous || !sameCanonicalRoot(left, right) ||
      left.projections.size() != right.projections.size() ||
      left.payloadSelections != right.payloadSelections) {
    return false;
  }
  return std::equal(
      left.projections.begin(), left.projections.end(),
      right.projections.begin(),
      [](const MirPlaceProjection &lhs, const MirPlaceProjection &rhs) {
        return lhs.kind == rhs.kind && lhs.field == rhs.field &&
               lhs.index == rhs.index &&
               lhs.constantIndex == rhs.constantIndex &&
               lhs.selection == rhs.selection;
      });
}

[[nodiscard]] bool sameGlobalBorrowPlace(const BorrowOriginPlace &expected,
                                         const MirCanonicalPlace &actual) {
  if (!expected.valid() || actual.ambiguous ||
      actual.root != MirPlaceRootKind::Symbol || actual.capture != 0 ||
      actual.symbol != expected.root ||
      actual.projections.size() != expected.projections.size()) {
    return false;
  }
  for (std::size_t index = 0; index < expected.projections.size(); ++index) {
    const PlaceProjection &semantic = expected.projections[index];
    const MirPlaceProjection &mir = actual.projections[index];
    switch (semantic.kind) {
    case PlaceProjectionKind::Field:
      if (mir.kind != MirProjectionKind::Field || mir.field != semantic.field) {
        return false;
      }
      break;
    case PlaceProjectionKind::Dereference:
      if (mir.kind != MirProjectionKind::Dereference &&
          mir.kind != MirProjectionKind::RawDereference) {
        return false;
      }
      break;
    case PlaceProjectionKind::ConstantIndex:
      if (mir.kind != MirProjectionKind::Index ||
          mir.constantIndex != semantic.index) {
        return false;
      }
      break;
    case PlaceProjectionKind::DynamicIndex:
      if (mir.kind != MirProjectionKind::Index || mir.constantIndex ||
          mir.selection != semantic.selection) {
        return false;
      }
      break;
    }
  }
  return true;
}

[[nodiscard]] bool canonicalPlacesOverlap(const MirCanonicalPlace &left,
                                          const MirCanonicalPlace &right) {
  if (left.ambiguous || right.ambiguous) {
    return true;
  }
  if (!sameCanonicalRoot(left, right)) {
    return false;
  }
  // Keep overlap conservative at the matched enum subject. Refining exact
  // containment must not expand acceptance of sibling/alternative borrows.
  const auto protectedPrefix = [](const MirCanonicalPlace &place) {
    return place.payloadSelections.empty()
               ? place.projections.size()
               : std::min(place.projections.size(),
                          place.payloadSelections.front().projectionOffset);
  };
  const std::size_t common =
      std::min(protectedPrefix(left), protectedPrefix(right));
  // Paths that continue from different accessor results are not comparable.
  const auto sameAccessorsAt = [&](std::size_t index) {
    const auto at = [&](const MirCanonicalPlace &place) {
      std::vector<MirLoanId> loans;
      for (const auto &[offset, loan] : place.accessors)
        if (offset == index)
          loans.push_back(loan);
      return loans;
    };
    return at(left) == at(right);
  };

  for (std::size_t index = 0; index < common; ++index) {
    if (!sameAccessorsAt(index))
      return true;
    const MirPlaceProjection &lhs = left.projections[index];
    const MirPlaceProjection &rhs = right.projections[index];
    if (lhs.kind == MirProjectionKind::Field &&
        rhs.kind == MirProjectionKind::Field && lhs.field != 0 &&
        rhs.field != 0 && lhs.field != rhs.field) {
      return false;
    }
    if ((lhs.kind == MirProjectionKind::Index ||
         lhs.kind == MirProjectionKind::PackElement) &&
        lhs.kind == rhs.kind && lhs.constantIndex && rhs.constantIndex &&
        lhs.constantIndex != rhs.constantIndex) {
      return false;
    }
    if (lhs.kind != rhs.kind) {
      return true;
    }
  }
  // Two payload fields of one selected alternative are disjoint storage,
  // like two fields of a struct. Different alternatives stay conservative.
  if (!left.payloadSelections.empty() && !right.payloadSelections.empty() &&
      sameAccessorsAt(common)) {
    const MirCanonicalPayloadSelection &lhs = left.payloadSelections.front();
    const MirCanonicalPayloadSelection &rhs = right.payloadSelections.front();
    if (lhs.projectionOffset == rhs.projectionOffset &&
        lhs.projectionOffset == common && lhs.type == rhs.type &&
        lhs.variant == rhs.variant && lhs.field != rhs.field)
      return false;
  }
  return true;
}

[[nodiscard]] bool canonicalPlaceContains(const MirCanonicalPlace &parent,
                                          const MirCanonicalPlace &child) {
  if (parent.ambiguous || child.ambiguous ||
      !sameCanonicalRoot(parent, child) ||
      parent.projections.size() > child.projections.size() ||
      parent.payloadSelections.size() > child.payloadSelections.size()) {
    return false;
  }
  if (!std::equal(parent.payloadSelections.begin(),
                  parent.payloadSelections.end(),
                  child.payloadSelections.begin()))
    return false;
  if (child.payloadSelections.size() > parent.payloadSelections.size() &&
      child.payloadSelections[parent.payloadSelections.size()]
              .projectionOffset < parent.projections.size())
    return false;
  for (std::size_t index = 0; index < parent.projections.size(); ++index) {
    const MirPlaceProjection &outer = parent.projections[index];
    const MirPlaceProjection &inner = child.projections[index];
    if (outer.kind != inner.kind) {
      return false;
    }
    if (outer.kind == MirProjectionKind::Field &&
        (outer.field == 0 || outer.field != inner.field)) {
      return false;
    }
    if ((outer.kind == MirProjectionKind::Index ||
         outer.kind == MirProjectionKind::RawIndex ||
         outer.kind == MirProjectionKind::PackElement) &&
        (outer.kind == MirProjectionKind::RawIndex ||
         (outer.kind != MirProjectionKind::PackElement &&
          !outer.constantIndex && outer.selection == 0))) {
      if (outer.index == 0 || outer.index != inner.index) {
        return false;
      }
    }
    if (outer.kind == MirProjectionKind::Index ||
        outer.kind == MirProjectionKind::PackElement) {
      if (outer.constantIndex != inner.constantIndex ||
          outer.selection != inner.selection) {
        return false;
      }
    }
  }
  return true;
}

[[nodiscard]] std::optional<PlaceKey>
structuralPlaceKey(const MirBody &body, const MirPlace &place) {
  PlaceKey result{.domain = body.placeDomain};
  switch (place.root) {
  case MirPlaceRootKind::Binding:
    if (place.symbol == 0) {
      return std::nullopt;
    }
    result.root = place.symbol;
    break;
  case MirPlaceRootKind::Symbol:
    if (place.symbol == 0) {
      return std::nullopt;
    }
    result.root = place.symbol;
    break;
  case MirPlaceRootKind::This:
    result.receiver = true;
    break;
  case MirPlaceRootKind::Temporary:
  case MirPlaceRootKind::Value:
  case MirPlaceRootKind::Loan:
    return std::nullopt;
  }

  for (const MirPlaceProjection &projection : place.projections) {
    switch (projection.kind) {
    case MirProjectionKind::Field:
      if (projection.field == 0) {
        return std::nullopt;
      }
      result.projections.push_back(
          {.kind = PlaceProjectionKind::Field, .field = projection.field});
      break;
    case MirProjectionKind::Index:
      if (projection.constantIndex) {
        result.projections.push_back(
            {.kind = PlaceProjectionKind::ConstantIndex,
             .index = *projection.constantIndex});
      } else {
        const std::size_t selection =
            projection.selection != 0 ? projection.selection : projection.index;
        if (selection == 0) {
          return std::nullopt;
        }
        result.projections.push_back({.kind = PlaceProjectionKind::DynamicIndex,
                                      .selection = selection});
      }
      break;
    case MirProjectionKind::Dereference:
      result.projections.push_back({.kind = PlaceProjectionKind::Dereference});
      break;
    case MirProjectionKind::PackElement:
      if (!projection.constantIndex) {
        return std::nullopt;
      }
      result.projections.push_back({.kind = PlaceProjectionKind::ConstantIndex,
                                    .index = *projection.constantIndex});
      break;
    case MirProjectionKind::RawIndex:
    case MirProjectionKind::RawDereference:
    case MirProjectionKind::Base:
      return std::nullopt;
    }
  }
  return result;
}

[[nodiscard]] std::optional<PlaceKey> ownershipPlaceKey(const MirBody &body,
                                                        MirPlaceId placeId) {
  const MirPlace *place = body.findPlace(placeId);
  if (place == nullptr) {
    return std::nullopt;
  }
  return place->key ? place->key : structuralPlaceKey(body, *place);
}

struct MirOwnershipPlaceState {
  PlaceKey place;
  OwnershipStateSet state = OwnershipStateSet::Available;
};

using MirOwnershipFlowState = std::vector<MirOwnershipPlaceState>;

[[nodiscard]] OwnershipStateSet
ownershipStateAt(const MirOwnershipFlowState &state, const PlaceKey &place) {
  const auto found = std::find_if(state.begin(), state.end(),
                                  [&](const MirOwnershipPlaceState &candidate) {
                                    return candidate.place == place;
                                  });
  return found == state.end() ? OwnershipStateSet::Available : found->state;
}

void setOwnershipState(MirOwnershipFlowState &state, const PlaceKey &place,
                       OwnershipStateSet value) {
  const auto found = std::find_if(state.begin(), state.end(),
                                  [&](const MirOwnershipPlaceState &candidate) {
                                    return candidate.place == place;
                                  });
  if (value == OwnershipStateSet::Available) {
    if (found != state.end()) {
      state.erase(found);
    }
    return;
  }
  if (found == state.end()) {
    state.push_back({.place = place, .state = value});
  } else {
    found->state = value;
  }
}

[[nodiscard]] bool sameOwnershipState(const MirOwnershipFlowState &left,
                                      const MirOwnershipFlowState &right) {
  return left.size() == right.size() &&
         std::all_of(left.begin(), left.end(),
                     [&](const MirOwnershipPlaceState &candidate) {
                       return ownershipStateAt(right, candidate.place) ==
                              candidate.state;
                     });
}

[[nodiscard]] MirOwnershipFlowState
joinOwnershipState(const MirOwnershipFlowState &left,
                   const MirOwnershipFlowState &right) {
  MirOwnershipFlowState result = left;
  for (MirOwnershipPlaceState &candidate : result) {
    candidate.state =
        candidate.state | ownershipStateAt(right, candidate.place);
  }
  for (const MirOwnershipPlaceState &candidate : right) {
    if (std::none_of(result.begin(), result.end(),
                     [&](const MirOwnershipPlaceState &existing) {
                       return existing.place == candidate.place;
                     })) {
      const OwnershipStateSet joined =
          OwnershipStateSet::Available | candidate.state;
      if (joined != OwnershipStateSet::Available) {
        result.push_back({.place = candidate.place, .state = joined});
      }
    }
  }
  std::erase_if(result, [](const MirOwnershipPlaceState &candidate) {
    return candidate.state == OwnershipStateSet::Available;
  });
  return result;
}

[[nodiscard]] const MirOwnershipPlaceState *
unavailableOwnershipState(const MirOwnershipFlowState &state,
                          const PlaceKey &place,
                          bool includeIndirectDescendants = true) {
  const auto found = std::find_if(
      state.begin(), state.end(), [&](const MirOwnershipPlaceState &candidate) {
        if (candidate.state == OwnershipStateSet::Available) {
          return false;
        }
        const PlaceRelationResult relation =
            placeRelation(candidate.place, place);
        // Observing an owner handle does not read its pointee. This matches
        // semantic projected-place availability and permits checked access to
        // restore a moved pointee field. Whole-owner movement still includes
        // those descendants, and accessing the pointee itself does too.
        if (!includeIndirectDescendants && relation.compatibleDomain &&
            relation.relation == PlaceRelation::RightStrictPrefix &&
            candidate.place.projections[place.projections.size()].kind ==
                PlaceProjectionKind::Dereference) {
          return false;
        }
        return !relation.compatibleDomain ||
               relation.relation != PlaceRelation::Disjoint;
      });
  return found == state.end() ? nullptr : &*found;
}

[[nodiscard]] bool hasDynamicIndex(const PlaceKey &place) {
  return std::any_of(place.projections.begin(), place.projections.end(),
                     [](const PlaceProjection &projection) {
                       return projection.kind ==
                              PlaceProjectionKind::DynamicIndex;
                     });
}

[[nodiscard]] PlaceKey ownershipRoot(PlaceKey place) {
  place.projections.clear();
  return place;
}

[[nodiscard]] bool tracksOwnershipRoot(std::span<const PlaceKey> roots,
                                       const PlaceKey &place) {
  const PlaceKey root = ownershipRoot(place);
  return std::find(roots.begin(), roots.end(), root) != roots.end();
}

void restoreOwnershipPlace(MirOwnershipFlowState &state,
                           const PlaceKey &place) {
  std::erase_if(state, [&](const MirOwnershipPlaceState &candidate) {
    const PlaceRelationResult relation = placeRelation(place, candidate.place);
    return relation.compatibleDomain &&
           (relation.relation == PlaceRelation::Equal ||
            relation.relation == PlaceRelation::LeftStrictPrefix);
  });
}

[[nodiscard]] std::vector<MirBlockId>
ownershipSuccessors(const MirBody &body, const MirTerminator &terminator) {
  std::vector<MirBlockId> result;
  const auto append = [&](MirBlockId target) {
    if (target != 0 &&
        std::find(result.begin(), result.end(), target) == result.end()) {
      result.push_back(target);
    }
  };
  switch (terminator.kind) {
  case MirTerminatorKind::Goto:
  case MirTerminatorKind::ContinueFailure:
  case MirTerminatorKind::Suspend:
  case MirTerminatorKind::ResumeDispatch:
  case MirTerminatorKind::SuspendReturn:
    append(terminator.target);
    break;
  case MirTerminatorKind::Branch:
    // A literal boolean condition has only one executable successor. Keep
    // both structural CFG edges for dominance and loan checking, but do not
    // merge a semantically unreachable loop exit into ownership availability.
    // This is a typed MIR literal proof, not general constant evaluation.
    if (terminator.value && terminator.value->type == SemanticType::Bool) {
      const MirOperand *condition = &*terminator.value;
      std::unordered_set<MirValueId> visited;
      while (condition->kind == MirOperandKind::Value &&
             visited.insert(condition->value).second) {
        const MirValue *value = body.findValue(condition->value);
        const MirBlock *block =
            value == nullptr ? nullptr : body.findBlock(value->definitionBlock);
        const MirInstruction *definition = nullptr;
        if (block != nullptr) {
          const auto found = std::find_if(
              block->instructions.begin(), block->instructions.end(),
              [&](const MirInstruction &instruction) {
                return instruction.id == value->definition &&
                       instruction.result == condition->value;
              });
          if (found != block->instructions.end())
            definition = &*found;
        }
        if (definition == nullptr ||
            definition->kind != MirInstructionKind::Compute ||
            definition->info.type != SemanticType::Bool)
          break;
        if (definition->operation == MirOperation::Identity &&
            definition->operands.size() == 1) {
          condition = &definition->operands.front();
          continue;
        }
        if (definition->operation == MirOperation::Literal &&
            definition->literal) {
          if (const bool *literal = std::get_if<bool>(&*definition->literal)) {
            append(*literal ? terminator.target : terminator.elseTarget);
            return result;
          }
        }
        break;
      }
      if (condition->kind == MirOperandKind::Constant && condition->literal) {
        if (const bool *literal = std::get_if<bool>(&*condition->literal)) {
          append(*literal ? terminator.target : terminator.elseTarget);
          return result;
        }
      }
    }
    append(terminator.target);
    append(terminator.elseTarget);
    break;
  case MirTerminatorKind::Switch:
    append(terminator.target);
    for (const MirSwitchTarget &target : terminator.switchTargets) {
      append(target.target);
    }
    break;
  case MirTerminatorKind::Invoke:
    append(terminator.target);
    append(terminator.elseTarget);
    break;
  case MirTerminatorKind::None:
  case MirTerminatorKind::Return:
  case MirTerminatorKind::PropagateFailure:
  case MirTerminatorKind::Unreachable:
  case MirTerminatorKind::Exit:
  case MirTerminatorKind::ContainFailure:
  case MirTerminatorKind::TerminateCleanupFailure:
    break;
  }
  return result;
}

[[nodiscard]] bool isIntegralInitializationType(const SemanticType &type) {
  switch (type.kind) {
  case SemanticType::Int8:
  case SemanticType::Int16:
  case SemanticType::Int32:
  case SemanticType::Int64:
  case SemanticType::UInt8:
  case SemanticType::UInt16:
  case SemanticType::UInt32:
  case SemanticType::UInt64:
  case SemanticType::Bool:
  case SemanticType::Char:
    return true;
  default:
    return false;
  }
}

[[nodiscard]] bool tracksScalarInitialization(const MirPlace &place) {
  if ((place.root != MirPlaceRootKind::Binding &&
       place.root != MirPlaceRootKind::Temporary) ||
      !place.projections.empty() || place.traits.drop != DropKind::Trivial ||
      place.traits.containsBorrowedState ||
      (place.key && (place.key->receiver || !place.key->projections.empty()))) {
    return false;
  }
  return isIntegralInitializationType(place.type) ||
         place.type.kind == SemanticType::Float ||
         place.type.kind == SemanticType::Double ||
         place.type.kind == SemanticType::RawPointer ||
         place.type.kind == SemanticType::NullPtr;
}

[[nodiscard]] bool sameScalarInitializationStorage(const MirPlace &left,
                                                   const MirPlace &right) {
  if (left.root != right.root) {
    return false;
  }
  if (left.root == MirPlaceRootKind::Temporary) {
    return left.temporary != 0 && left.temporary == right.temporary;
  }
  if (left.root != MirPlaceRootKind::Binding) {
    return false;
  }
  if (left.key && right.key) {
    return *left.key == *right.key;
  }
  return left.binding != 0 && left.binding == right.binding;
}

// One ownership state per drop obligation, kept per block.
using MirLifecycleState = mir_flow::SharedArray<OwnershipStateSet>;

struct MirPlaceObservationSink {
  using Point = mir_detail::MirDebugPoint;
  using Query = mir_detail::MirExistingPlaceQuery;
  using PointKey = std::tuple<MirBlockId, MirInstructionId, bool, bool>;
  const MirBody &body;
  std::span<const Query> requests;
  std::map<PointKey, std::vector<std::size_t>> byPoint;
  std::vector<MirPlaceId> roots;
  std::vector<bool> covered;
  std::vector<std::vector<MirDropObligationId>> lifetimes;
  std::vector<std::pair<MirPlaceId, MirDropObligationId>> lifetimeRoots;
  std::vector<std::optional<bool>> initialized;
  std::vector<std::optional<bool>> readable;
  std::vector<std::optional<bool>> borrowReadable;
  std::map<MirBlockId, std::vector<Query>> borrowStops;
  std::vector<Query> stops;

  MirPlaceObservationSink(const MirBody &body, std::span<const Query> requests,
                          std::span<const MirPlaceId> entries = {})
      : body(body), requests(requests), covered(requests.size()),
        lifetimes(requests.size()), initialized(requests.size()),
        readable(requests.size()), borrowReadable(requests.size()) {
    std::unordered_map<MirPlaceId, bool> coverage;
    std::unordered_map<MirPlaceId, std::vector<MirDropObligationId>>
        lifetimeForPlace;
    for (const auto &request : requests) {
      if (coverage.contains(request.place))
        continue;
      const auto *place = body.findPlace(request.place);
      MirDropObligationId lifetime = 0;
      if (place && place->key && place->key->valid() &&
          (place->root == MirPlaceRootKind::Binding ||
           place->root == MirPlaceRootKind::Temporary) &&
          place->projections.empty() && !place->key->receiver &&
          place->key->projections.empty() &&
          !place->traits.containsBorrowedState) {
        for (const auto &drop : body.dropObligations) {
          const auto *storage = body.findPlace(drop.place);
          if ((drop.kind != MirDropObligationKind::Binding &&
               drop.kind != MirDropObligationKind::Value) ||
              !storage || storage->key != place->key ||
              storage->type != place->type)
            continue;
          if (lifetime) {
            lifetime = 0;
            break;
          }
          lifetime = drop.id;
        }
      }
      std::vector<MirDropObligationId> obligations;
      if (lifetime)
        obligations.push_back(lifetime);
      // Program entry proof checks every concrete owned pack element against
      // its exact entry-active obligation. Observe their conjunction without
      // creating a separate ownership transfer rule for the grouped source
      // local.
      if (place && place->type.kind == SemanticType::TypePack &&
          std::find(entries.begin(), entries.end(), request.place) !=
              entries.end())
        for (const auto &drop : body.dropObligations) {
          const auto *storage = body.findPlace(drop.place);
          if (!storage || !storage->key || !place->key)
            continue;
          const auto relation = placeRelation(*storage->key, *place->key);
          if (relation.compatibleDomain &&
              relation.relation != PlaceRelation::Disjoint)
            obligations.push_back(drop.id);
        }
      lifetimeForPlace.emplace(request.place, std::move(obligations));
      coverage.try_emplace(
          request.place,
          place &&
              (lifetime || (tracksScalarInitialization(*place) &&
                            isIntegralInitializationType(place->type))) &&
              place->key && place->key->valid());
    }
    // A dropped scalar needs a unique canonical lifetime, not just the
    // initialization pass's storage bit.
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions)
        if (instruction.kind == MirInstructionKind::Drop &&
            instruction.destination)
          if (const auto *destination =
                  body.findPlace(*instruction.destination))
            for (auto &[id, supported] : coverage)
              if (supported && lifetimeForPlace.at(id).empty() &&
                  sameScalarInitializationStorage(*body.findPlace(id),
                                                  *destination))
                supported = false;
    for (std::size_t i = 0; i < requests.size(); ++i) {
      const auto &request = requests[i];
      const auto *place = body.findPlace(request.place);
      const bool entry = std::find(entries.begin(), entries.end(),
                                   request.place) != entries.end();
      covered[i] = coverage.at(request.place) ||
                   (entry && place && place->key && place->key->valid());
      if (entry)
        initialized[i] = true;
      lifetimes[i] = lifetimeForPlace.at(request.place);
      byPoint[{request.point.block, request.point.instruction,
               request.point.after, request.point.blockEntry}]
          .push_back(i);
      if (covered[i] &&
          std::find(roots.begin(), roots.end(), request.place) == roots.end()) {
        roots.push_back(request.place);
        for (const auto lifetime : lifetimes[i])
          lifetimeRoots.emplace_back(request.place, lifetime);
      }
    }
  }

  template <typename Observe> void at(Point point, Observe observe) {
    const auto found = byPoint.find(
        {point.block, point.instruction, point.after, point.blockEntry});
    if (found != byPoint.end())
      for (const auto index : found->second)
        if (covered[index])
          observe(index, requests[index].place);
  }

  void initialization(Point point, const std::vector<std::size_t> &storage,
                      const std::vector<bool> &state, bool entry = false) {
    at(point, [&](std::size_t index, MirPlaceId place) {
      if (lifetimes[index].empty() && storage[place - 1] < state.size())
        initialized[index] = state[storage[place - 1]];
    });
    if (entry)
      for (const auto place : roots)
        if (storage[place - 1] < state.size() && !state[storage[place - 1]])
          stops.push_back({place, point});
  }

  void lifecycle(Point point, const MirLifecycleState &state,
                 bool cut = false) {
    at(point, [&](std::size_t index, MirPlaceId) {
      if (!lifetimes[index].empty())
        initialized[index] = std::all_of(
            lifetimes[index].begin(), lifetimes[index].end(),
            [&](const auto lifetime) {
              return lifetime <= state.size() &&
                     state[lifetime - 1].definitely(OwnershipState::Available);
            });
    });
    if (cut)
      for (const auto &[place, lifetime] : lifetimeRoots)
        if (lifetime <= state.size() &&
            !state[lifetime - 1].definitely(OwnershipState::Available))
          stops.push_back({place, point});
  }

  template <typename CanRead>
  void borrowing(Point point, CanRead canRead, bool cut = false) {
    at(point, [&](std::size_t index, MirPlaceId place) {
      borrowReadable[index] = canRead(place);
    });
    if (cut)
      for (const auto place : roots)
        if (!canRead(place))
          borrowStops[point.block].push_back({place, point});
  }

  void ownership(Point point, const MirOwnershipFlowState &state,
                 bool entry = false) {
    at(point, [&](std::size_t index, MirPlaceId place) {
      readable[index] =
          unavailableOwnershipState(state, *body.findPlace(place)->key, true) ==
          nullptr;
    });
    if (entry)
      for (const auto place : roots)
        if (unavailableOwnershipState(state, *body.findPlace(place)->key, true))
          stops.push_back({place, point});
  }

  void ownershipCut(Point point, const MirOwnershipFlowState &state,
                    const PlaceKey &changed) {
    for (const auto place : roots) {
      const auto &key = *body.findPlace(place)->key;
      const auto relation = placeRelation(changed, key);
      if (relation.compatibleDomain &&
          relation.relation != PlaceRelation::Disjoint &&
          unavailableOwnershipState(state, key, true))
        stops.push_back({place, point});
    }
  }

  void finish(mir_detail::MirExistingPlaceQueryBatch &batch) {
    using Readability = mir_detail::MirDebugReadability;
    for (std::size_t i = 0; i < requests.size(); ++i) {
      auto state = Readability::Unknown;
      if (batch.verification.valid() && covered[i]) {
        if ((initialized[i] && !*initialized[i]) ||
            (readable[i] && !*readable[i]) ||
            (borrowReadable[i] && !*borrowReadable[i]))
          state = Readability::Unavailable;
        else if (initialized[i].value_or(false) &&
                 readable[i].value_or(false) &&
                 borrowReadable[i].value_or(false))
          state = Readability::DefinitelyReadable;
      }
      using Reason = mir_detail::MirDebugAvailabilityReason;
      batch.requested.push_back(
          {requests[i], state,
           state == Readability::DefinitelyReadable ? Reason::Readable
           : state == Readability::Unavailable      ? Reason::Inactive
                                                    : Reason::Unproven});
    }
    if (!batch.verification.valid())
      return;
    for (auto &[block, cuts] : borrowStops)
      stops.insert(stops.end(), cuts.begin(), cuts.end());
    const auto key = [](const Query &query) {
      return std::tuple{query.place, query.point.block, query.point.instruction,
                        query.point.after, query.point.blockEntry};
    };
    std::sort(stops.begin(), stops.end(),
              [&](const auto &left, const auto &right) {
                return key(left) < key(right);
              });
    stops.erase(std::unique(stops.begin(), stops.end()), stops.end());
    batch.requiredStops = std::move(stops);
  }
};

[[nodiscard]] MirVerificationResult
verifyMirScalarInitializationFlow(const MirBody &body, std::size_t owner,
                                  MirPlaceObservationSink *observations) {
  if (body.entry == 0 || body.entry > body.blocks.size()) {
    return failure(body, owner,
                   "scalar initialization flow has an invalid entry block");
  }
  constexpr std::size_t noStorage = std::numeric_limits<std::size_t>::max();
  std::vector<std::size_t> storageForPlace(body.places.size(), noStorage);
  std::vector<MirPlaceId> representatives;
  std::vector<bool> initial;
  for (const MirPlace &place : body.places) {
    if (place.id == 0 || place.id > body.places.size() ||
        !tracksScalarInitialization(place)) {
      continue;
    }
    // Full-expression value temporaries use the lifecycle verifier's exact
    // Initialize/Drop flow, including conditional creation and failed
    // producers. Do not impose the unrelated local-scalar Initialize
    // instruction protocol on a producer that initializes its destination
    // through lifecycle events.
    if (place.root == MirPlaceRootKind::Temporary &&
        std::any_of(body.dropObligations.begin(), body.dropObligations.end(),
                    [&](const auto &drop) {
                      return drop.kind == MirDropObligationKind::Value &&
                             drop.place == place.id &&
                             drop.value == place.sourceValue &&
                             drop.fullExpression != 0;
                    }))
      continue;
    const auto existing =
        std::find_if(representatives.begin(), representatives.end(),
                     [&](MirPlaceId representative) {
                       return sameScalarInitializationStorage(
                           place, body.places[representative - 1]);
                     });
    const std::size_t storage = existing == representatives.end()
                                    ? representatives.size()
                                    : static_cast<std::size_t>(std::distance(
                                          representatives.begin(), existing));
    if (existing == representatives.end()) {
      representatives.push_back(place.id);
      initial.push_back(false);
    }
    storageForPlace[place.id - 1] = storage;
    initial[storage] = initial[storage] || place.initiallyAvailable;
  }

  const auto applyInstruction =
      [&](std::vector<bool> &available, const MirBlock *block,
          const MirInstruction &instruction) -> MirVerificationResult {
    const auto requireAvailable =
        [&](const MirOperand &operand) -> std::optional<MirVerificationResult> {
      // A local checked reference needs an initialized referent just as a
      // staged call input does. Checking only invocations misses a removed
      // Initialize followed by Borrow: later loads name the reference's
      // projected place rather than this tracked scalar storage.
      const bool referenceInput =
          (operand.kind == MirOperandKind::BorrowRead ||
           operand.kind == MirOperandKind::BorrowWrite) &&
          (orderedInvocation(instruction) ||
           instruction.kind == MirInstructionKind::CallInput ||
           instruction.kind == MirInstructionKind::Borrow);
      if ((operand.kind != MirOperandKind::Copy &&
           operand.kind != MirOperandKind::Move && !referenceInput) ||
          operand.place == 0 || operand.place > storageForPlace.size()) {
        return std::nullopt;
      }
      const std::size_t storage = storageForPlace[operand.place - 1];
      if (storage == noStorage || available[storage]) {
        return std::nullopt;
      }
      return failure(body, owner,
                     "place access requires a definitely initialized "
                     "scalar place",
                     block->id, instruction.id);
    };
    if (instruction.receiver) {
      if (std::optional<MirVerificationResult> invalid =
              requireAvailable(*instruction.receiver)) {
        return std::move(*invalid);
      }
    }
    for (const MirOperand &operand : instruction.operands) {
      if (std::optional<MirVerificationResult> invalid =
              requireAvailable(operand)) {
        return std::move(*invalid);
      }
    }
    if (instruction.destination &&
        (instruction.kind == MirInstructionKind::Initialize ||
         instruction.kind == MirInstructionKind::Assign) &&
        *instruction.destination != 0 &&
        *instruction.destination <= storageForPlace.size() &&
        storageForPlace[*instruction.destination - 1] != noStorage) {
      const std::size_t storage = storageForPlace[*instruction.destination - 1];
      if (instruction.kind == MirInstructionKind::Initialize &&
          instruction.operands.empty()) {
        const MirPlace *destination = body.findPlace(*instruction.destination);
        if (body.kind == MirBodyKind::Module &&
            block->programInitializationStep != 0 && destination != nullptr &&
            destination->root == MirPlaceRootKind::Binding &&
            destination->projections.empty() &&
            !destination->initiallyAvailable) {
          available[storage] = true;
        }
        return {};
      }
      const bool initialized = available[storage];
      if (instruction.kind == MirInstructionKind::Assign && !initialized) {
        return failure(body, owner,
                       "assignment requires a definitely initialized "
                       "scalar destination",
                       block->id, instruction.id);
      }
      available[storage] = true;
    }
    return {};
  };

  std::vector<std::optional<std::vector<bool>>> entryStates(body.blocks.size());
  entryStates[body.entry - 1] = std::move(initial);
  std::queue<MirBlockId> pending;
  pending.push(body.entry);

  while (!pending.empty()) {
    const MirBlockId blockId = pending.front();
    pending.pop();
    const MirBlock *block = body.findBlock(blockId);
    if (block == nullptr || !entryStates[blockId - 1]) {
      continue;
    }
    std::vector<bool> available = *entryStates[blockId - 1];
    for (const MirInstruction &instruction : block->instructions) {
      if (auto checked = applyInstruction(available, block, instruction);
          !checked.valid())
        return checked;
    }

    if (block->terminator.value) {
      const MirOperand &operand = *block->terminator.value;
      if ((operand.kind == MirOperandKind::Copy ||
           operand.kind == MirOperandKind::Move) &&
          operand.place != 0 && operand.place <= storageForPlace.size() &&
          storageForPlace[operand.place - 1] != noStorage &&
          !available[storageForPlace[operand.place - 1]]) {
        return failure(body, owner,
                       "terminator place access requires a definitely "
                       "initialized scalar place",
                       block->id);
      }
    }

    for (const MirBlockId successor :
         ownershipSuccessors(body, block->terminator)) {
      if (successor == 0 || successor > body.blocks.size()) {
        continue;
      }
      std::optional<std::vector<bool>> &incoming = entryStates[successor - 1];
      if (!incoming) {
        incoming = available;
        pending.push(successor);
        continue;
      }
      std::vector<bool> merged = *incoming;
      for (std::size_t index = 0; index < merged.size(); ++index) {
        merged[index] = merged[index] && available[index];
      }
      if (merged != *incoming) {
        incoming = std::move(merged);
        pending.push(successor);
      }
    }
  }
  if (observations)
    for (const auto &block : body.blocks) {
      if (!entryStates[block.id - 1])
        continue;
      auto state = *entryStates[block.id - 1];
      observations->initialization({block.id, 0, false, true}, storageForPlace,
                                   state, true);
      for (const auto &instruction : block.instructions) {
        observations->initialization({block.id, instruction.id, false},
                                     storageForPlace, state);
        if (auto checked = applyInstruction(state, &block, instruction);
            !checked.valid())
          return checked;
        observations->initialization({block.id, instruction.id, true},
                                     storageForPlace, state);
      }
      observations->initialization({block.id, 0, false}, storageForPlace,
                                   state);
    }
  return {};
}

[[nodiscard]] MirVerificationResult
verifyMirOwnershipFlow(const MirBody &body, std::size_t owner,
                       MirPlaceObservationSink *observations) {
  std::vector<PlaceKey> trackedRoots;
  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &instruction : block.instructions) {
      if (!instruction.ownership ||
          (instruction.ownership->kind != OwnershipEventKind::Move &&
           instruction.ownership->kind !=
               OwnershipEventKind::ConsumeReceiver)) {
        continue;
      }
      PlaceKey root = ownershipRoot(instruction.ownership->place);
      if (root.valid() && std::find(trackedRoots.begin(), trackedRoots.end(),
                                    root) == trackedRoots.end()) {
        trackedRoots.push_back(std::move(root));
      }
    }
  }
  // A place borrowed for a call is read before later inputs are evaluated and
  // used by the call after them.
  std::vector<MirPlaceId> stagedBorrows(body.values.size() + 1);
  for (const MirBlock &block : body.blocks)
    for (const MirInstruction &instruction : block.instructions)
      if (instruction.kind == MirInstructionKind::CallInput &&
          (instruction.callInputKind == HirCallInputKind::ReadBorrow ||
           instruction.callInputKind == HirCallInputKind::MutableBorrow) &&
          instruction.result && *instruction.result < stagedBorrows.size() &&
          instruction.operands.size() == 1)
        stagedBorrows[*instruction.result] = instruction.operands.front().place;
  std::vector<std::optional<MirOwnershipFlowState>> entryStates(
      body.blocks.size());
  MirOwnershipFlowState initialState;
  for (const MirPlace &place : body.places) {
    if (place.key && place.root == MirPlaceRootKind::Binding &&
        place.projections.empty() && !place.initiallyAvailable &&
        tracksOwnershipRoot(trackedRoots, *place.key)) {
      setOwnershipState(initialState, *place.key,
                        OwnershipStateSet::Uninitialized);
    }
  }
  entryStates[body.entry - 1] = std::move(initialState);
  std::queue<MirBlockId> pending;
  pending.push(body.entry);

  bool validating = false;
  const auto requireAvailable =
      [&](const MirOwnershipFlowState &state, MirPlaceId placeId,
          const MirBlock &block, const MirInstruction &instruction,
          std::string_view operation,
          bool includeIndirectDescendants =
              false) -> std::optional<MirVerificationResult> {
    if (!validating)
      return std::nullopt;
    const std::optional<PlaceKey> place = ownershipPlaceKey(body, placeId);
    if (!place) {
      return std::nullopt;
    }
    if (const MirOwnershipPlaceState *unavailable = unavailableOwnershipState(
            state, *place, includeIndirectDescendants)) {
      return failure(body, owner,
                     std::string(operation) +
                         " requires a definitely available place (state " +
                         std::to_string(unavailable->state.bits) + ")",
                     block.id, instruction.id);
    }
    return std::nullopt;
  };

  // First solve availability for the complete executable CFG. Checking an
  // exact semantic before-state while only one predecessor has arrived would
  // reject a valid Available|Moved join (for example a conditional break).
  // The second pass validates operations against those stable entry states;
  // transfers are still derived from MIR operations, never from event.after.
  for (const bool validationPass : {false, true}) {
    validating = validationPass;
    if (validating) {
      for (const MirBlock &block : body.blocks)
        if (entryStates[block.id - 1])
          pending.push(block.id);
    }
    while (!pending.empty()) {
      const MirBlockId blockId = pending.front();
      pending.pop();
      const MirBlock *block = body.findBlock(blockId);
      if (block == nullptr || !entryStates[blockId - 1]) {
        continue;
      }
      MirOwnershipFlowState state = *entryStates[blockId - 1];

      if (validating && observations)
        observations->ownership({blockId, 0, false, true}, state, true);

      for (const MirInstruction &instruction : block->instructions) {
        struct Observation {
          MirPlaceObservationSink *sink;
          mir_detail::MirDebugPoint point;
          const MirOwnershipFlowState &state;
          ~Observation() {
            if (sink)
              sink->ownership(point, state);
          }
        } observation{validating ? observations : nullptr,
                      {blockId, instruction.id, true},
                      state};
        if (observation.sink)
          observation.sink->ownership({blockId, instruction.id, false}, state);
        if (instruction.ownership &&
            (!instruction.ownership->place.valid() ||
             instruction.ownership->place.domain != body.placeDomain)) {
          return failure(body, owner,
                         "ownership event has an invalid place domain or key",
                         block->id, instruction.id);
        }
        if (instruction.ownership && !instruction.ownership->reachable) {
          continue;
        }
        const auto checkOperand = [&](const MirOperand &operand)
            -> std::optional<MirVerificationResult> {
          switch (operand.kind) {
          case MirOperandKind::Address:
          case MirOperandKind::Copy:
          case MirOperandKind::BorrowRead:
          case MirOperandKind::BorrowWrite:
            return requireAvailable(state, operand.place, *block, instruction,
                                    "place access");
          case MirOperandKind::Value:
            return instruction.kind != MirInstructionKind::Call ||
                           operand.value >= stagedBorrows.size() ||
                           stagedBorrows[operand.value] == 0
                       ? std::nullopt
                       : requireAvailable(state, stagedBorrows[operand.value],
                                          *block, instruction, "call input");
          case MirOperandKind::Move:
          case MirOperandKind::Constant:
            return std::nullopt;
          case MirOperandKind::Loan:
            return operand.place == 0
                       ? std::nullopt
                       : requireAvailable(state, operand.place, *block,
                                          instruction,
                                          "reference address source");
          }
          return std::nullopt;
        };
        if (instruction.receiver) {
          if (std::optional<MirVerificationResult> invalid =
                  checkOperand(*instruction.receiver)) {
            return std::move(*invalid);
          }
        }
        for (const MirOperand &operand : instruction.operands) {
          if (std::optional<MirVerificationResult> invalid =
                  checkOperand(operand)) {
            return std::move(*invalid);
          }
        }

        const bool retainedReceiver =
            instruction.kind == MirInstructionKind::CallInput &&
            instruction.callInputKind == HirCallInputKind::RetainedReceiver;
        if ((instruction.kind == MirInstructionKind::Move ||
             retainedReceiver) &&
            !instruction.operands.empty()) {
          const MirPlaceId source =
              retainedReceiver && instruction.retainedOwnerPlace
                  ? *instruction.retainedOwnerPlace
                  : instruction.operands.front().place;
          const std::optional<PlaceKey> place = ownershipPlaceKey(body, source);
          if (!place) {
            continue;
          }
          if (hasDynamicIndex(*place)) {
            return failure(body, owner,
                           "move uses a dynamic-index place without an alias "
                           "proof",
                           block->id, instruction.id);
          }
          if (std::optional<MirVerificationResult> invalid = requireAvailable(
                  state, source, *block, instruction, "move", true)) {
            return std::move(*invalid);
          }
          if (!instruction.ownership ||
              instruction.ownership->kind !=
                  (retainedReceiver ? OwnershipEventKind::ConsumeReceiver
                                    : OwnershipEventKind::Move) ||
              instruction.ownership->place != *place ||
              instruction.ownership->before != OwnershipStateSet::Available ||
              instruction.ownership->after != OwnershipStateSet::Moved) {
            return failure(body, owner,
                           "move does not preserve its semantic ownership "
                           "event and place identity",
                           block->id, instruction.id);
          }
          setOwnershipState(state, *place, OwnershipStateSet::Moved);
          if (observation.sink)
            observation.sink->ownershipCut({blockId, instruction.id, true},
                                           state, *place);
          continue;
        }

        if (instruction.destination) {
          const std::optional<PlaceKey> destination =
              ownershipPlaceKey(body, *instruction.destination);
          if (!destination) {
            continue;
          }
          if (instruction.kind == MirInstructionKind::Initialize) {
            const MirPlace *destinationPlace =
                body.findPlace(*instruction.destination);
            // Lexical-drop bindings always spell their scope end as a Drop, so
            // an Initialize must only ever see storage the flow model already
            // proved uninitialized. Trivially dropped bindings deliberately
            // leave scope without any MIR instruction: a block-scoped local
            // that was moved (or conditionally moved) still carries Moved
            // state across a loop back edge even though its lifetime ended at
            // the closing brace. Their re-initialization at the declaration is
            // the implicit scope end, so it may begin from any prior state.
            if (validating && tracksOwnershipRoot(trackedRoots, *destination) &&
                destinationPlace != nullptr &&
                destinationPlace->root == MirPlaceRootKind::Binding &&
                destinationPlace->projections.empty() &&
                !destinationPlace->initiallyAvailable &&
                destinationPlace->traits.drop == DropKind::Lexical &&
                !ownershipStateAt(state, *destination)
                     .definitely(OwnershipState::Uninitialized)) {
              return failure(body, owner,
                             "initialization targets a place whose lifetime is "
                             "already active",
                             block->id, instruction.id);
            }
            restoreOwnershipPlace(state, *destination);
          } else if (instruction.kind == MirInstructionKind::Drop) {
            if (validating && tracksOwnershipRoot(trackedRoots, *destination) &&
                ownershipStateAt(state, *destination)
                    .contains(OwnershipState::Uninitialized)) {
              return failure(body, owner,
                             "drop requires a definitely active place lifetime",
                             block->id, instruction.id);
            }
            restoreOwnershipPlace(state, *destination);
            if (tracksOwnershipRoot(trackedRoots, *destination)) {
              setOwnershipState(state, *destination,
                                OwnershipStateSet::Uninitialized);
              if (observation.sink)
                observation.sink->ownershipCut({blockId, instruction.id, true},
                                               state, *destination);
            }
          } else if (instruction.kind == MirInstructionKind::Assign &&
                     instruction.operation == MirOperation::Assign) {
            if (!tracksOwnershipRoot(trackedRoots, *destination)) {
              continue;
            }
            const bool indexedOwnershipPlace = std::any_of(
                destination->projections.begin(),
                destination->projections.end(),
                [](const PlaceProjection &projection) {
                  return projection.kind ==
                             PlaceProjectionKind::ConstantIndex ||
                         projection.kind == PlaceProjectionKind::DynamicIndex;
                });
            if (indexedOwnershipPlace && !instruction.ownership) {
              return failure(body, owner,
                             "assignment does not preserve its semantic "
                             "reinitialization event and place identity",
                             block->id, instruction.id);
            }
            if (!instruction.ownership) {
              continue;
            }
            if (validating && (instruction.ownership->kind !=
                                   OwnershipEventKind::Reinitialize ||
                               instruction.ownership->place != *destination ||
                               instruction.ownership->before !=
                                   ownershipStateAt(state, *destination) ||
                               instruction.ownership->after !=
                                   OwnershipStateSet::Available)) {
              return failure(body, owner,
                             "assignment ownership event disagrees with its "
                             "destination place",
                             block->id, instruction.id);
            }
            const MirOwnershipPlaceState *unavailableAncestor =
                unavailableOwnershipState(state, *destination);
            if (validating && unavailableAncestor != nullptr) {
              const PlaceRelationResult relation =
                  placeRelation(unavailableAncestor->place, *destination);
              if (!relation.compatibleDomain ||
                  relation.relation == PlaceRelation::LeftStrictPrefix ||
                  relation.relation == PlaceRelation::MayAlias) {
                return failure(body, owner,
                               "assignment cannot prove that its destination "
                               "is independent of unavailable storage",
                               block->id, instruction.id);
              }
            }
            restoreOwnershipPlace(state, *destination);
          } else if (instruction.kind == MirInstructionKind::Assign ||
                     instruction.kind == MirInstructionKind::Modify) {
            if (std::optional<MirVerificationResult> invalid =
                    requireAvailable(state, *instruction.destination, *block,
                                     instruction, "mutation")) {
              return std::move(*invalid);
            }
          }
        }
      }

      if (validating && observations)
        observations->ownership({blockId, 0, false}, state);
      if (validating)
        continue;
      for (const MirBlockId successor :
           ownershipSuccessors(body, block->terminator)) {
        if (successor == 0 || successor > body.blocks.size()) {
          continue;
        }
        std::optional<MirOwnershipFlowState> &incoming =
            entryStates[successor - 1];
        const MirOwnershipFlowState merged =
            incoming ? joinOwnershipState(*incoming, state) : state;
        if (!incoming || !sameOwnershipState(*incoming, merged)) {
          incoming = merged;
          pending.push(successor);
        }
      }
    }
  }
  return {};
}

[[nodiscard]] MirLoanId dependencyAuthority(const MirBody &body,
                                            MirPlaceId sourceId);

// A composed stored value can retain independently borrowed inputs. Its
// primary parent does not enclose the other referents: each Loan-rooted
// dependency already names the authority through which that input was
// obtained. Retain those identities, rather than pretending that every
// reference field is a projection of the first input.
[[nodiscard]] std::vector<MirLoanId>
additionalLoanAuthorities(const MirBody &body, const MirLoan &loan) {
  std::vector<MirLoanId> result;
  // Entry loans describe caller-proven dependencies; escaping publications
  // transfer them out of this body instead of retaining a local reborrow.
  if ((loan.kind != MirLoanKind::Stored && !loan.referenceSelection) ||
      loan.entry || loan.escapes)
    return result;
  for (const auto &dependency : loan.additionalDependencies) {
    const auto authority = dependency.parent != 0
                               ? dependency.parent
                               : dependencyAuthority(body, dependency.source);
    // A group with no parent borrows the storage its references name.
    if (authority != 0 && authority != loan.parent &&
        (loan.referenceSelection || loan.parent || dependency.parent ||
         !mirRootedGroup(body, loan, authority)) &&
        std::find(result.begin(), result.end(), authority) == result.end())
      result.push_back(authority);
  }
  return result;
}

[[nodiscard]] bool isLoanAncestor(const MirBody &body, MirLoanId ancestor,
                                  MirLoanId descendant) {
  if (ancestor == 0 || descendant == 0 || ancestor == descendant) {
    return false;
  }
  std::unordered_set<MirLoanId> visited;
  std::vector<MirLoanId> pending;
  auto current = descendant;
  while (current != 0 || !pending.empty()) {
    if (current == 0) {
      current = pending.back();
      pending.pop_back();
    }
    if (!visited.insert(current).second) {
      current = 0;
      continue;
    }
    const MirLoan *loan = body.findLoan(current);
    if (loan == nullptr) {
      current = 0;
      continue;
    }
    if (loan->parent == ancestor)
      return true;
    const auto additional = additionalLoanAuthorities(body, *loan);
    if (std::find(additional.begin(), additional.end(), ancestor) !=
        additional.end())
      return true;
    pending.insert(pending.end(), additional.begin(), additional.end());
    current = loan->parent;
  }
  return false;
}

[[nodiscard]] std::vector<MirBlockId>
successors(const MirTerminator &terminator) {
  switch (terminator.kind) {
  case MirTerminatorKind::Goto:
    return {terminator.target};
  case MirTerminatorKind::Branch:
    return {terminator.target, terminator.elseTarget};
  case MirTerminatorKind::Switch: {
    std::vector<MirBlockId> result{terminator.target};
    result.reserve(terminator.switchTargets.size() + 1);
    for (const MirSwitchTarget &target : terminator.switchTargets) {
      result.push_back(target.target);
    }
    return result;
  }
  case MirTerminatorKind::Invoke:
    return {terminator.target, terminator.elseTarget};
  case MirTerminatorKind::ContinueFailure:
  case MirTerminatorKind::Suspend:
  case MirTerminatorKind::ResumeDispatch:
  case MirTerminatorKind::SuspendReturn:
    return {terminator.target};
  case MirTerminatorKind::None:
  case MirTerminatorKind::Return:
  case MirTerminatorKind::PropagateFailure:
  case MirTerminatorKind::Unreachable:
  case MirTerminatorKind::Exit:
  case MirTerminatorKind::ContainFailure:
  case MirTerminatorKind::TerminateCleanupFailure:
    return {};
  }
  return {};
}

// Each block's predecessors in body order, each listed once.
using MirBlockPredecessors =
    std::unordered_map<MirBlockId, std::vector<const MirBlock *>>;

[[nodiscard]] MirBlockPredecessors blockPredecessors(const MirBody &body) {
  MirBlockPredecessors predecessors;
  for (const MirBlock &candidate : body.blocks) {
    const std::vector<MirBlockId> outgoing = successors(candidate.terminator);
    for (auto target = outgoing.begin(); target != outgoing.end(); ++target) {
      if (std::find(outgoing.begin(), target, *target) == target) {
        predecessors[*target].push_back(&candidate);
      }
    }
  }
  return predecessors;
}

// A cleanup drain may continue backward only through a block's sole
// predecessor, and only when that predecessor is an Invoke whose normal edge
// enters the block under the same active failure.
[[nodiscard]] const MirBlock *
soleInvokePredecessor(const MirBlockPredecessors &predecessors,
                      const MirBlock &block) {
  const auto incoming = predecessors.find(block.id);
  if (incoming == predecessors.end() || incoming->second.size() != 1) {
    return nullptr;
  }
  const MirBlock *candidate = incoming->second.front();
  return candidate->terminator.kind == MirTerminatorKind::Invoke &&
                 candidate->terminator.target == block.id &&
                 candidate->activeFailure == block.activeFailure
             ? candidate
             : nullptr;
}

// Reference formals and receivers have caller-owned dependencies, not an
// owning formal carrier. Local value copies may retain the same dependency:
// whole-program verification independently proves each exact publication,
// in addition to its concrete owner and reference-field paths. The reference
// formal itself must never become a by-value carrier of this entry.
[[nodiscard]] bool abstractStoredEntry(const MirBody &body,
                                       const MirLoan &loan) {
  if (loan.kind != MirLoanKind::Stored || !loan.entry || loan.escapes ||
      loan.parent != 0 || loan.storedDependency != 0 || loan.lifecycleBound ||
      loan.producedBy != 0 || loan.storedField != 0)
    return false;
  const MirPlace *source = body.findPlace(loan.source);
  // One reference lane of a formal pack is a reference formal of its own.
  const bool packLane =
      source != nullptr && source->root == MirPlaceRootKind::Binding &&
      source->projections.size() == 1 &&
      source->projections.front().kind == MirProjectionKind::PackElement &&
      source->type.kind == SemanticType::Reference &&
      source->type.arguments.size() == 1 &&
      std::find(loan.carriers.begin(), loan.carriers.end(), source->binding) ==
          loan.carriers.end();
  if (source == nullptr || (!source->projections.empty() && !packLane))
    return false;
  // A checked text reference borrows two things: the view object and its
  // caller-owned text. Text has an opaque owner dependency, not a nominal
  // reference-field path. Whole-program verification checks the exact formal.
  // A lambda's borrowing capture is such a reference to the enclosing body's
  // view.
  const bool borrowCapture = body.kind == MirBodyKind::Lambda &&
                             source->root == MirPlaceRootKind::Symbol &&
                             source->capture != 0;
  const SemanticType *textLeaf = source->type.kind == SemanticType::Reference &&
                                         source->type.arguments.size() == 1
                                     ? &source->type.arguments.front()
                                     : nullptr;
  while (textLeaf && textLeaf->kind == SemanticType::Array &&
         textLeaf->arguments.size() == 1)
    textLeaf = &textLeaf->arguments.front();
  if ((source->root == MirPlaceRootKind::Binding || borrowCapture) &&
      textLeaf &&
      (textLeaf->kind == SemanticType::StringView ||
       textLeaf->kind == SemanticType::CString))
    return loan.access == AccessMode::ReadOnly &&
           loan.designatedFields.empty() &&
           loan.additionalDependencies.empty() &&
           std::find(loan.carriers.begin(), loan.carriers.end(),
                     source->binding) == loan.carriers.end();
  // Opaque storage contents have no nominal field path. Accept only the
  // independently reconstructed owner-aware read contract; whole-program
  // verification additionally binds the entry to the exact declared formal.
  if (mir_detail::ownedContentEntry(body, loan))
    return true;
  if (loan.designatedFields.empty())
    return false;
  return (source->root == MirPlaceRootKind::This &&
          source->type.kind == SemanticType::Class) ||
         (body.kind == MirBodyKind::Lambda &&
          source->root == MirPlaceRootKind::Symbol && source->capture != 0 &&
          (source->type.kind == SemanticType::Class ||
           source->type.kind == SemanticType::Lambda ||
           source->type.kind == SemanticType::Reference)) ||
         (source->root == MirPlaceRootKind::Binding &&
          source->type.kind == SemanticType::Reference &&
          source->type.arguments.size() == 1 &&
          (source->type.arguments.front().kind == SemanticType::Class ||
           source->type.arguments.front().kind == SemanticType::Lambda ||
           source->type.arguments.front().kind == SemanticType::Enum) &&
          std::find(loan.carriers.begin(), loan.carriers.end(),
                    source->binding) == loan.carriers.end());
}

struct AbstractStoredAccess {
  bool overlaps = false;
  bool referent = false;
  bool referenceStorage = false;
  bool invalidReferentProjection = false;
  bool mutableReferent = false;
};

[[nodiscard]] AbstractStoredAccess
abstractStoredAccess(const MirLoan &loan, const MirCanonicalPlace &place) {
  AbstractStoredAccess result;
  const auto inspectPath = [&](const std::vector<SymbolId> &fields,
                               AccessMode access) {
    if (fields.empty())
      return;
    for (std::size_t index = 0;
         index < std::min(fields.size(), place.projections.size()); ++index)
      if (place.projections[index].kind != MirProjectionKind::Field ||
          place.projections[index].field != fields[index])
        return;
    result.overlaps = true;
    if (place.projections.size() < fields.size())
      return;
    result.referenceStorage =
        result.referenceStorage || place.projections.size() == fields.size();
    result.referent =
        result.referent || (place.projections.size() > fields.size() &&
                            place.projections[fields.size()].kind ==
                                MirProjectionKind::Dereference);
    result.mutableReferent =
        result.mutableReferent || (access == AccessMode::Mutable &&
                                   place.projections.size() > fields.size() &&
                                   place.projections[fields.size()].kind ==
                                       MirProjectionKind::Dereference);
    result.invalidReferentProjection =
        result.invalidReferentProjection ||
        (place.projections.size() > fields.size() &&
         place.projections[fields.size()].kind !=
             MirProjectionKind::Dereference);
  };
  inspectPath(loan.designatedFields, loan.access);
  for (const auto &dependency : loan.additionalDependencies)
    inspectPath(dependency.designatedFields, dependency.access);
  return result;
}

[[nodiscard]] bool
loanPermitsPlace(const MirBody &body, const MirLoan &loan,
                 const MirCanonicalPlace &place, AccessMode requested,
                 const std::unordered_map<HirBindingId, std::vector<MirLoanId>>
                     &bindingLoans,
                 const MirLoanState &state) {
  const auto permits = [&](MirPlaceId source, AccessMode access) {
    return source != 0 &&
           (requested == AccessMode::ReadOnly ||
            access == AccessMode::Mutable) &&
           canonicalPlaceContains(
               canonicalPlace(body, source, bindingLoans, state), place);
  };
  if (loan.entry && loan.kind == MirLoanKind::Stored &&
      !loan.designatedFields.empty()) {
    const auto origin = canonicalPlace(body, loan.source, bindingLoans, state);
    const auto access = abstractStoredAccess(loan, place);
    return sameCanonicalRoot(origin, place) && access.referent &&
           !access.invalidReferentProjection &&
           (requested == AccessMode::ReadOnly || access.mutableReferent);
  }
  return permits(loan.source, loan.access) ||
         std::any_of(loan.additionalDependencies.begin(),
                     loan.additionalDependencies.end(),
                     [&](const auto &dependency) {
                       return permits(dependency.source, dependency.access);
                     });
}

[[nodiscard]] MirLoanId dependencyAuthority(const MirBody &body,
                                            MirPlaceId sourceId) {
  const auto *source = body.findPlace(sourceId);
  if (source == nullptr)
    return 0;
  MirLoanId authority = 0;
  if (source->root == MirPlaceRootKind::Loan) {
    authority = source->loan;
  } else if (source->root == MirPlaceRootKind::Binding) {
    // Canonical source places can erase a reference formal's spelling.
    for (const auto &candidate : body.loans) {
      const auto *origin = body.findPlace(candidate.source);
      // A reference lane of a formal pack has its own exact entry loan.
      if (candidate.entry && candidate.kind == MirLoanKind::Parameter &&
          candidate.source == sourceId && origin != nullptr &&
          origin->projections.size() == 1 &&
          origin->projections.front().kind == MirProjectionKind::PackElement &&
          origin->type.kind == SemanticType::Reference) {
        authority = candidate.id;
        break;
      }
      if (candidate.entry && candidate.kind == MirLoanKind::Parameter &&
          origin != nullptr && origin->root == MirPlaceRootKind::Binding &&
          origin->binding == source->binding && origin->projections.empty() &&
          origin->type.kind == SemanticType::Reference) {
        authority = candidate.id;
        break;
      }
    }
  }
  const auto *shell = body.findLoan(authority);
  const auto *external =
      shell == nullptr ? nullptr : body.findLoan(shell->storedDependency);
  if (external != nullptr && abstractStoredEntry(body, *external)) {
    // A physical carrier reference is not the authority for a projection
    // through its stored reference field. The exact declared field path
    // inherits the external entry instead, so a copied/returned view need not
    // keep that temporary carrier reference alive. Owned fields and whole
    // shells retain the physical authority; ordinary reborrows without this
    // explicit dependency edge retain their immediate loan too.
    std::unordered_map<HirBindingId, std::vector<MirLoanId>> bindings;
    const auto *shellOrigin = body.findPlace(shell->source);
    if (shellOrigin != nullptr &&
        shellOrigin->root == MirPlaceRootKind::Binding &&
        shellOrigin->projections.empty() &&
        shellOrigin->type.kind == SemanticType::Reference)
      bindings.emplace(shellOrigin->binding, std::vector<MirLoanId>{shell->id});
    const MirLoanState inactive(body.loans.size(), MirLoanFlowState::Inactive);
    if (loanPermitsPlace(body, *external,
                         canonicalPlace(body, sourceId, bindings, inactive),
                         AccessMode::ReadOnly, bindings, inactive))
      return external->id;
  }
  return authority;
}

// A base publication uses field zero. Its source is the very value handed
// to the base constructor, and the publication follows the constructor's
// successful completion. A reference borrowed from the shell itself cannot
// supply this proof.
[[nodiscard]] bool
publishesForwardedBaseCarrier(const MirBody &body, const MirBlock &block,
                              const MirInstruction &publish) {
  if (body.kind != MirBodyKind::Constructor ||
      publish.kind != MirInstructionKind::Borrow || !publish.loan ||
      publish.operands.size() != 1)
    return false;
  const auto *loan = body.findLoan(*publish.loan);
  const auto &source = publish.operands.front();
  if (!loan || !loan->escapes || loan->kind != MirLoanKind::Stored ||
      loan->storedField || source.kind != MirOperandKind::Loan ||
      !source.value || !publish.hirValue ||
      loan->producedBy != publish.hirValue)
    return false;
  const auto matches = [&](const MirInstruction &stage) {
    if (stage.kind != MirInstructionKind::InitializeBase)
      return false;
    return std::any_of(
        stage.operands.begin(), stage.operands.end(),
        [&](const MirOperand &arg) {
          const auto *input = arg.kind == MirOperandKind::Value
                                  ? mir_detail::definitionFor(body, arg.value)
                                  : nullptr;
          return input && input->kind == MirInstructionKind::CallInput &&
                 input->constructorInitializer ==
                     stage.constructorInitializer &&
                 input->callInputKind == HirCallInputKind::MoveValue &&
                 input->hirValue == publish.hirValue &&
                 input->operands.size() == 1 &&
                 input->operands.front().kind == MirOperandKind::Value &&
                 input->operands.front().value == source.value;
        });
  };
  for (const auto &stage : block.instructions) {
    if (&stage == &publish)
      break;
    if (stage.definedFailure.empty() && matches(stage))
      return true;
  }
  const auto predecessors = blockPredecessors(body);
  const auto found = predecessors.find(block.id);
  if (found == predecessors.end() || found->second.size() != 1)
    return false;
  const auto &site = *found->second.front();
  const auto &term = site.terminator;
  return term.kind == MirTerminatorKind::Invoke && term.target == block.id &&
         term.elseTarget != block.id && !site.instructions.empty() &&
         term.invokeInstruction == site.instructions.back().id &&
         matches(site.instructions.back());
}

[[nodiscard]] MirVerificationResult verifyMirLoanState(
    const MirBody &body, std::size_t owner, const MirCarrierFlow &carried,
    std::span<const MirPersistentStorageAccess> hidden,
    std::vector<MirPersistentStorageAccess> *direct,
    const MirPersistentStorageEffectQuery *query,
    std::span<const SymbolId> persistent, MirPlaceObservationSink *observations,
    const MirProgram *program = nullptr) {
  std::unordered_set<MirLoanId> baseCarrierLoans;
  if (body.kind == MirBodyKind::Constructor)
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions)
        if (publishesForwardedBaseCarrier(body, block, instruction))
          baseCarrierLoans.insert(*instruction.loan);
  // An exclusive reference formal remains usable while its initializer is
  // evaluated. Once that initializer stores it in `this`, the original
  // formal no longer grants a second access to the referent. The entry loan
  // itself stays live as the constructed object's published dependency.
  std::unordered_map<MirInstructionId, std::vector<MirLoanId>> publications;
  std::unordered_set<MirLoanId> unknownPublications;
  if (body.kind == MirBodyKind::Constructor) {
    const MirConstructorInstance *instance =
        program != nullptr ? program->findConstructorInstance(owner) : nullptr;
    // Standalone body verification may lack the constructor inventory.
    // Lowering and whole-program verification supply the selected instance
    // and can locate the exact initializer that transfers this entry loan.
    if (instance != nullptr)
      for (const MirLoan &loan : body.loans) {
        const MirPlace *source = body.findPlace(loan.source);
        if (!loan.entry || loan.kind != MirLoanKind::Stored || !loan.escapes ||
            loan.access != AccessMode::Mutable || source == nullptr ||
            source->type.kind != SemanticType::Reference)
          continue;
        bool found = false;
        if (loan.storedField != 0) {
          for (std::size_t index = 0; index < instance->initializers.size();
               ++index) {
            const auto &initializer = instance->initializers[index];
            if (initializer.kind != ConstructorInitializerTargetKind::Field ||
                initializer.field != loan.storedField ||
                !initializer.storesReference)
              continue;
            for (const auto &expression : body.fullExpressions)
              if (expression.constructorInitializer == index + 1)
                for (const auto &block : body.blocks)
                  for (const auto &instruction : block.instructions)
                    if (instruction.fullExpressionEnd == expression.id &&
                        !instruction.earlyExitFullExpressionEnd) {
                      publications[instruction.id].push_back(loan.id);
                      found = true;
                    }
          }
        } else if (loan.storedField == 0) {
          for (const auto &block : body.blocks)
            for (const auto &instruction : block.instructions) {
              if (instruction.kind != MirInstructionKind::InitializeBase)
                continue;
              for (const auto &operand : instruction.operands) {
                const auto *input =
                    operand.kind == MirOperandKind::Value
                        ? mir_detail::definitionFor(body, operand.value)
                        : nullptr;
                if (input != nullptr &&
                    input->kind == MirInstructionKind::CallInput &&
                    input->operands.size() == 1 &&
                    input->operands.front().kind == MirOperandKind::Loan &&
                    input->operands.front().loan == loan.id) {
                  publications[instruction.id].push_back(loan.id);
                  found = true;
                }
              }
            }
        }
        if (!found)
          unknownPublications.insert(loan.id);
      }
  }
  const auto plainSharedDependency = [&](MirLoanId id) {
    return mirPlainSharedDependency(body.findLoan(id));
  };
  // An exclusive group follows the same flow: every access to what it borrows
  // conflicts while it may be live, including the one that would repeat it.
  const auto plainStoredDependency = [&](MirLoanId id) {
    return mirPlainStoredDependency(body.findLoan(id));
  };
  // Ending the temporary access does not expire the underlying
  // immutable data. Check each retained loan independently so a static
  // input cannot hide a local dependency of the same store.
  const auto immutableDataLoan = [&](MirLoanId id) {
    const auto *group = body.findLoan(id);
    const auto *source = group ? body.findPlace(group->source) : nullptr;
    return source && source->root == MirPlaceRootKind::Symbol &&
           !source->capture && !source->foreignStorage &&
           source->projections.empty() &&
           source->access == AccessMode::ReadOnly &&
           mirPlainSharedDependency(group) &&
           group->additionalDependencies.empty() && program &&
           program->immutableStaticData(source->symbol);
  };
  std::unordered_set<MirLoanId> replacedDependencies;
  std::unordered_set<MirLoanId> conditionalViewDependencies;
  for (const auto &block : body.blocks)
    for (const auto &instruction : block.instructions) {
      if (instruction.tombstone ||
          (instruction.kind != MirInstructionKind::Initialize &&
           instruction.kind != MirInstructionKind::Assign &&
           instruction.kind != MirInstructionKind::Call))
        continue;
      const auto inputs = carried.storeInputs.find(instruction.id);
      // A conditional initializes a view temporary once per completing arm.
      // Prove the shared inputs from the stores, independently of lowering.
      // Like a direct subview, this permits join and cleanup, never reissue.
      if (instruction.kind == MirInstructionKind::Initialize &&
          instruction.destination && inputs != carried.storeInputs.end() &&
          inputs->second) {
        const auto *target = body.findPlace(*instruction.destination);
        if (target && target->root == MirPlaceRootKind::Temporary &&
            target->projections.empty() &&
            target->type.kind == SemanticType::StringView &&
            target->traits.containsBorrowedState)
          for (const auto id : *inputs->second)
            if (mirPlainSharedDependency(body.findLoan(id), false))
              conditionalViewDependencies.insert(id);
      }
      if (instruction.kind == MirInstructionKind::Initialize)
        continue;
      if (inputs == carried.storeInputs.end() || !inputs->second) {
        // Even when a called owner has unknown contents, the value stored
        // here carries the exact shared loan published by its SSA producer.
        // Only its join and cleanup may be conditional. This does not supply
        // the missing contents for a read, escape or subsequent reborrow.
        if (instruction.kind == MirInstructionKind::Assign &&
            instruction.destination && instruction.operands.size() == 1) {
          const auto &input = instruction.operands.front();
          const auto *target = body.findPlace(*instruction.destination);
          if (target && target->root == MirPlaceRootKind::Binding &&
              target->projections.empty() &&
              target->type.kind == SemanticType::StringView &&
              input.kind == MirOperandKind::Value &&
              input.type == target->type) {
            const auto *producer = mir_detail::definitionFor(body, input.value);
            if (producer && producer->kind == MirInstructionKind::Call &&
                producer->loan && plainSharedDependency(*producer->loan))
              conditionalViewDependencies.insert(*producer->loan);
          }
        }
        continue;
      }
      for (const auto id : *inputs->second) {
        if (plainStoredDependency(id))
          replacedDependencies.insert(id);
      }
    }
  const auto textType = [](const SemanticType &type) {
    return type.kind == SemanticType::StringView ||
           type.kind == SemanticType::CString;
  };
  // Part of a view is text of whatever the view holds. Each call of a
  // function answers for the text it passes; a lambda's or a constructor's
  // does not.
  const auto viewOfFormal = [&](const auto &self, MirLoanId id,
                                std::size_t depth) -> bool {
    const auto *loan = body.findLoan(id);
    const auto *source = loan ? body.findPlace(loan->source) : nullptr;
    if (body.kind != MirBodyKind::Function || !source || depth == 0 ||
        source->root != MirPlaceRootKind::Binding ||
        !source->projections.empty() || !textType(source->type) ||
        !loan->additionalDependencies.empty())
      return false;
    return source->initiallyAvailable ||
           std::all_of(
               body.loans.begin(), body.loans.end(), [&](const MirLoan &held) {
                 return std::find(held.carriers.begin(), held.carriers.end(),
                                  source->binding) == held.carriers.end() ||
                        self(self, held.id, depth - 1);
               });
  };
  const auto bodyText = [&](MirLoanId id) {
    if (!mirBodyDependency(body, id) || viewOfFormal(viewOfFormal, id, 8))
      return false;
    const auto *loan = body.findLoan(id);
    return loan->producedBy != 0 &&
           std::any_of(body.values.begin(), body.values.end(),
                       [&](const MirValue &value) {
                         return value.sourceValue == loan->producedBy &&
                                textType(value.info.type);
                       });
  };
  // A borrow of storage this body owns, or of what a reference parameter
  // refers to, that a call let something keep (`keep(list, owner)`). Kept in
  // storage that outlives the body, only a declared store protects it.
  // The borrows this body passes as a persistent Loan operand for a read-only
  // reference parameter: those a callee may keep.
  std::unordered_set<MirLoanId> passedToKeep;
  for (const auto &block : body.blocks)
    for (const auto &instruction : block.instructions) {
      if (instruction.tombstone ||
          instruction.intrinsic != IntrinsicKind::None ||
          (instruction.kind != MirInstructionKind::Call &&
           instruction.kind != MirInstructionKind::CallInput))
        continue;
      for (std::size_t index = 0; index < instruction.operands.size();
           ++index) {
        const auto &operand = instruction.operands[index];
        const auto *loan = operand.kind == MirOperandKind::Loan
                               ? body.findLoan(operand.loan)
                               : nullptr;
        if (loan && loan->kind == MirLoanKind::Stored &&
            operand.type.kind == SemanticType::Reference &&
            operand.type.referenceAccess == AccessMode::ReadOnly)
          passedToKeep.insert(loan->id);
      }
    }
  const auto keptReferent = [&](MirLoanId id) {
    if ((body.kind != MirBodyKind::Function &&
         body.kind != MirBodyKind::Constructor &&
         body.kind != MirBodyKind::Destructor &&
         body.kind != MirBodyKind::Lambda) ||
        !passedToKeep.contains(id))
      return false;
    if (mirReferentFormal(body, id))
      return true;
    if (!mirBodyDependency(body, id))
      return false;
    const auto *loan = body.findLoan(id);
    const auto *source = body.findPlace(loan->source);
    if (!source || source->root != MirPlaceRootKind::Binding ||
        source->capture ||
        std::any_of(source->projections.begin(), source->projections.end(),
                    [](const auto &part) {
                      return part.kind != MirProjectionKind::Field;
                    }))
      return false;
    // The owner itself, not a view or reference whose referent is elsewhere.
    return std::none_of(body.places.begin(), body.places.end(),
                        [&](const MirPlace &place) {
                          return place.root == MirPlaceRootKind::Binding &&
                                 place.binding == source->binding &&
                                 place.projections.empty() &&
                                 (place.type.kind == SemanticType::Reference ||
                                  place.type.kind == SemanticType::StringView ||
                                  place.type.kind == SemanticType::CString ||
                                  place.traits.containsBorrowedState);
                        });
  };
  // An unknown read may hold any of them.
  const auto keptReferents = [&] {
    std::vector<MirLoanId> kept;
    for (const auto &loan : body.loans)
      if (keptReferent(loan.id))
        kept.push_back(loan.id);
    return kept;
  };
  // An object holding a reference this body took, such as `View(formal)`,
  // kept where only the caller could protect the referent. A constructor can
  // set its own fields: its caller sees what they borrow.
  const auto bodyReference = [&](const MirInstruction &instruction,
                                 const MirCarrierRoot &target, MirLoanId id) {
    if (!mirCallerStorage(body, target) || !mirBodyDependency(body, id, true) ||
        (body.kind != MirBodyKind::Function &&
         body.kind != MirBodyKind::Destructor &&
         body.kind != MirBodyKind::Lambda &&
         (body.kind != MirBodyKind::Constructor ||
          (target == MirCarrierRoot{MirPlaceRootKind::This, 0} &&
           instruction.kind != MirInstructionKind::Call))))
      return false;
    const auto *loan = body.findLoan(id);
    return loan->producedBy != 0 &&
           std::any_of(body.values.begin(), body.values.end(),
                       [&](const MirValue &value) {
                         return value.sourceValue == loan->producedBy &&
                                value.info.type.kind == SemanticType::Class;
                       });
  };
  std::unordered_map<MirInstructionId,
                     std::vector<const MirPersistentStorageAccess *>>
      ambient;
  for (const auto &access : hidden)
    ambient[access.instruction].push_back(&access);
  // Ordered inputs already have an independently verified unique consumer.
  // Their reference binding protects persistent storage before later inputs
  // run, even when no named semantic loan is needed. This is the explicit
  // checkpoint-to-invocation protocol, not a second NLL inference engine.
  // Compact direct reference operands acquire the same protection exactly at
  // their invocation and release it there. They have no preceding input
  // evaluation interval; this grants no new operand/type/lifetime admission.
  struct StagedStorageInput {
    MirPlaceId source = 0;
    AccessMode access = AccessMode::ReadOnly;
    MirInstructionId consumer = 0;
  };
  std::unordered_map<MirInstructionId, std::vector<StagedStorageInput>> staged;
  if (query != nullptr) {
    std::unordered_map<MirValueId, MirInstructionId> inputConsumers;
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone || !orderedInvocation(instruction))
          continue;
        const auto retainDirect = [&](const MirOperand &operand) {
          const auto *source = body.findPlace(operand.place);
          if ((operand.kind != MirOperandKind::BorrowRead &&
               operand.kind != MirOperandKind::BorrowWrite) ||
              !source || source->root != MirPlaceRootKind::Symbol ||
              source->capture != 0 ||
              !std::binary_search(persistent.begin(), persistent.end(),
                                  source->symbol) ||
              std::any_of(
                  source->projections.begin(), source->projections.end(),
                  [](const auto &projection) {
                    return projection.kind == MirProjectionKind::RawIndex ||
                           projection.kind == MirProjectionKind::RawDereference;
                  }))
            return;
          staged[instruction.id].push_back(
              {.source = source->id,
               .access = operand.kind == MirOperandKind::BorrowWrite
                             ? AccessMode::Mutable
                             : AccessMode::ReadOnly,
               .consumer = instruction.id});
        };
        if (instruction.receiver)
          retainDirect(*instruction.receiver);
        for (const auto &operand : instruction.operands)
          retainDirect(operand);
        const auto retain = [&](const MirOperand &operand) {
          if (operand.kind == MirOperandKind::Value)
            inputConsumers.emplace(operand.value, instruction.id);
        };
        if (instruction.receiver)
          retain(*instruction.receiver);
        for (const auto &operand : instruction.operands)
          retain(operand);
      }
    for (const auto &inputBlock : body.blocks) {
      if (!inputBlock.reachable)
        continue;
      for (std::size_t start = 0; start < inputBlock.instructions.size();
           ++start) {
        const auto &input = inputBlock.instructions[start];
        if (input.tombstone || input.kind != MirInstructionKind::CallInput ||
            !input.result || input.operands.size() != 1 ||
            (input.callInputKind != HirCallInputKind::ReadBorrow &&
             input.callInputKind != HirCallInputKind::MutableBorrow))
          continue;
        const auto &operand = input.operands.front();
        const auto *source = body.findPlace(operand.place);
        if ((operand.kind != MirOperandKind::BorrowRead &&
             operand.kind != MirOperandKind::BorrowWrite) ||
            source == nullptr || source->root != MirPlaceRootKind::Symbol ||
            source->capture != 0 ||
            !std::binary_search(persistent.begin(), persistent.end(),
                                source->symbol) ||
            std::any_of(source->projections.begin(), source->projections.end(),
                        [](const auto &projection) {
                          return projection.kind ==
                                     MirProjectionKind::RawIndex ||
                                 projection.kind ==
                                     MirProjectionKind::RawDereference;
                        }))
          continue;
        const auto foundConsumer = inputConsumers.find(*input.result);
        const MirInstructionId consumer =
            foundConsumer == inputConsumers.end() ? 0 : foundConsumer->second;
        // An interrupted invocation has no consumer; its already bound inputs
        // remain protected until the verified terminal failure boundary.
        std::vector<std::pair<MirBlockId, std::size_t>> pending{
            {inputBlock.id, start + 1}};
        std::set<std::pair<MirBlockId, std::size_t>> visited;
        while (!pending.empty()) {
          const auto position = pending.back();
          pending.pop_back();
          if (!visited.insert(position).second)
            continue;
          const auto *current = body.findBlock(position.first);
          if (current == nullptr || !current->reachable)
            continue;
          bool consumed = false;
          for (std::size_t index = position.second;
               index < current->instructions.size(); ++index) {
            const auto &instruction = current->instructions[index];
            if (instruction.tombstone)
              continue;
            if (instruction.id == input.id)
              return failure(
                  body, owner,
                  "persistent input crosses its own binding checkpoint",
                  current->id, instruction.id);
            staged[instruction.id].push_back(
                {.source = source->id,
                 .access =
                     input.callInputKind == HirCallInputKind::MutableBorrow
                         ? AccessMode::Mutable
                         : AccessMode::ReadOnly,
                 .consumer = consumer});
            if (instruction.id == consumer) {
              consumed = true;
              break;
            }
          }
          if (!consumed)
            for (const auto successor : successors(current->terminator))
              pending.emplace_back(successor, 0);
        }
      }
    }
  }
  std::vector<std::size_t> producerCounts(body.loans.size(), 0);
  std::vector<std::size_t> activationCounts(body.loans.size(), 0);
  std::unordered_map<HirBindingId, std::vector<MirLoanId>> bindingLoans;
  std::vector<std::vector<MirLoanId>> children(body.loans.size());
  std::vector<std::vector<MirLoanId>> dependentShells(body.loans.size());
  for (const MirLoan &loan : body.loans) {
    for (const HirBindingId carrier : loan.carriers) {
      bindingLoans[carrier].push_back(loan.id);
    }
    if (loan.parent != 0) {
      children[loan.parent - 1].push_back(loan.id);
    }
    for (const auto authority : additionalLoanAuthorities(body, loan))
      children[authority - 1].push_back(loan.id);
    if (loan.storedDependency != 0) {
      dependentShells[loan.storedDependency - 1].push_back(loan.id);
    }
  }
  // A mutable range whose cursor yields each element once lends elements that
  // do not overlap. A group borrowed from one element therefore does not
  // conflict with the traversal after the cursor moves on: not with advancing
  // it, and not with any element it yields later. Until then, the group still
  // names storage the traversal can reach. Every access that is not made
  // through the range loan, including another traversal, conflicts throughout.
  struct YieldedBorrow {
    MirLoanId group = 0;
    const MirRangeIteration *range = nullptr;
    MirInstructionId producer = 0;
    // Blocks entered while the element the group borrows may be the current
    // one. The edge into the range's increment is what moves on from it.
    std::vector<bool> current;
  };
  // Parents precede their children.
  const auto lentBy = [&](MirLoanId ancestor, MirLoanId id) {
    for (const auto *loan = body.findLoan(id); loan && ancestor != 0;
         loan = loan->parent < loan->id ? body.findLoan(loan->parent) : nullptr)
      if (loan->id == ancestor)
        return true;
      else if (loan->referenceSelection)
        return false;
    return false;
  };
  std::vector<YieldedBorrow> yieldedBorrows;
  for (const auto &range : body.rangeIterations) {
    const auto *element = body.findLoan(range.elementLoan);
    const auto *traversed = body.findLoan(range.rangeLoan);
    if (!range.disjointElements || !element || !traversed ||
        element->kind != MirLoanKind::Local ||
        element->access != AccessMode::Mutable ||
        traversed->access != AccessMode::Mutable || traversed->entry ||
        element->parent != traversed->id)
      continue;
    // Only this traversal's hidden bindings may reach its range through it.
    if (!std::all_of(traversed->carriers.begin(), traversed->carriers.end(),
                     [&](HirBindingId carrier) {
                       const auto named = [&](MirPlaceId id) {
                         const auto *place = body.findPlace(id);
                         return place && place->binding == carrier;
                       };
                       return named(range.rangeCarrier) ||
                              named(range.iterator) || named(range.sentinel);
                     }))
      continue;
    std::vector<std::pair<MirLoanId, MirInstructionId>> groups;
    const auto yieldedGroup = [&](MirLoanId id) {
      return std::any_of(groups.begin(), groups.end(),
                         [&](const auto &group) { return group.first == id; });
    };
    const auto makesView = [](const MirInstruction &instruction) {
      return instruction.kind == MirInstructionKind::Call ||
             instruction.kind == MirInstructionKind::Construct;
    };
    const auto namesElement = [&](MirLoanId id) {
      return yieldedGroup(id) || lentBy(element->id, id);
    };
    const auto borrowsElement = [&](const MirOperand &origin,
                                    MirLoanId result) {
      const auto *operand = &origin;
      const auto producerOf = [&] {
        return operand->kind == MirOperandKind::Value
                   ? mir_detail::definitionFor(body, operand->value)
                   : nullptr;
      };
      const auto *producer = producerOf();
      for (std::size_t step = 0;
           step < 2 && producer && producer->operands.size() == 1 &&
           (producer->kind == MirInstructionKind::CallInput ||
            producer->kind == MirInstructionKind::Load);
           ++step) {
        operand = &producer->operands.front();
        producer = producerOf();
      }
      if (producer)
        return makesView(*producer) && producer->loan &&
               namesElement(*producer->loan);
      if (operand->kind == MirOperandKind::Loan)
        return namesElement(operand->loan);
      const auto *place = body.findPlace(operand->place);
      if (place && place->root == MirPlaceRootKind::Loan)
        return namesElement(place->loan);
      if (!place || place->root != MirPlaceRootKind::Binding)
        return false;
      const auto carried = bindingLoans.find(place->binding);
      return carried != bindingLoans.end() && !carried->second.empty() &&
             std::all_of(carried->second.begin(), carried->second.end(),
                         [&](MirLoanId id) {
                           return id == result || namesElement(id);
                         });
    };
    // A view of a yielded view names the same element.
    for (bool changed = true; changed;) {
      changed = false;
      for (const auto &block : body.blocks)
        for (const auto &instruction : block.instructions) {
          if (instruction.tombstone || !instruction.loan ||
              !makesView(instruction) || yieldedGroup(*instruction.loan) ||
              !plainStoredDependency(*instruction.loan) ||
              !body.loans[*instruction.loan - 1]
                   .additionalDependencies.empty() ||
              !instruction.borrowFields.empty() ||
              !instruction.borrowArguments.empty())
            continue;
          const MirOperand *origin =
              instruction.borrowOrigin == BorrowOriginKind::Receiver &&
                      instruction.receiver
                  ? &*instruction.receiver
              : instruction.borrowOrigin == BorrowOriginKind::Argument &&
                      instruction.borrowArgument < instruction.operands.size()
                  ? &instruction.operands[instruction.borrowArgument]
                  : nullptr;
          if (origin && borrowsElement(*origin, *instruction.loan)) {
            groups.emplace_back(*instruction.loan, instruction.id);
            changed = true;
          }
        }
    }
    for (const auto &[group, producer] : groups)
      yieldedBorrows.push_back(
          {.group = group,
           .range = &range,
           .producer = producer,
           .current = std::vector<bool>(body.blocks.size())});
  }
  for (auto &yielded : yieldedBorrows) {
    std::vector<MirBlockId> pending;
    const auto leave = [&](const MirBlock &block) {
      for (const auto successor : successors(block.terminator))
        if (successor != yielded.range->incrementBlock &&
            !yielded.current[successor - 1]) {
          yielded.current[successor - 1] = true;
          pending.push_back(successor);
        }
    };
    for (const auto &block : body.blocks)
      if (std::any_of(block.instructions.begin(), block.instructions.end(),
                      [&](const MirInstruction &instruction) {
                        return instruction.id == yielded.producer;
                      }))
        leave(block);
    while (!pending.empty()) {
      const auto &block = body.blocks[pending.back() - 1];
      pending.pop_back();
      leave(block);
    }
  }
  const MirLoanState inactive(body.loans.size(), MirLoanFlowState::Inactive);
  std::vector<std::pair<const MirRangeIteration *, std::vector<MirLoanId>>>
      materializedElementLoans;
  for (const auto &range : body.rangeIterations) {
    if (!range.materializesElementValue)
      continue;
    const auto *elementOwner = body.findPlace(range.elementOwner);
    if (!elementOwner)
      return failure(body, owner,
                     "materialized range element has no exact owned place");
    std::vector<MirLoanId> loans;
    for (const auto &loan : body.loans) {
      const auto origin =
          canonicalPlace(body, loan.source, bindingLoans, inactive);
      const auto belongsToElement = [&](const MirCanonicalPlace &place) {
        return !place.ambiguous && place.root == MirPlaceRootKind::Binding &&
               place.binding == elementOwner->binding;
      };
      if (belongsToElement(origin) ||
          std::any_of(loan.additionalDependencies.begin(),
                      loan.additionalDependencies.end(),
                      [&](const auto &dependency) {
                        return belongsToElement(canonicalPlace(
                            body, dependency.source, bindingLoans, inactive));
                      }))
        loans.push_back(loan.id);
    }
    bool changed = true;
    while (changed) {
      changed = false;
      for (const auto &loan : body.loans)
        if (std::find(loans.begin(), loans.end(), loan.id) == loans.end() &&
            ((loan.parent != 0 && std::find(loans.begin(), loans.end(),
                                            loan.parent) != loans.end()) ||
             (loan.storedDependency != 0 &&
              std::find(loans.begin(), loans.end(), loan.storedDependency) !=
                  loans.end()))) {
          loans.push_back(loan.id);
          changed = true;
        }
    }
    for (const auto id : loans)
      if (body.loans[id - 1].entry || body.loans[id - 1].escapes)
        return failure(body, owner,
                       "materialized iteration value cannot publish or retain "
                       "an escaping loan");
    materializedElementLoans.emplace_back(&range, std::move(loans));
  }
  for (const auto &loan : body.loans) {
    if (!loan.twoPhase)
      continue;
    const auto origin =
        canonicalPlace(body, loan.source, bindingLoans, inactive);
    if (origin.ambiguous || origin.root == MirPlaceRootKind::Symbol ||
        origin.root == MirPlaceRootKind::Temporary ||
        origin.root == MirPlaceRootKind::Value)
      return failure(body, owner,
                     "two-phase loan must retain one stable non-global origin "
                     "through its receiver ancestry");
  }
  // A nested store has one terminal reservation, but its already-evaluated
  // transient accessors also protect the receiver chain. Treat that exact
  // unretained ancestry as part of the reservation, never a lexical borrow.
  // No extra activation or executable accessor is manufactured for a parent.
  const auto reservationAncestors = [&](const MirLoan &reservation) {
    std::vector<MirLoanId> result;
    MirLoanId parent = reservation.parent;
    while (parent != 0) {
      const auto &candidate = body.loans[parent - 1];
      if (candidate.kind != MirLoanKind::CallResult || candidate.twoPhase ||
          candidate.access != AccessMode::Mutable || candidate.entry ||
          candidate.escapes || !candidate.carriers.empty() ||
          candidate.lifecycleBound || candidate.storedDependency != 0 ||
          !candidate.additionalDependencies.empty())
        break;
      result.push_back(parent);
      parent = candidate.parent;
    }
    return result;
  };
  // A loan that leaves the body never depends on storage the body owns: a
  // returned or escaping loan's further sources are reached through a
  // reference (a formal's referent, or what one designates), never a local
  // or by-value object the return destroys.
  for (const MirLoan &loan : body.loans) {
    if (loan.kind != MirLoanKind::Return && !loan.escapes)
      continue;
    for (const auto &dependency : loan.additionalDependencies) {
      const MirPlace *place = body.findPlace(dependency.source);
      if (place == nullptr || place->root != MirPlaceRootKind::Binding)
        continue;
      const bool throughReference = std::any_of(
          place->projections.begin(), place->projections.end(),
          [](const auto &projection) {
            return projection.kind == MirProjectionKind::Dereference ||
                   projection.kind == MirProjectionKind::RawDereference;
          });
      // A reference binding, formal or local, names its referent, and a
      // by-value borrow-carrier formal stands for the caller-owned referents
      // its stored references designate. Any other object, a scalar or
      // owned by-value formal included, dies with the body. One element of a
      // formal pack is a formal.
      const bool packCarrier =
          place->projections.size() == 1 &&
          place->projections.front().kind == MirProjectionKind::PackElement &&
          (place->traits.containsBorrowedState ||
           place->type.kind == SemanticType::StringView ||
           place->type.kind == SemanticType::CString);
      const bool reference = std::any_of(
          body.places.begin(), body.places.end(), [&](const MirPlace &base) {
            return base.root == MirPlaceRootKind::Binding &&
                   base.binding == place->binding && base.projections.empty() &&
                   (base.type.kind == SemanticType::Reference ||
                    (base.initiallyAvailable &&
                     (base.traits.containsBorrowedState || packCarrier)));
          });
      // A reference element of a reference pack is a reference slot too.
      if (!throughReference && !reference &&
          place->type.kind != SemanticType::Reference) {
        // A returned loan is a borrow escape at its return, not malformed
        // MIR.
        MirBlockId returning = 0;
        for (const MirBlock &block : body.blocks)
          if (block.terminator.returnLoan &&
              *block.terminator.returnLoan == loan.id)
            returning = block.id;
        MirVerificationResult rejected =
            failure(body, owner,
                    "escaping loan " + std::to_string(loan.id) +
                        " depends on body-owned storage",
                    returning);
        if (returning != 0)
          rejected.errors.back().borrow = {
              .kind = MirBorrowRejectionKind::Escape, .loan = loan.id};
        return rejected;
      }
    }
  }
  for (const MirLoan &loan : body.loans) {
    if (loan.parent == 0) {
      continue;
    }
    const MirLoan &parent = body.loans[loan.parent - 1];
    auto parentSources = parent.additionalSources();
    parentSources.insert(parentSources.begin(), parent.source);
    auto childSources = loan.additionalSources();
    childSources.insert(childSources.begin(), loan.source);
    if (std::any_of(
            childSources.begin(), childSources.end(), [&](MirPlaceId child) {
              const auto childPlace =
                  canonicalPlace(body, child, bindingLoans, inactive);
              const auto dependency = std::find_if(
                  loan.additionalDependencies.begin(),
                  loan.additionalDependencies.end(),
                  [&](const auto &entry) { return entry.source == child; });
              const auto authority =
                  dependency != loan.additionalDependencies.end() &&
                          dependency->parent != 0
                      ? dependency->parent
                      : dependencyAuthority(body, child);
              const auto *sourcePlace = body.findPlace(child);
              const bool independentOwnedInput =
                  authority == 0 && sourcePlace != nullptr &&
                  (sourcePlace->root == MirPlaceRootKind::Binding ||
                   sourcePlace->root == MirPlaceRootKind::Value ||
                   sourcePlace->root == MirPlaceRootKind::Temporary) &&
                  childPlace.root == sourcePlace->root &&
                  !childPlace.ambiguous && childPlace.throughLoan == 0 &&
                  std::none_of(sourcePlace->projections.begin(),
                               sourcePlace->projections.end(),
                               [](const auto &projection) {
                                 return projection.kind ==
                                        MirProjectionKind::Dereference;
                               });
              // A selected scalar can have alternative external owners just
              // like a composed stored value. Each additional reference must
              // be contained in its own authority, not the first owner's
              // unrelated storage. Activation separately proves liveness and
              // exclusion; the program proof checks the exact projected set.
              if (loan.referenceSelection && child != loan.source &&
                  authority != 0 && authority != loan.parent &&
                  dependency != loan.additionalDependencies.end())
                return !loanPermitsPlace(body, body.loans[authority - 1],
                                         childPlace, dependency->access,
                                         bindingLoans, inactive);
              // Independent input references retain their own checked
              // authority. The production flow check below verifies its
              // liveness and access; it must not be contained in the first
              // input's unrelated storage. An owned local input has no parent
              // loan: its exact source-call mapping and ordinary ownership
              // checks establish that authority instead. The stored loan
              // still protects this additional source for its entire lifetime.
              // The referent of a read-only reference formal is the caller's
              // storage: a shared additional dependency on it needs no loan
              // of this body's own, as an owned local input needs none.
              const bool independentReadOnlyFormal =
                  authority == 0 && sourcePlace != nullptr &&
                  dependency != loan.additionalDependencies.end() &&
                  dependency->access == AccessMode::ReadOnly &&
                  sourcePlace->root == MirPlaceRootKind::Binding &&
                  !sourcePlace->projections.empty() &&
                  sourcePlace->projections.front().kind ==
                      MirProjectionKind::Dereference &&
                  // The referent or a part of it, never through a further
                  // reference it stores.
                  std::all_of(
                      std::next(sourcePlace->projections.begin()),
                      sourcePlace->projections.end(),
                      [](const auto &projection) {
                        return projection.kind == MirProjectionKind::Field ||
                               projection.kind == MirProjectionKind::Index;
                      }) &&
                  std::any_of(
                      body.places.begin(), body.places.end(),
                      [&](const MirPlace &formal) {
                        return formal.root == MirPlaceRootKind::Binding &&
                               formal.binding == sourcePlace->binding &&
                               formal.projections.empty() &&
                               formal.initiallyAvailable &&
                               formal.type.kind == SemanticType::Reference &&
                               formal.type.referenceAccess ==
                                   AccessMode::ReadOnly;
                      });
              if (loan.kind == MirLoanKind::Stored && !loan.entry &&
                  !loan.escapes && child != loan.source &&
                  ((authority != 0 && authority != loan.parent) ||
                   independentOwnedInput || independentReadOnlyFormal))
                return false;
              // A call result several inputs may own retains each further
              // input under that input's own authority, as a stored loan
              // does: an owned local input under its ordinary ownership, or
              // a read-only reference formal's referent in the caller.
              if (loan.kind == MirLoanKind::CallResult && !loan.entry &&
                  !loan.escapes && child != loan.source &&
                  ((authority != 0 && authority != loan.parent) ||
                   independentOwnedInput || independentReadOnlyFormal))
                return false;
              return std::none_of(
                  parentSources.begin(), parentSources.end(),
                  [&](MirPlaceId source) {
                    return canonicalPlaceContains(
                        canonicalPlace(body, source, bindingLoans, inactive),
                        childPlace);
                  });
            })) {
      return failure(body, owner,
                     "child loan " + std::to_string(loan.id) +
                         " is not contained within storage protected by "
                         "parent loan " +
                         std::to_string(loan.parent));
    }
  }
  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &instruction : block.instructions) {
      if (!instruction.loan ||
          instruction.kind == MirInstructionKind::EndBorrow ||
          instruction.kind == MirInstructionKind::ParkRangeCursor ||
          instruction.kind == MirInstructionKind::RestoreRangeCursor) {
        continue;
      }
      if (instruction.kind == MirInstructionKind::ActivateBorrow) {
        ++activationCounts[*instruction.loan - 1];
        continue;
      }
      if (instruction.kind != MirInstructionKind::Borrow &&
          instruction.kind != MirInstructionKind::Call &&
          instruction.kind != MirInstructionKind::Construct &&
          instruction.kind != MirInstructionKind::CallInput &&
          !(instruction.kind == MirInstructionKind::Compute &&
            (instruction.operation == MirOperation::Closure ||
             stagedPayloadConstruction(instruction)))) {
        return failure(body, owner,
                       "only borrow, call, construct, and call-input "
                       "instructions may produce a loan",
                       block.id, instruction.id);
      }
      if (body.loans[*instruction.loan - 1].twoPhase &&
          (instruction.kind != MirInstructionKind::Call ||
           instruction.borrowOrigin == BorrowOriginKind::None ||
           instruction.borrowAccess != AccessMode::Mutable)) {
        return failure(body, owner,
                       "a two-phase loan must be produced by one mutable "
                       "borrow-returning call",
                       block.id, instruction.id);
      }
      // A call whose borrowed-result contract is read-only publishes a
      // shared result; no producer may widen it to exclusive access. The
      // access is exact for a reference result and for a receiver contract,
      // which accounts for every stored path; an argument-supplied carrier's
      // scalar access does not describe its paths one by one.
      if ((instruction.kind == MirInstructionKind::Call ||
           instruction.kind == MirInstructionKind::Construct) &&
          (instruction.info.type.kind == SemanticType::Reference ||
           (instruction.kind == MirInstructionKind::Call &&
            instruction.borrowOrigin == BorrowOriginKind::Receiver)) &&
          instruction.borrowOrigin != BorrowOriginKind::None &&
          instruction.borrowAccess == AccessMode::ReadOnly &&
          body.loans[*instruction.loan - 1].access == AccessMode::Mutable) {
        return failure(body, owner,
                       "a read-only borrow-returning call cannot produce a "
                       "mutable loan",
                       block.id, instruction.id);
      }
      ++producerCounts[*instruction.loan - 1];
    }
  }
  for (std::size_t index = 0; index < producerCounts.size(); ++index) {
    const MirLoan &loan = body.loans[index];
    const std::size_t expected = loan.entry ? 0 : 1;
    if (producerCounts[index] != expected) {
      return failure(body, owner,
                     "loan " + std::to_string(index + 1) +
                         (loan.entry ? " is an entry loan and must not have a "
                                       "producing instruction"
                                     : " must have exactly one producing "
                                       "instruction"));
    }
    const std::size_t expectedActivations = loan.twoPhase ? 1 : 0;
    if (activationCounts[index] != expectedActivations) {
      return failure(body, owner,
                     "loan " + std::to_string(index + 1) +
                         (loan.twoPhase
                              ? " must have exactly one activation instruction"
                              : " is not two-phase and must not be activated"));
    }
  }

  std::unordered_set<MirLoanId> conditionalDependencies;
  std::unordered_set<MirLoanId> fieldMappedLoans;
  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.loan && (!instruction.borrowFields.empty() ||
                               stagedPayloadConstruction(instruction)))
        fieldMappedLoans.insert(*instruction.loan);
      if (instruction.kind != MirInstructionKind::Drop ||
          instruction.lifecycle.size() != 1 ||
          !instruction.lifecycle.front().conditional)
        continue;
      const auto *drop =
          body.findDropObligation(instruction.lifecycle.front().source);
      const auto *place =
          drop == nullptr ? nullptr : body.findPlace(drop->place);
      const auto carrier =
          place == nullptr ? MirTemporaryCarrierDependency{}
                           : findMirTemporaryCarrierDependency(body, *place);
      if (!carrier)
        continue;
      const bool receiver = std::any_of(
          body.loans.begin(), body.loans.end(), [&](const MirLoan &loan) {
            return (loan.kind == MirLoanKind::CallArgument ||
                    loan.kind == MirLoanKind::CallResult) &&
                   loan.source == place->id &&
                   loan.storedDependency == carrier.loan->id;
          });
      if (!receiver)
        continue;
      for (const MirLoan &loan : body.loans) {
        if (mirLoanRetainsDependency(body, carrier.loan->id, loan.id))
          conditionalDependencies.insert(loan.id);
      }
    }
  }

  std::vector<std::optional<mir_detail::MirSelectedReferenceHandoff>> handoffs(
      body.loans.size());
  std::unordered_map<MirInstructionId, MirLoanId> retiringHandoffs;
  for (const auto &loan : body.loans) {
    if (!loan.referenceSelection ||
        loan.referenceSelection->transferredFrom == 0)
      continue;
    handoffs[loan.id - 1] = mir_detail::selectedReferenceHandoff(body, loan);
    if (handoffs[loan.id - 1])
      retiringHandoffs.emplace(handoffs[loan.id - 1]->retirement, loan.id);
  }
  // Sparse CFG snapshots omit inactive loans, not their proof obligations.
  // Use the original dense representation when IDs would cost more than the
  // state vector: a function with many simultaneously live loans must not pay
  // a memory multiplier for this optimization.
  using SparseLoans = std::vector<std::pair<MirLoanId, MirLoanFlowState>>;
  using LoanSnapshot = std::variant<SparseLoans, MirLoanState>;
  const auto snapshot = [&](SparseLoans loans) -> LoanSnapshot {
    if (loans.capacity() >
        body.loans.size() / sizeof(SparseLoans::value_type)) {
      MirLoanState dense(body.loans.size(), MirLoanFlowState::Inactive);
      for (const auto &[id, state] : loans)
        dense[id - 1] = state;
      return dense;
    }
    return loans;
  };
  std::vector<std::optional<LoanSnapshot>> blockEntries(body.blocks.size());
  std::vector<std::unordered_set<MirLoanId>> publishedEntries(
      body.blocks.size());
  publishedEntries[body.entry - 1] = unknownPublications;
  SparseLoans entryState;
  for (const MirLoan &loan : body.loans) {
    if (loan.entry) {
      entryState.emplace_back(loan.id, MirLoanFlowState::Active);
    }
  }
  blockEntries[body.entry - 1] = snapshot(std::move(entryState));
  std::queue<MirBlockId> pending;
  pending.push(body.entry);
  MirLoanState active(body.loans.size(), MirLoanFlowState::Inactive);
  std::set<MirLoanId> liveLoans;

  while (!pending.empty()) {
    const MirBlockId blockId = pending.front();
    pending.pop();
    const MirBlock &block = body.blocks[blockId - 1];
    auto published = publishedEntries[blockId - 1];
    for (const auto id : liveLoans)
      active[id - 1] = MirLoanFlowState::Inactive;
    liveLoans.clear();
    const auto &incoming = *blockEntries[blockId - 1];
    if (const auto *dense = std::get_if<MirLoanState>(&incoming)) {
      active = *dense;
      for (std::size_t i = 0; i < active.size(); ++i)
        if (active[i] != MirLoanFlowState::Inactive)
          liveLoans.insert(i + 1);
    } else {
      for (const auto &[id, state] : std::get<SparseLoans>(incoming)) {
        active[id - 1] = state;
        liveLoans.insert(id);
      }
    }
    const auto passedElement = [&](MirLoanId group, MirLoanId through,
                                   MirInstructionId at) {
      return std::any_of(yieldedBorrows.begin(), yieldedBorrows.end(),
                         [&](const YieldedBorrow &yielded) {
                           if (yielded.group != group ||
                               yielded.current[block.id - 1] ||
                               !lentBy(yielded.range->rangeLoan, through))
                             return false;
                           for (const auto &instruction : block.instructions) {
                             if (instruction.id == at)
                               return true;
                             if (instruction.id == yielded.producer)
                               return false;
                           }
                           return true;
                         });
    };
    // Enumerate only non-inactive loans at access checks, in original ID order.
    // Mutations still go through the existing state vector; refresh exactly
    // the touched IDs before reading this derived membership index.
    std::set<MirLoanId> changedLoans;
    const auto liveLoanIds = [&]() -> const std::set<MirLoanId> & {
      for (const auto id : changedLoans) {
        if (active[id - 1] == MirLoanFlowState::Inactive)
          liveLoans.erase(id);
        else
          liveLoans.insert(id);
      }
      changedLoans.clear();
      return liveLoans;
    };
    const auto hasLoanState = [&](auto predicate) {
      const auto &ids = liveLoanIds();
      return std::any_of(ids.begin(), ids.end(), [&](MirLoanId id) {
        return predicate(active[id - 1]);
      });
    };
    bool loanStateChanged = false;
    const auto changingLoan = [&](MirLoanId loan) -> MirLoanFlowState & {
      loanStateChanged = true;
      changedLoans.insert(loan);
      return active[loan - 1];
    };
    // A consuming arm is a closed local transition, not permission inherited
    // from an arbitrary earlier EndBorrow. Record only successors whose exact
    // group retirement is observed active while replaying this block.
    std::unordered_set<MirLoanId> handedOffSelections;
    for (const auto &[range, loans] : materializedElementLoans) {
      if (block.id != range->conditionEntryBlock &&
          block.id != range->conditionBlock &&
          block.id != range->incrementBlock &&
          block.id != range->cleanupBlock && block.id != range->exitBlock)
        continue;
      for (const auto id : loans)
        if (active[id - 1] != MirLoanFlowState::Inactive)
          return failure(body, owner,
                         "iteration value loan survives its body into a "
                         "range control or cleanup boundary",
                         block.id);
    }

    const auto abstractAuthorityForLoan = [&](const MirLoan &dependency,
                                              const MirLoan &derived) {
      // A restoration's dependency is the same checked witness as its
      // physical parent, not a competing independent borrow. The program
      // verifier validates the concrete restoration contract separately.
      if (derived.storedDependency == dependency.id &&
          mir_detail::restoredBorrowAuthority(body, derived))
        return true;
      if (!abstractStoredEntry(body, dependency)) {
        // A by-value carrier's entry protects its external referent, not the
        // carrier's physical shell. A receiver-tied result can borrow that
        // shell while retaining the exact entry as a separate dependency.
        // Apply the same distinction during activation as during ordinary
        // carrier access; unrelated loans still compete with the reservation.
        const auto *source = body.findPlace(dependency.source);
        const auto *selected = body.findPlace(derived.source);
        return dependency.kind == MirLoanKind::Stored && dependency.entry &&
               !dependency.parent && !dependency.storedDependency &&
               !dependency.escapes &&
               derived.storedDependency == dependency.id && source &&
               selected && source->root == MirPlaceRootKind::Binding &&
               selected->root == MirPlaceRootKind::Binding &&
               source->binding == selected->binding &&
               source->projections.empty() && selected->projections.empty() &&
               source->type.kind == SemanticType::Class &&
               source->traits.containsBorrowedState &&
               !dependency.designatedFields.empty() &&
               std::find(dependency.carriers.begin(), dependency.carriers.end(),
                         source->binding) != dependency.carriers.end();
      }
      const auto origin =
          canonicalPlace(body, dependency.source, bindingLoans, active);
      const auto place =
          canonicalPlace(body, derived.source, bindingLoans, active);
      if (origin.ambiguous || place.ambiguous ||
          !sameCanonicalRoot(origin, place))
        return false;
      if (derived.storedDependency == dependency.id)
        return true;
      // A chain borrowing the designated referent is not a carrier-shell
      // reference. Its ordinary parent already protects the physical target;
      // the abstract entry supplies the field's external-owner authority,
      // not a competing sibling borrow. Never extend this to shell storage,
      // unrelated fields, or a stronger access mode.
      const auto access = abstractStoredAccess(dependency, place);
      const auto *derivedSource = body.findPlace(derived.source);
      const auto carrierPrefix = [&](const std::vector<SymbolId> &fields) {
        if (derivedSource == nullptr ||
            derivedSource->type.kind != SemanticType::Class ||
            !derivedSource->traits.containsBorrowedState ||
            place.projections.empty() ||
            place.projections.size() >= fields.size() ||
            (derived.kind != MirLoanKind::CallResult &&
             derived.kind != MirLoanKind::Stored))
          return false;
        for (std::size_t index = 0; index < place.projections.size(); ++index)
          if (place.projections[index].kind != MirProjectionKind::Field ||
              place.projections[index].field != fields[index])
            return false;
        return true;
      };
      // A call on a nested borrowed carrier publishes a loan rooted at that
      // carrier, not at its private reference field. The independently checked
      // call-origin contract supplies the projection into the stored referent.
      // Only an exact nonempty prefix of a designated reference path qualifies;
      // unrelated fields and the enclosing receiver never gain this authority.
      const bool nestedCarrier =
          carrierPrefix(dependency.designatedFields) ||
          std::any_of(dependency.additionalDependencies.begin(),
                      dependency.additionalDependencies.end(),
                      [&](const auto &item) {
                        return carrierPrefix(item.designatedFields);
                      });
      if ((!access.referent && !nestedCarrier) ||
          access.invalidReferentProjection)
        return false;
      const auto *source = body.findPlace(dependency.source);
      const AccessMode shellAccess =
          place.throughLoan != 0 ? body.loans[place.throughLoan - 1].access
          : source->type.kind == SemanticType::Reference
              ? source->type.referenceAccess
              : source->access;
      return derived.access == AccessMode::ReadOnly ||
             (shellAccess == AccessMode::Mutable &&
              dependency.access == AccessMode::Mutable);
    };

    // The live descendants that suspend a stored dependency, if every one
    // of them is a shared reborrow.
    const auto sharedSuspension = [&](MirLoanId dependency) {
      return std::none_of(
          body.loans.begin(), body.loans.end(), [&](const MirLoan &child) {
            return active[child.id - 1] != MirLoanFlowState::Inactive &&
                   !isParkedLoan(active[child.id - 1]) &&
                   isLoanAncestor(body, dependency, child.id) &&
                   child.access != AccessMode::ReadOnly;
          });
    };
    const auto requireStoredDependency =
        [&](MirLoanId loan, const char *context, MirInstructionId instruction,
            bool sharedRead = false) -> std::optional<MirVerificationResult> {
      MirLoanId dependency = body.loans[loan - 1].storedDependency;
      while (dependency != 0) {
        const auto *restoration =
            mir_detail::restoredBorrowAuthority(body, body.loans[loan - 1]);
        const bool reborrowedRestoreWitness =
            active[dependency - 1] == MirLoanFlowState::Suspended &&
            restoration && restoration->loan &&
            active[*restoration->loan - 1] == MirLoanFlowState::Active &&
            isLoanAncestor(body, dependency, *restoration->loan);
        // A shared read through a plain read-only reference keeps its own
        // permission while shared reborrows of its carrier's external
        // dependency are live: shared accesses never conflict, and the
        // dependency itself stays alive until those children end.
        const bool sharedReadDependency =
            sharedRead && body.loans[loan - 1].access == AccessMode::ReadOnly &&
            active[dependency - 1] == MirLoanFlowState::Suspended &&
            sharedSuspension(dependency);
        if (active[dependency - 1] == MirLoanFlowState::Suspended &&
            !reborrowedRestoreWitness && !sharedReadDependency) {
          // Operating through a carrier whose external dependency a live
          // child reborrow suspends is a source borrow conflict, as is using
          // the suspended parent itself; it is not malformed MIR.
          const auto child = std::find_if(
              body.loans.begin(), body.loans.end(),
              [&](const MirLoan &candidate) {
                return active[candidate.id - 1] != MirLoanFlowState::Inactive &&
                       !isParkedLoan(active[candidate.id - 1]) &&
                       isLoanAncestor(body, dependency, candidate.id);
              });
          MirVerificationResult rejected = failure(
              body, owner,
              "carrier-shell loan " + std::to_string(loan) +
                  " uses stored dependency loan " + std::to_string(dependency) +
                  " while a child reborrow suspends it in " + context,
              block.id, instruction);
          if (!rejected.errors.empty())
            rejected.errors.back().borrow = {
                .kind = MirBorrowRejectionKind::ParentUse,
                .loanAccess = body.loans[dependency - 1].access,
                .loan = dependency,
                .conflictingLoan = child != body.loans.end() ? child->id : 0};
          return rejected;
        }
        // A store on one path leaves the dependency active on that path
        // only. Flow tracks the carried contents themselves: here it proves
        // that no path reaches this use with an ended dependency. Once the
        // loan that needs it is live, ending it is an error of its own.
        const auto available = [&](const auto &unavailable) {
          const auto found = unavailable.find(instruction);
          return found != unavailable.end() && found->second &&
                 std::find(found->second->begin(), found->second->end(),
                           dependency) == found->second->end();
        };
        const auto reads = carried.reads.find(instruction);
        const bool readsGroup =
            reads != carried.reads.end() && reads->second &&
            std::find(reads->second->begin(), reads->second->end(),
                      dependency) != reads->second->end();
        const bool conditionalStore =
            (active[dependency - 1] == MirLoanFlowState::Inactive ||
             active[dependency - 1] == MirLoanFlowState::MaybeActive) &&
            replacedDependencies.contains(dependency) &&
            (active[loan - 1] == MirLoanFlowState::Active ||
             active[loan - 1] == MirLoanFlowState::Reserved ||
             // So is one that a live parent already needs.
             (body.loans[loan - 1].parent != 0 &&
              active[body.loans[loan - 1].parent - 1] ==
                  MirLoanFlowState::Active &&
              body.loans[body.loans[loan - 1].parent - 1].storedDependency ==
                  dependency) ||
             (available(carried.unavailableReads) &&
              (readsGroup ||
               carried.resultSourceContents.find(instruction) ==
                   carried.resultSourceContents.end() ||
               available(carried.unavailableResultSourceContents))));
        if (active[dependency - 1] != MirLoanFlowState::Active &&
            !reborrowedRestoreWitness && !sharedReadDependency &&
            !conditionalStore) {
          return failure(body, owner,
                         "carrier-shell loan " + std::to_string(loan) +
                             " requires active stored dependency loan " +
                             std::to_string(dependency) + " in " + context,
                         block.id, instruction);
        }
        dependency = body.loans[dependency - 1].storedDependency;
      }
      return std::nullopt;
    };
    const auto requireActive =
        [&](MirLoanId loan, const char *context,
            MirInstructionId instruction = 0,
            bool sharedRead = false) -> std::optional<MirVerificationResult> {
      // A whole stored value may carry a different read-only group on each
      // predecessor. Its actual value flow, not a globally live loan ID,
      // proves an ordinary use. Publishing another loan or crossing a call
      // boundary still requires the separate, complete origin relation.
      if (instruction != 0 && active[loan - 1] != MirLoanFlowState::Active &&
          replacedDependencies.contains(loan) &&
          !isParkedLoan(active[loan - 1]) &&
          !loanFlowContains(active[loan - 1], MirLoanFlowState::Suspended) &&
          !loanFlowContains(active[loan - 1], MirLoanFlowState::Reserved)) {
        const auto reads = carried.reads.find(instruction);
        const auto unavailable = carried.unavailableReads.find(instruction);
        const auto use = std::find_if(
            block.instructions.begin(), block.instructions.end(),
            [&](const auto &item) { return item.id == instruction; });
        if (use != block.instructions.end() && !use->loan &&
            !orderedInvocation(*use) && reads != carried.reads.end() &&
            reads->second &&
            std::find(reads->second->begin(), reads->second->end(), loan) !=
                reads->second->end() &&
            unavailable != carried.unavailableReads.end() &&
            unavailable->second && unavailable->second->empty())
          return std::nullopt;
      }
      if (active[loan - 1] == MirLoanFlowState::Inactive) {
        return failure(body, owner,
                       "loan " + std::to_string(loan) +
                           " is used after its borrow has ended in " + context,
                       block.id, instruction);
      }
      if (active[loan - 1] == MirLoanFlowState::Reserved) {
        return failure(
            body, owner,
            "loan " + std::to_string(loan) +
                " is used before its two-phase borrow is activated in " +
                context,
            block.id, instruction);
      }
      if (isParkedLoan(active[loan - 1])) {
        return failure(body, owner,
                       "parked range cursor cannot authorize a loan use in " +
                           std::string(context),
                       block.id, instruction);
      }
      if (active[loan - 1] == MirLoanFlowState::Suspended) {
        // Using a parent while its exclusive child reborrow is live is a
        // source borrow conflict, not malformed MIR.
        const auto child = std::find_if(
            body.loans.begin(), body.loans.end(),
            [&](const MirLoan &candidate) {
              return active[candidate.id - 1] != MirLoanFlowState::Inactive &&
                     !isParkedLoan(active[candidate.id - 1]) &&
                     isLoanAncestor(body, loan, candidate.id);
            });
        MirVerificationResult rejected =
            failure(body, owner,
                    "loan " + std::to_string(loan) +
                        " is used while an exclusive child reborrow is "
                        "active in " +
                        context,
                    block.id, instruction);
        if (!rejected.errors.empty())
          rejected.errors.back().borrow = {
              .kind = MirBorrowRejectionKind::ParentUse,
              .loanAccess = body.loans[loan - 1].access,
              .loan = loan,
              .conflictingLoan = child != body.loans.end() ? child->id : 0};
        return rejected;
      }
      if (active[loan - 1] != MirLoanFlowState::Active) {
        return failure(body, owner,
                       "conditionally live temporary dependency cannot "
                       "authorize an executable loan use in " +
                           std::string(context),
                       block.id, instruction);
      }
      return requireStoredDependency(loan, context, instruction, sharedRead);
    };
    // Loans a payload extraction's sibling fields selected (see the operand
    // check below); disjoint from the field this extraction reads.
    std::unordered_set<MirLoanId> siblingPayloadLoans;
    const auto checkCanonicalPlace =
        [&](MirPlaceId placeId, const MirCanonicalPlace &place, bool write,
            const char *context, MirInstructionId instruction = 0,
            MirLoanId exemptLoan = 0) -> std::optional<MirVerificationResult> {
      const auto opaqueBorrowCarrierAccess = [&](const MirLoan &loan) {
        const MirPlace *accessed = body.findPlace(placeId);
        const MirPlace *loanSource = body.findPlace(loan.source);
        const bool transferredReference =
            published.contains(loan.id) && loan.escapes &&
            loan.access == AccessMode::Mutable && loanSource != nullptr &&
            loanSource->type.kind == SemanticType::Reference;
        const bool storedEntryCarrier =
            loan.kind == MirLoanKind::Stored && loan.entry &&
            !transferredReference && accessed != nullptr &&
            accessed->root == MirPlaceRootKind::Binding &&
            std::find(loan.carriers.begin(), loan.carriers.end(),
                      accessed->binding) != loan.carriers.end();
        const bool canonicalStoredEntryCarrier =
            loan.kind == MirLoanKind::Stored && loan.entry &&
            !transferredReference && !place.ambiguous &&
            place.root == MirPlaceRootKind::Binding &&
            std::find(loan.carriers.begin(), loan.carriers.end(),
                      place.binding) != loan.carriers.end();
        const bool externalCarrierTransfer =
            loan.kind == MirLoanKind::Return ||
            (body.kind == MirBodyKind::Constructor &&
             loan.kind == MirLoanKind::Stored &&
             (loan.storedField != 0 || baseCarrierLoans.contains(loan.id)));
        const MirPlace *returnSource =
            write && externalCarrierTransfer && loan.escapes
                ? body.findPlace(loan.source)
                : nullptr;
        // A returned reference borrowed directly from the carrier place
        // designates the shell itself, not the caller-owned referent it
        // carries: destroying that shell invalidates the returned reference.
        const auto returnsShellReference = [&](const MirPlace *source) {
          if (body.returnType.kind != SemanticType::Reference)
            return false;
          for (const MirBlock &candidate : body.blocks)
            for (const MirInstruction &borrow : candidate.instructions)
              if (borrow.kind == MirInstructionKind::Borrow && borrow.loan &&
                  *borrow.loan == loan.id && borrow.operands.size() == 1 &&
                  (borrow.operands.front().kind == MirOperandKind::BorrowRead ||
                   borrow.operands.front().kind ==
                       MirOperandKind::BorrowWrite) &&
                  borrow.operands.front().place == source->id)
                return true;
          return false;
        };
        const auto isReturnedCarrier = [&](const MirPlace *source) {
          if (source == nullptr || accessed == nullptr ||
              source->root != MirPlaceRootKind::Binding)
            return false;
          // The whole shell stands for caller-owned storage only when it is
          // a by-value entry carrier: its exact entry loan names the shell
          // and designates the stored referent. A loan of a body-owned
          // carrier object itself protects that object, whose drop the
          // escaping loan cannot survive.
          // An exclusive result cannot survive a cleanup-bound carrier's
          // drop: its cleanup still uses the same referent.
          if (source->traits.containsBorrowedState &&
              source->projections.empty() && accessed->id == source->id)
            return !returnsShellReference(source) &&
                   std::any_of(
                       body.loans.begin(), body.loans.end(),
                       [&](const MirLoan &entry) {
                         const auto *entrySource = body.findPlace(entry.source);
                         return entry.entry &&
                                entry.kind == MirLoanKind::Stored &&
                                !(entry.lifecycleBound &&
                                  loan.access == AccessMode::Mutable &&
                                  body.returnType.kind ==
                                      SemanticType::Reference) &&
                                entry.parent == 0 &&
                                entry.storedDependency == 0 &&
                                !entry.designatedFields.empty() &&
                                entrySource != nullptr &&
                                entrySource->root ==
                                    MirPlaceRootKind::Binding &&
                                entrySource->binding == source->binding &&
                                entrySource->projections.empty();
                       });
          if (accessed->root != MirPlaceRootKind::Binding ||
              accessed->binding != source->binding ||
              !accessed->projections.empty())
            return false;
          // A field-mapped publication can name the exact external referent
          // instead of the compact parameter shell. Destroying that shell
          // still does not destroy the caller-owned referent. Require the
          // entry contract's checked reference path, even after its local
          // loan has ended; an ordinary owned field earns no exemption.
          const auto referent =
              canonicalPlace(body, source->id, bindingLoans, active);
          return std::any_of(
              body.loans.begin(), body.loans.end(), [&](const MirLoan &entry) {
                const auto *entrySource = body.findPlace(entry.source);
                const bool valueEntry =
                    entry.entry && entry.kind == MirLoanKind::Stored &&
                    entry.parent == 0 && entry.storedDependency == 0 &&
                    !entry.designatedFields.empty() && entrySource != nullptr &&
                    entrySource->root == MirPlaceRootKind::Binding &&
                    entrySource->projections.empty() &&
                    entrySource->traits.containsBorrowedState &&
                    std::find(entry.carriers.begin(), entry.carriers.end(),
                              entrySource->binding) != entry.carriers.end();
                if (!valueEntry && !abstractStoredEntry(body, entry))
                  return false;
                const auto origin =
                    canonicalPlace(body, entry.source, bindingLoans, active);
                if (!sameCanonicalRoot(origin, referent))
                  return false;
                const auto path = abstractStoredAccess(entry, referent);
                return path.referent && !path.invalidReferentProjection;
              });
        };
        const bool returnedCarrier =
            isReturnedCarrier(returnSource) ||
            (write && externalCarrierTransfer && loan.escapes &&
             std::any_of(loan.additionalDependencies.begin(),
                         loan.additionalDependencies.end(),
                         [&](const auto &dependency) {
                           return isReturnedCarrier(
                               body.findPlace(dependency.source));
                         }));
        // The entry loan denotes caller-owned storage that MIR cannot name,
        // not the by-value carrier object itself.  The same is true after an
        // exact stored-value return or constructor-field transfer: the loan
        // protects the caller-owned referent while the moved-from parameter
        // shell still needs scope-end destruction. Accessing the whole carrier
        // — reading it as a receiver, mutating it, or moving it — is
        // independent of that referent, so the stored-entry exception
        // covers both access modes; a read-receiver method on a by-value
        // mut cursor parameter (`first != last`) is the canonical read
        // case. A projection that still carries borrowed state receives no
        // exception, so this cannot reseat, write through, or duplicate
        // the stored reference.
        return returnedCarrier ||
               (canonicalStoredEntryCarrier && place.projections.empty()) ||
               (storedEntryCarrier &&
                (accessed->projections.empty() ||
                 (body.findPlace(loan.source) != nullptr &&
                  body.findPlace(loan.source)->root ==
                      MirPlaceRootKind::Binding &&
                  body.findPlace(loan.source)->binding == accessed->binding &&
                  body.findPlace(loan.source)->projections ==
                      accessed->projections) ||
                 !accessed->traits.containsBorrowedState));
      };
      if (place.ambiguous) {
        return failure(body, owner,
                       "cannot resolve the canonical storage for a place in " +
                           std::string(context),
                       block.id, instruction);
      }
      if (const auto found = staged.find(instruction); found != staged.end())
        for (const auto &input : found->second) {
          // The consuming invocation may use its own prepared operands.
          // Ambient accesses inside its source body still need the proof.
          if (input.consumer == instruction && placeId != 0)
            continue;
          if ((write || input.access == AccessMode::Mutable) &&
              canonicalPlacesOverlap(
                  place,
                  canonicalPlace(body, input.source, bindingLoans, active))) {
            auto rejected =
                failure(body, owner,
                        "persistent call input is invalidated before its "
                        "invocation completes in " +
                            std::string(context),
                        block.id, instruction);
            if (place.root == MirPlaceRootKind::Symbol && !place.capture)
              rejected.errors.back().conflictingStorage = place.symbol;
            return rejected;
          }
        }
      if (direct && place.root == MirPlaceRootKind::Symbol &&
          place.capture == 0 && place.symbol != 0 &&
          std::none_of(place.projections.begin(), place.projections.end(),
                       [](const auto &projection) {
                         return projection.kind ==
                                    MirProjectionKind::RawIndex ||
                                projection.kind ==
                                    MirProjectionKind::RawDereference;
                       })) {
        auto projections = place.projections;
        // An enum payload selector refines physical layout, not ambient access
        // authority. Preserve the containing subject when summarizing it.
        if (!place.payloadSelections.empty())
          projections.resize(
              std::min(projections.size(),
                       place.payloadSelections.front().projectionOffset));
        direct->push_back(
            {.block = block.id,
             .instruction = instruction,
             .symbol = place.symbol,
             .projections = std::move(projections),
             .access = write ? AccessMode::Mutable : AccessMode::ReadOnly});
      }
      // An abstract Stored entry names external referents through a checked
      // receiver/formal, not a second borrow of that physical shell. Resolve
      // only its exact declared field paths; the shell's access and the
      // referent's independent access both bound a write through such a path.
      std::unordered_set<MirLoanId> abstractAccesses;
      for (const auto id : liveLoanIds()) {
        const auto &loan = body.loans[id - 1];
        if (!abstractStoredEntry(body, loan))
          continue;
        const MirPlace *source = body.findPlace(loan.source);
        const MirCanonicalPlace origin =
            canonicalPlace(body, loan.source, bindingLoans, active);
        if (!sameCanonicalRoot(place, origin))
          continue;
        const AccessMode shellAccess =
            place.throughLoan != 0 ? body.loans[place.throughLoan - 1].access
            : source->type.kind == SemanticType::Reference
                ? source->type.referenceAccess
                : source->access;
        if (write && shellAccess != AccessMode::Mutable) {
          return failure(body, owner,
                         "read-only carrier shell is used for a write in " +
                             std::string(context),
                         block.id, instruction);
        }
        const auto access = abstractStoredAccess(loan, place);
        if (access.invalidReferentProjection) {
          return failure(body, owner,
                         "abstract stored referent access lacks its exact "
                         "designated reference dereference",
                         block.id, instruction);
        }
        if (write && access.referenceStorage) {
          return failure(body, owner,
                         "stored reference field cannot be reseated through "
                         "an abstract carrier dependency",
                         block.id, instruction);
        }
        if (write && access.referent && !access.mutableReferent) {
          return failure(body, owner,
                         "read-only stored dependency is used for a write in " +
                             std::string(context),
                         block.id, instruction);
        }
        // A nested carrier can invoke its external capability without
        // directly projecting the referent. Like a named carrier, it cannot
        // use an exclusive entry while a child holds that same authority.
        // Unrelated fields and plain owned bytes are still independent.
        const auto *accessed = body.findPlace(placeId);
        if (active[loan.id - 1] == MirLoanFlowState::Suspended &&
            access.overlaps && !access.referent && !access.referenceStorage &&
            accessed && accessed->traits.containsBorrowedState &&
            std::any_of(
                body.loans.begin(), body.loans.end(),
                [&](const MirLoan &child) {
                  if (child.parent != loan.id ||
                      active[child.id - 1] == MirLoanFlowState::Inactive)
                    return false;
                  const auto referent =
                      canonicalPlace(body, child.source, bindingLoans, active);
                  return sameCanonicalRoot(place, referent) &&
                         canonicalPlaceContains(place, referent);
                }))
          return failure(body, owner,
                         "carrier access reuses a suspended external "
                         "dependency in " +
                             std::string(context),
                         block.id, instruction);
        abstractAccesses.insert(loan.id);
      }
      if (place.throughLoan != 0) {
        if (auto invalid = requireStoredDependency(place.throughLoan, context,
                                                   instruction, !write)) {
          return invalid;
        }
        const MirLoanFlowState throughState = active[place.throughLoan - 1];
        if (throughState != MirLoanFlowState::Active &&
            throughState != MirLoanFlowState::Suspended) {
          if (auto invalid =
                  requireActive(place.throughLoan, context, instruction)) {
            return invalid;
          }
        } else if (throughState == MirLoanFlowState::Suspended) {
          const auto &parent = body.loans[place.throughLoan - 1];
          const bool sharedReferenceAccess =
              !write &&
              (parent.kind == MirLoanKind::Parameter ||
               parent.kind == MirLoanKind::Local) &&
              parent.storedDependency == 0;
          const auto overlappingDescendant = std::find_if(
              body.loans.begin(), body.loans.end(), [&](const MirLoan &loan) {
                if (active[loan.id - 1] == MirLoanFlowState::Inactive ||
                    isParkedLoan(active[loan.id - 1]) ||
                    !isLoanAncestor(body, place.throughLoan, loan.id)) {
                  return false;
                }
                const MirCanonicalPlace childPlace =
                    canonicalPlace(body, loan.source, bindingLoans, active);
                if (!sharedReferenceAccess)
                  return canonicalPlacesOverlap(place, childPlace);
                return (loan.access == AccessMode::Mutable &&
                        canonicalPlacesOverlap(place, childPlace)) ||
                       std::any_of(
                           loan.additionalDependencies.begin(),
                           loan.additionalDependencies.end(),
                           [&](const auto &dependency) {
                             return dependency.access == AccessMode::Mutable &&
                                    canonicalPlacesOverlap(
                                        place,
                                        canonicalPlace(body, dependency.source,
                                                       bindingLoans, active));
                           });
              });
          if (overlappingDescendant != body.loans.end()) {
            MirVerificationResult rejected = failure(
                body, owner,
                "loan " + std::to_string(place.throughLoan) +
                    " is used through storage covered by an active child "
                    "reborrow in " +
                    context,
                block.id, instruction);
            rejected.errors.back().borrow = {
                .kind = MirBorrowRejectionKind::ParentUse,
                .write = write,
                .loanAccess = body.loans[place.throughLoan - 1].access,
                .loan = place.throughLoan,
                .conflictingLoan = overlappingDescendant->id};
            return rejected;
          }
        }
        if (write &&
            !loanPermitsPlace(body, body.loans[place.throughLoan - 1], place,
                              AccessMode::Mutable, bindingLoans, active) &&
            !opaqueBorrowCarrierAccess(body.loans[place.throughLoan - 1])) {
          return failure(body, owner,
                         "read-only loan " + std::to_string(place.throughLoan) +
                             " is used for a write in " + context,
                         block.id, instruction);
        }
      }

      for (const auto id : liveLoanIds()) {
        const auto &loan = body.loans[id - 1];
        const MirLoanFlowState loanState = active[loan.id - 1];
        if (loanState == MirLoanFlowState::Inactive ||
            isParkedLoan(loanState) || loan.id == exemptLoan ||
            siblingPayloadLoans.contains(loan.id) ||
            (loan.id == place.throughLoan &&
             !(published.contains(loan.id) &&
               loan.kind == MirLoanKind::Stored && loan.entry && loan.escapes &&
               loan.access == AccessMode::Mutable &&
               body.findPlace(loan.source) != nullptr &&
               body.findPlace(loan.source)->type.kind ==
                   SemanticType::Reference)) ||
            passedElement(loan.id, place.throughLoan, instruction) ||
            (place.throughLoan != 0 &&
             isLoanAncestor(body, loan.id, place.throughLoan)) ||
            abstractAccesses.contains(loan.id) ||
            opaqueBorrowCarrierAccess(loan)) {
          continue;
        }
        const MirCanonicalPlace protectedPlace =
            canonicalPlace(body, loan.source, bindingLoans, active);
        const auto overlapsProtected = [&](const MirCanonicalPlace &referent) {
          // A copied stored reference points outside its caller-owned carrier.
          // Its exact dereference path must not turn a later mutable use of
          // that carrier's shell into a write of the external referent. The
          // abstract entry above still checks shell access and forbids
          // reference reseating; ordinary references into owned fields get no
          // exception.
          for (const auto entryId : abstractAccesses) {
            const auto &entry = body.loans[entryId - 1];
            const auto origin =
                canonicalPlace(body, entry.source, bindingLoans, active);
            if (!sameCanonicalRoot(origin, referent))
              continue;
            const auto borrowed = abstractStoredAccess(entry, referent);
            const auto accessed = abstractStoredAccess(entry, place);
            if (borrowed.referent && !borrowed.invalidReferentProjection &&
                !accessed.referent && !accessed.referenceStorage &&
                !accessed.invalidReferentProjection)
              return false;
          }
          return canonicalPlacesOverlap(place, referent);
        };
        const bool additionalConflict = std::any_of(
            loan.additionalDependencies.begin(),
            loan.additionalDependencies.end(), [&](const auto &dependency) {
              return dependency.source != 0 &&
                     (write || dependency.access == AccessMode::Mutable) &&
                     overlapsProtected(canonicalPlace(body, dependency.source,
                                                      bindingLoans, active));
            });
        const bool primaryConflict =
            !staticCarrierRootLoan(body, loan) &&
            overlapsProtected(protectedPlace) &&
            (write || loan.access == AccessMode::Mutable);
        if (!primaryConflict && !additionalConflict) {
          continue;
        }
        if (loanState == MirLoanFlowState::Reserved && !write) {
          continue;
        }
        MirVerificationResult rejected =
            failure(body, owner,
                    std::string(write ? "write" : "read") +
                        " of a place conflicts with active " +
                        (loan.access == AccessMode::Mutable ? "mutable "
                                                            : "read-only ") +
                        "loan " + std::to_string(loan.id) + " in " + context,
                    block.id, instruction);
        MirInstructionKind rejectedKind = MirInstructionKind::Compute;
        for (const MirInstruction &candidate : block.instructions)
          if (candidate.id == instruction)
            rejectedKind = candidate.kind;
        rejected.errors.back().borrow = {.kind =
                                             MirBorrowRejectionKind::Conflict,
                                         .write = write,
                                         .loanAccess = loan.access,
                                         .loan = loan.id,
                                         .instruction = rejectedKind};
        if (place.root == MirPlaceRootKind::Symbol && !place.capture)
          rejected.errors.back().conflictingStorage = place.symbol;
        return rejected;
      }
      return std::nullopt;
    };
    const auto checkPlace =
        [&](MirPlaceId placeId, bool write, const char *context,
            MirInstructionId instruction = 0,
            MirLoanId exemptLoan = 0) -> std::optional<MirVerificationResult> {
      const MirCanonicalPlace place =
          canonicalPlace(body, placeId, bindingLoans, active);
      const auto *selected = body.findLoan(place.throughLoan);
      if (!selected || !selected->referenceSelection)
        return checkCanonicalPlace(placeId, place, write, context, instruction,
                                   exemptLoan);
      const auto primary =
          canonicalPlace(body, selected->source, bindingLoans, active);
      // A selected reference has one evaluated address and several possible
      // owners, all of the selected reference's referent type. An access is
      // the selection itself or a field/element suffix of it, which applies
      // to every owner alike; a dereference would leave that owner set.
      std::vector<MirPlaceProjection> suffix;
      if (!sameCanonicalPlace(place, primary)) {
        const bool prefixed =
            !place.ambiguous && !primary.ambiguous &&
            sameCanonicalRoot(place, primary) &&
            place.payloadSelections == primary.payloadSelections &&
            place.projections.size() > primary.projections.size() &&
            std::equal(primary.projections.begin(), primary.projections.end(),
                       place.projections.begin());
        if (prefixed)
          suffix.assign(
              place.projections.begin() +
                  static_cast<std::ptrdiff_t>(primary.projections.size()),
              place.projections.end());
        if (!prefixed ||
            std::any_of(suffix.begin(), suffix.end(), [](const auto &step) {
              return step.kind != MirProjectionKind::Field &&
                     step.kind != MirProjectionKind::Index;
            }))
          return failure(body, owner,
                         "selected reference access lacks an exact all-origin "
                         "projection",
                         block.id, instruction);
      }
      const auto checkOrigin =
          [&](MirPlaceId source,
              AccessMode permission) -> std::optional<MirVerificationResult> {
        if (write && permission != AccessMode::Mutable)
          return failure(body, owner,
                         "selected reference write exceeds an external "
                         "origin's access",
                         block.id, instruction);
        auto origin = canonicalPlace(body, source, bindingLoans, active);
        origin.projections.insert(origin.projections.end(), suffix.begin(),
                                  suffix.end());
        // This is one access through the selected loan, not separate accesses
        // to its possible alternatives. In particular it must not conflict
        // with its own other possible origins or bypass its parent state.
        origin.throughLoan = selected->id;
        return checkCanonicalPlace(placeId, origin, write, context, instruction,
                                   exemptLoan);
      };
      if (auto invalid = checkOrigin(selected->source, selected->access))
        return invalid;
      for (const auto &dependency : selected->additionalDependencies)
        if (auto invalid = checkOrigin(dependency.source, dependency.access))
          return invalid;
      return std::nullopt;
    };
    const auto suspendsParentCapability = [&](const MirLoan &child,
                                              MirLoanId parent) {
      const auto &authority = body.loans[parent - 1];
      if (!child.referenceSelection) {
        if (child.parent != parent)
          return false;
        return (child.kind == MirLoanKind::Local ||
                fieldMappedLoans.contains(child.id)) &&
                       authority.kind == MirLoanKind::Stored &&
                       !authority.designatedFields.empty()
                   ? loanPermitsPlace(body, authority,
                                      canonicalPlace(body, child.source,
                                                     bindingLoans, active),
                                      AccessMode::Mutable, bindingLoans, active)
                   : authority.access == AccessMode::Mutable;
      }
      const auto covers = [&](MirPlaceId source, MirLoanId declared) {
        const auto originParent =
            declared ? declared : dependencyAuthority(body, source);
        return originParent == parent &&
               loanPermitsPlace(
                   body, authority,
                   canonicalPlace(body, source, bindingLoans, active),
                   AccessMode::Mutable, bindingLoans, active);
      };
      return covers(child.source, child.parent) ||
             std::any_of(child.additionalDependencies.begin(),
                         child.additionalDependencies.end(),
                         [&](const auto &dependency) {
                           return covers(dependency.source, dependency.parent);
                         });
    };
    // A two-phase reservation normally finds its parent active. A mutable
    // parent that is suspended only because other live children borrow parts
    // of it can still host a reservation of a disjoint part: the reservation
    // and activation sibling checks reject any overlap with those children,
    // and the parent stays suspended until its last suspending child ends
    // (issue #394: writing `st.visited[i]` in a range-for over `st.dirty`
    // through a `mut State&` parameter).
    const auto reservationParentReady = [&](MirLoanId parent,
                                            MirLoanId reservation) {
      if (active[parent - 1] == MirLoanFlowState::Active)
        return true;
      return active[parent - 1] == MirLoanFlowState::Suspended &&
             body.loans[parent - 1].access == AccessMode::Mutable &&
             std::any_of(
                 children[parent - 1].begin(), children[parent - 1].end(),
                 [&](MirLoanId child) {
                   return child != reservation &&
                          (active[child - 1] == MirLoanFlowState::Active ||
                           active[child - 1] == MirLoanFlowState::Suspended) &&
                          suspendsParentCapability(body.loans[child - 1],
                                                   parent);
                 });
    };
    const auto callInputDefinition =
        [&](const MirOperand &operand) -> const MirInstruction * {
      if (operand.kind != MirOperandKind::Value) {
        return nullptr;
      }
      const MirValue *value = body.findValue(operand.value);
      const MirBlock *definitionBlock =
          value == nullptr ? nullptr : body.findBlock(value->definitionBlock);
      if (definitionBlock == nullptr) {
        return nullptr;
      }
      const auto definition =
          std::find_if(definitionBlock->instructions.begin(),
                       definitionBlock->instructions.end(),
                       [&](const MirInstruction &candidate) {
                         return candidate.id == value->definition;
                       });
      return definition != definitionBlock->instructions.end() &&
                     definition->kind == MirInstructionKind::CallInput &&
                     definition->operands.size() == 1
                 ? &*definition
                 : nullptr;
    };
    const auto callInputSource = [&](const MirOperand &operand) {
      const MirInstruction *definition = callInputDefinition(operand);
      return definition == nullptr ? &operand : &definition->operands.front();
    };
    // Borrowing a whole carrier lends the stored authority its methods use.
    // A mutable borrow cannot use authority a live child suspended; a shared
    // borrow cannot while a mutable child of that authority is live.
    const auto checkCarrierAuthority =
        [&](MirPlaceId placeId, bool write, MirLoanId inputLoan,
            const char *context, MirInstructionId instruction)
        -> std::optional<MirVerificationResult> {
      const MirPlace *borrowed = body.findPlace(placeId);
      // A reference binding is itself the borrow, not a carrier whose
      // methods use stored authority.
      if (borrowed == nullptr || borrowed->root != MirPlaceRootKind::Binding ||
          !borrowed->projections.empty() ||
          borrowed->type.kind == SemanticType::Reference ||
          !borrowed->traits.containsBorrowedState)
        return std::nullopt;
      // Only a call uses the carrier's whole stored authority; a payload
      // selection borrows one alternative field, as a disjoint child would.
      const MirInstruction *user = nullptr;
      for (const MirBlock &candidate : body.blocks)
        for (const MirInstruction &item : candidate.instructions)
          if (item.id == instruction)
            user = &item;
      if (user == nullptr || (user->kind != MirInstructionKind::Call &&
                              user->kind != MirInstructionKind::CallInput &&
                              user->kind != MirInstructionKind::Construct))
        return std::nullopt;
      const auto found = bindingLoans.find(borrowed->binding);
      if (found == bindingLoans.end())
        return std::nullopt;
      for (const MirLoanId loan : found->second) {
        if (loan == inputLoan ||
            body.loans[loan - 1].kind != MirLoanKind::Stored ||
            active[loan - 1] != MirLoanFlowState::Suspended)
          continue;
        const bool exclusiveChild = std::any_of(
            body.loans.begin(), body.loans.end(), [&](const MirLoan &child) {
              return child.parent == loan &&
                     child.access == AccessMode::Mutable &&
                     active[child.id - 1] != MirLoanFlowState::Inactive;
            });
        if (write || exclusiveChild)
          if (auto invalid = requireActive(loan, context, instruction))
            return invalid;
      }
      return std::nullopt;
    };
    const auto checkOperand =
        [&](const MirOperand &operand, const char *context,
            MirInstructionId instruction =
                0) -> std::optional<MirVerificationResult> {
      const MirInstruction *input = callInputDefinition(operand);
      MirLoanId inputLoan = 0;
      if (input != nullptr && input->loan) {
        if (auto invalid = requireActive(*input->loan, context, instruction)) {
          return invalid;
        }
        inputLoan = *input->loan;
      }
      const MirOperand &resolved = *callInputSource(operand);
      switch (resolved.kind) {
      case MirOperandKind::Loan: {
        // A plain scalar or text reference can only be read through: it
        // reaches no stored reference of the carrier that produced it.
        const SemanticType &referent =
            resolved.type.kind == SemanticType::Reference &&
                    resolved.type.arguments.size() == 1
                ? resolved.type.arguments.front()
                : resolved.type;
        const bool plainReferent = referent.kind >= SemanticType::Int8 &&
                                   referent.kind <= SemanticType::CString;
        if (auto invalid = requireActive(resolved.loan, context, instruction,
                                         plainReferent)) {
          return invalid;
        }
        if (resolved.type.kind == SemanticType::Reference &&
            resolved.type.referenceAccess == AccessMode::Mutable &&
            body.loans[resolved.loan - 1].access != AccessMode::Mutable) {
          return failure(body, owner,
                         "read-only loan " + std::to_string(resolved.loan) +
                             " is used as a mutable reference in " + context,
                         block.id, instruction);
        }
        // Handing out a mutable reference hands out all it names. A stored
        // group made through it is not its child, so it does not suspend it.
        const MirLoan &lent = body.loans[resolved.loan - 1];
        // A read-only reference binding can only be read through.
        const auto bindsShared = [&] {
          return std::any_of(
              block.instructions.begin(), block.instructions.end(),
              [&](const MirInstruction &item) {
                const MirPlace *bound =
                    item.id == instruction &&
                            item.kind == MirInstructionKind::Initialize &&
                            item.destination
                        ? body.findPlace(*item.destination)
                        : nullptr;
                return bound && bound->type.kind == SemanticType::Reference &&
                       bound->type.referenceAccess == AccessMode::ReadOnly;
              });
        };
        if (lent.access == AccessMode::Mutable &&
            (lent.kind == MirLoanKind::Local ||
             lent.kind == MirLoanKind::Parameter ||
             lent.kind == MirLoanKind::CallResult)) {
          const bool writes =
              (resolved.type.kind != SemanticType::Reference ||
               resolved.type.referenceAccess == AccessMode::Mutable) &&
              !bindsShared();
          std::vector<MirCanonicalPlace> named{
              canonicalPlace(body, lent.source, bindingLoans, active)};
          for (const auto &dependency : lent.additionalDependencies)
            named.push_back(
                canonicalPlace(body, dependency.source, bindingLoans, active));
          // Taking a task's result hands on what the task borrowed: the group
          // the task carried is not a second access to it.
          const auto takenFrom = [&](MirLoanId group) {
            for (const auto &producing : body.blocks)
              for (const auto &item : producing.instructions)
                if (item.loan == resolved.loan &&
                    item.kind == MirInstructionKind::Call &&
                    item.intrinsic == IntrinsicKind::AsyncTaskTake) {
                  const auto reads = carried.reads.find(item.id);
                  return reads != carried.reads.end() && reads->second &&
                         std::find(reads->second->begin(), reads->second->end(),
                                   group) != reads->second->end();
                }
            return false;
          };
          for (const auto id : liveLoanIds()) {
            const MirLoan &group = body.loans[id - 1];
            if (active[id - 1] == MirLoanFlowState::Inactive ||
                id == resolved.loan || !plainStoredDependency(id) ||
                passedElement(id, resolved.loan, instruction) || takenFrom(id))
              continue;
            // What an exclusive group lends is reached through it.
            const auto held = [&](MirPlaceId source, AccessMode access) {
              if (access == AccessMode::Mutable
                      ? mirLoanRetainsDependency(body, resolved.loan, id)
                      : !writes)
                return false;
              const auto place =
                  canonicalPlace(body, source, bindingLoans, active);
              return std::any_of(
                  named.begin(), named.end(), [&](const auto &lentPlace) {
                    return canonicalPlacesOverlap(lentPlace, place);
                  });
            };
            const auto also = std::find_if(
                group.additionalDependencies.begin(),
                group.additionalDependencies.end(), [&](const auto &part) {
                  return held(part.source, part.access);
                });
            const bool primary = held(group.source, group.access);
            if (!primary && also == group.additionalDependencies.end())
              continue;
            MirVerificationResult rejected =
                failure(body, owner,
                        "mutable loan " + std::to_string(resolved.loan) +
                            " is lent while stored loan " + std::to_string(id) +
                            " is active in " + context,
                        block.id, instruction);
            rejected.errors.back().borrow = {
                .kind = MirBorrowRejectionKind::Conflict,
                .write = writes,
                .loanAccess = primary ? group.access : also->access,
                .loan = id,
                .instruction = MirInstructionKind::CallInput};
            return rejected;
          }
        }
        return std::nullopt;
      }
      case MirOperandKind::BorrowRead:
        if (auto invalid = checkCarrierAuthority(
                resolved.place, false, inputLoan, context, instruction))
          return invalid;
        return checkPlace(resolved.place, false, context, instruction,
                          inputLoan);
      case MirOperandKind::Copy:
      case MirOperandKind::Address:
        return checkPlace(resolved.place, false, context, instruction,
                          inputLoan);
      case MirOperandKind::Move: {
        if (direct) {
          const auto origin =
              canonicalPlace(body, resolved.place, bindingLoans, active);
          if (!origin.ambiguous && origin.root == MirPlaceRootKind::Symbol &&
              origin.capture == 0 &&
              std::none_of(origin.projections.begin(), origin.projections.end(),
                           [](const auto &projection) {
                             return projection.kind ==
                                        MirProjectionKind::RawIndex ||
                                    projection.kind ==
                                        MirProjectionKind::RawDereference;
                           }))
            direct->push_back({.block = block.id,
                               .instruction = instruction,
                               .symbol = origin.symbol,
                               .projections = origin.projections,
                               .access = AccessMode::Mutable,
                               .destructiveTransfer = true});
        }
        const MirPlace *moved = body.findPlace(resolved.place);
        if (moved != nullptr && moved->root == MirPlaceRootKind::Binding &&
            moved->projections.empty()) {
          const auto found = bindingLoans.find(moved->binding);
          MirLoanId carrierLoan = 0;
          bool ambiguous = false;
          if (found != bindingLoans.end()) {
            for (const MirLoanId loan : found->second) {
              if (active[loan - 1] == MirLoanFlowState::Inactive) {
                continue;
              }
              if (carrierLoan != 0) {
                ambiguous = true;
                break;
              }
              carrierLoan = loan;
            }
          }
          // The carrier takes a dependency on other storage with it. A
          // dependency on its own storage would follow the old location,
          // so that move conflicts like any other.
          if (!ambiguous && carrierLoan != 0 &&
              !canonicalPlacesOverlap(
                  canonicalPlace(body, resolved.place, bindingLoans, active),
                  canonicalPlace(body, body.loans[carrierLoan - 1].source,
                                 bindingLoans, active))) {
            if (auto invalid =
                    requireActive(carrierLoan, context, instruction)) {
              return invalid;
            }
            // A live external dependency does not make a borrowed physical
            // carrier shell movable.
            return checkPlace(resolved.place, true, context, instruction,
                              carrierLoan);
          }
        }
        return checkPlace(resolved.place, true, context, instruction);
      }
      case MirOperandKind::BorrowWrite:
        if (auto invalid = checkCarrierAuthority(
                resolved.place, true, inputLoan, context, instruction))
          return invalid;
        return checkPlace(resolved.place, true, context, instruction,
                          inputLoan);
      case MirOperandKind::Value:
      case MirOperandKind::Constant:
        return std::nullopt;
      }
      return std::nullopt;
    };
    const auto checkCallBorrowAliases = [&](const MirInstruction &instruction)
        -> std::optional<MirVerificationResult> {
      if (!orderedInvocation(instruction)) {
        return std::nullopt;
      }
      struct CallBorrow {
        MirCanonicalPlace place;
        bool write = false;
        std::size_t input = 0;
      };
      std::vector<CallBorrow> borrows;
      std::size_t input = 0;
      const auto appendBorrow = [&](const MirOperand &operand) {
        const std::size_t inputIndex = input++;
        const MirOperand &resolved = *callInputSource(operand);
        const auto appendLoanSources = [&](const MirLoan &loan,
                                           bool mutableInput) {
          const auto appendSources = [&](const MirLoan &record, bool write) {
            const bool abstractEntry = abstractStoredEntry(body, record);
            const auto append = [&](MirPlaceId source, AccessMode permission,
                                    const std::vector<SymbolId> &fields) {
              if (source == 0)
                return;
              auto place = canonicalPlace(body, source, bindingLoans, active);
              // An abstract entry names the enclosing formal and records the
              // path to each borrowed field separately. Its unrelated fields
              // remain usable alongside a borrow returned by a nested method.
              if (abstractEntry && source == record.source)
                for (const SymbolId field : fields)
                  place.projections.push_back(
                      {.kind = MirProjectionKind::Field, .field = field});
              borrows.push_back(
                  {.place = std::move(place),
                   .write = write && permission == AccessMode::Mutable,
                   .input = inputIndex});
            };
            append(record.source, record.access, record.designatedFields);
            for (const auto &dependency : record.additionalDependencies)
              append(dependency.source, dependency.access,
                     dependency.designatedFields);
          };
          // An owned-content entry witnesses opaque storage owned through a
          // formal and has no field path, so on its own it names the whole
          // formal. Reached from a loan whose source lies inside that formal,
          // it certifies only that source's content, which the dependent loan
          // already records for this input. Widening it to the whole formal
          // would falsely overlap a mutable borrow of a sibling field.
          const auto narrowedByDependent = [&](const MirLoan &entry,
                                               const MirLoan *dependent) {
            if (dependent == nullptr || !entry.designatedFields.empty() ||
                !abstractStoredEntry(body, entry) ||
                !mir_detail::ownedContentEntry(body, entry))
              return false;
            return canonicalPlaceContains(
                canonicalPlace(body, entry.source, bindingLoans, active),
                canonicalPlace(body, dependent->source, bindingLoans, active));
          };
          bool writable = mutableInput;
          const MirLoan *dependent = nullptr;
          const MirLoan *record = &loan;
          while (record != nullptr) {
            if (!narrowedByDependent(*record, dependent))
              appendSources(*record, writable);
            writable = writable && record->access == AccessMode::Mutable;
            dependent = record;
            record = record->storedDependency == 0
                         ? nullptr
                         : &body.loans[record->storedDependency - 1];
          }
        };
        if (resolved.kind == MirOperandKind::BorrowRead ||
            resolved.kind == MirOperandKind::BorrowWrite) {
          const MirCanonicalPlace place =
              canonicalPlace(body, resolved.place, bindingLoans, active);
          const bool write = resolved.kind == MirOperandKind::BorrowWrite;
          const MirInstruction *stage = callInputDefinition(operand);
          if (stage != nullptr && stage->loan) {
            appendLoanSources(body.loans[*stage->loan - 1], write);
          }
          borrows.push_back(
              {.place = place, .write = write, .input = inputIndex});
          if (place.throughLoan != 0 &&
              body.loans[place.throughLoan - 1].storedDependency != 0) {
            appendLoanSources(body.loans[place.throughLoan - 1], write);
          }
        } else if (resolved.kind == MirOperandKind::Loan) {
          const MirLoan *loan = body.findLoan(resolved.loan);
          if (loan != nullptr) {
            appendLoanSources(*loan,
                              resolved.type.kind == SemanticType::Reference &&
                                  resolved.type.referenceAccess ==
                                      AccessMode::Mutable);
          }
        }
      };
      if (instruction.receiver) {
        appendBorrow(*instruction.receiver);
      }
      for (const MirOperand &operand : instruction.operands) {
        appendBorrow(operand);
      }
      for (std::size_t left = 0; left < borrows.size(); ++left) {
        for (std::size_t right = left + 1; right < borrows.size(); ++right) {
          // One input's shell and inherited owner form one capability. Alias
          // conflicts compare distinct receiver/argument inputs, not that
          // input's own protected-place inventory against itself.
          if (borrows[left].input == borrows[right].input) {
            continue;
          }
          if (!borrows[left].write && !borrows[right].write) {
            continue;
          }
          if (canonicalPlacesOverlap(borrows[left].place,
                                     borrows[right].place)) {
            return failure(
                body, owner,
                "overlapping call-duration reference operands include a "
                "mutable borrow",
                block.id, instruction.id);
          }
        }
      }
      return std::nullopt;
    };

    const auto observeBorrowing = [&](MirPlaceObservationSink::Point point,
                                      bool cut = false) {
      if (observations)
        observations->borrowing(
            point,
            [&](MirPlaceId place) {
              return !checkPlace(place, false, "a debug observation",
                                 point.instruction);
            },
            cut);
    };
    if (observations)
      observations->borrowStops[block.id].clear();
    observeBorrowing({block.id, 0, false, true}, true);
    std::optional<MirLoanId> activatedForCommit;
    for (const MirInstruction &instruction : block.instructions) {
      struct PublishAtEnd {
        std::unordered_set<MirLoanId> &published;
        const std::unordered_map<MirInstructionId, std::vector<MirLoanId>>
            &publications;
        MirInstructionId instruction;
        ~PublishAtEnd() {
          if (const auto found = publications.find(instruction);
              found != publications.end())
            published.insert(found->second.begin(), found->second.end());
        }
      } publication{published, publications, instruction.id};
      loanStateChanged = false;
      observeBorrowing({block.id, instruction.id, false});
      struct BorrowObservation {
        const decltype(observeBorrowing) &observe;
        const bool &changed;
        MirPlaceObservationSink::Point point;
        ~BorrowObservation() { observe(point, changed); }
      } observation{
          observeBorrowing, loanStateChanged, {block.id, instruction.id, true}};
      // Passive destruction/replacement of a view does not inspect its
      // referent. Explicit operands and receiver uses still count as reads.
      const bool cleanup =
          instruction.kind == MirInstructionKind::Drop ||
          instruction.kind == MirInstructionKind::CleanupBeforeAssign;
      const auto contents = carried.reads.find(instruction.id);
      const bool observingCleanup =
          mirCleanupObservesContents(program, body, instruction) ||
          (cleanup && contents != carried.reads.end() && contents->second &&
           std::any_of(contents->second->begin(), contents->second->end(),
                       [&](auto id) {
                         const auto *loan = body.findLoan(id);
                         return loan && loan->lifecycleBound;
                       }));
      const bool passiveCleanup = cleanup && !observingCleanup &&
                                  instruction.operands.empty() &&
                                  !instruction.receiver;
      // After a local loan ends, an unknown borrow cannot prove its owner
      // is still available. Report a lifetime error even without a loan id.
      if (!instruction.tombstone && !passiveCleanup &&
          std::find(carried.unknownReadsAfterEnd.begin(),
                    carried.unknownReadsAfterEnd.end(),
                    instruction.id) != carried.unknownReadsAfterEnd.end()) {
        auto rejected = failure(body, owner,
                                "read has unknown owners after a local "
                                "borrow ended",
                                block.id, instruction.id);
        rejected.errors.back().borrow = {
            .kind = MirBorrowRejectionKind::ExpiredDependency};
        return rejected;
      }
      if (!instruction.tombstone && !passiveCleanup)
        if (const auto read = carried.unavailableReads.find(instruction.id);
            read != carried.unavailableReads.end() && read->second)
          for (const auto loan : *read->second)
            // What a read-only reference parameter refers to, reached by
            // fields, and the text a view parameter shows stay valid for the
            // whole call: nothing changes them through it, and its caller
            // keeps them. Ending such a loan only ends this body's access.
            if ((plainStoredDependency(loan) || bodyText(loan) ||
                 (observingCleanup && body.findLoan(loan) &&
                  body.findLoan(loan)->lifecycleBound)) &&
                instruction.loan != loan && !mirReferentFormal(body, loan) &&
                !viewOfFormal(viewOfFormal, loan, 8) &&
                !immutableDataLoan(loan)) {
              auto rejected =
                  failure(body, owner,
                          "stored value uses unavailable dependency loan " +
                              std::to_string(loan),
                          block.id, instruction.id);
              rejected.errors.back().borrow = {
                  .kind = MirBorrowRejectionKind::ExpiredDependency,
                  .loan = loan};
              return rejected;
            }
      // A write the flow does not attribute to a root, into a global or a
      // capture, still keeps what it reads. A kept referent cannot go there.
      if (!instruction.tombstone && instruction.destination &&
          (instruction.kind == MirInstructionKind::Assign ||
           instruction.kind == MirInstructionKind::Initialize ||
           instruction.kind == MirInstructionKind::Call))
        if (const auto *destination = body.findPlace(*instruction.destination);
            destination && (destination->root == MirPlaceRootKind::Symbol ||
                            destination->capture))
          if (const auto read = carried.reads.find(instruction.id);
              read != carried.reads.end())
            for (const auto loan :
                 read->second ? *read->second : keptReferents())
              if (keptReferent(loan)) {
                auto rejected = failure(body, owner,
                                        "persistent storage keeps loan " +
                                            std::to_string(loan),
                                        block.id, instruction.id);
                rejected.errors.back().borrow = {
                    .kind = MirBorrowRejectionKind::CallerReference,
                    .loan = loan};
                return rejected;
              }
      // A reference to an object that holds an expired borrow.
      if (const auto held =
              carried.unavailableResultSourceContents.find(instruction.id);
          !instruction.tombstone &&
          held != carried.unavailableResultSourceContents.end() &&
          held->second && instruction.info.traits.containsBorrowedState &&
          instruction.loan && body.findLoan(*instruction.loan) &&
          !body.findLoan(*instruction.loan)->storedDependency)
        for (const auto loan : *held->second)
          if (!immutableDataLoan(loan) &&
              mirBodyDependency(
                  body, loan,
                  !body.findLoan(loan)->additionalDependencies.empty())) {
            auto rejected =
                failure(body, owner,
                        "stored value uses unavailable dependency loan " +
                            std::to_string(loan),
                        block.id, instruction.id);
            rejected.errors.back().borrow = {
                .kind = MirBorrowRejectionKind::ExpiredDependency,
                .loan = loan};
            return rejected;
          }
      // A caller sees which of its arguments another now holds, but not a
      // borrow of what an argument refers to or of this body's own storage.
      if (const auto stored = carried.storeInputsByTarget.find(instruction.id);
          !instruction.tombstone && stored != carried.storeInputsByTarget.end())
        for (const auto &[target, held] : stored->second)
          if (held &&
              (mirCallerStorage(body, target) || mirMovedFormal(body, target)))
            for (const auto loan : *held) {
              if (immutableDataLoan(loan))
                continue;
              const bool text = bodyText(loan);
              // Static storage outlives every caller.
              const bool global =
                  target.kind == MirPlaceRootKind::Symbol &&
                  mirBodyDependency(body, loan) &&
                  std::none_of(body.places.begin(), body.places.end(),
                               [&](const MirPlace &place) {
                                 return place.capture &&
                                        place.symbol == target.identity;
                               });
              // Text-only static storage keeps no borrow of this body: neither
              // a body owner's text nor a borrow of a body value that holds
              // it, such as an accessor's receiver (L-OWN-02 phase 4).
              // The program's text statics name it even where this body
              // stores into it only through a callee.
              const bool textOnly =
                  target.kind == MirPlaceRootKind::Symbol &&
                  ((program && std::find(program->textStaticSymbols().begin(),
                                         program->textStaticSymbols().end(),
                                         target.identity) !=
                                   program->textStaticSymbols().end()) ||
                   (program &&
                    mirStaticTextStorage(*program, target.identity)) ||
                   std::any_of(body.places.begin(), body.places.end(),
                               [&](const MirPlace &place) {
                                 return place.root ==
                                            MirPlaceRootKind::Symbol &&
                                        !place.capture &&
                                        place.symbol == target.identity &&
                                        place.projections.empty() &&
                                        mirTextOnlyType(place.type);
                               }));
              // A call's text result borrows what its signature ties it to,
              // such as the whole receiver; a field read keeps only what that
              // field holds. A reference a call may keep is not text: the
              // text its referent holds reaches the destination as its own
              // loans.
              const bool callResult =
                  instruction.kind != MirInstructionKind::Call &&
                  (!instruction.operands.empty() &&
                   instruction.operands.front().kind == MirOperandKind::Value &&
                   [&] {
                     const auto *value =
                         body.findValue(instruction.operands.front().value);
                     const auto *block =
                         value ? body.findBlock(value->definitionBlock)
                               : nullptr;
                     if (!block)
                       return false;
                     for (const auto &candidate : block->instructions) {
                       if (candidate.id != value->definition)
                         continue;
                       if (candidate.kind == MirInstructionKind::Call)
                         return true;
                       // A read through a reference a call returned, such
                       // as an accessor's `T&`, reads that call's result.
                       if (candidate.kind != MirInstructionKind::Load ||
                           candidate.operands.size() != 1)
                         return false;
                       const auto *read =
                           body.findPlace(candidate.operands.front().place);
                       const auto *through =
                           read && read->root == MirPlaceRootKind::Loan
                               ? body.findLoan(read->loan)
                               : nullptr;
                       return through &&
                              through->kind == MirLoanKind::CallResult;
                     }
                     return false;
                   }());
              // A callee that stores what an argument holds stores the owner
              // dependency of the text its fields hold: a loan designating
              // those fields. A direct field read keeps only its own field.
              const auto *designating = body.findLoan(loan);
              // The field a direct read stores, through a load or a copy.
              const auto readField = [&]() -> SymbolId {
                if (instruction.operands.empty())
                  return 0;
                const MirOperand *operand = &instruction.operands.front();
                if (operand->kind == MirOperandKind::Value)
                  if (const auto *value = body.findValue(operand->value))
                    if (const auto *block =
                            body.findBlock(value->definitionBlock))
                      for (const auto &candidate : block->instructions)
                        if (candidate.id == value->definition &&
                            candidate.kind == MirInstructionKind::Load &&
                            candidate.operands.size() == 1)
                          operand = &candidate.operands.front();
                const auto *place = operand->kind != MirOperandKind::Value
                                        ? body.findPlace(operand->place)
                                        : nullptr;
                return place && !place->projections.empty() &&
                               place->projections.back().kind ==
                                   MirProjectionKind::Field
                           ? place->projections.back().field
                           : 0;
              }();
              const bool ownerBorrow =
                  (callResult && !passedToKeep.contains(loan)) ||
                  (designating && !designating->designatedFields.empty() &&
                   (instruction.kind == MirInstructionKind::Call ||
                    instruction.kind == MirInstructionKind::Construct ||
                    (readField != 0 &&
                     std::find(designating->designatedFields.begin(),
                               designating->designatedFields.end(),
                               readField) !=
                         designating->designatedFields.end()) ||
                    // A whole text value's loans are its text's owners.
                    (readField == 0 && !instruction.operands.empty() &&
                     mirTextOnlyType(instruction.operands.front().type))));
              if (textOnly ? !(text || (global && ownerBorrow))
                           : ((!text && !global &&
                               !bodyReference(instruction, target, loan) &&
                               !keptReferent(loan)) ||
                              mirDeclaredReferentStore(body, target, loan)))
                continue;
              auto rejected =
                  failure(body, owner,
                          "caller storage keeps loan " + std::to_string(loan),
                          block.id, instruction.id);
              // A static field also has a receiver root. Report its
              // stronger obligation whichever root was visited first.
              const bool staticStore =
                  global || textOnly ||
                  (program &&
                   std::any_of(stored->second.begin(), stored->second.end(),
                               [&](const auto &entry) {
                                 return entry.first.kind ==
                                            MirPlaceRootKind::Symbol &&
                                        entry.second &&
                                        std::find(entry.second->begin(),
                                                  entry.second->end(), loan) !=
                                            entry.second->end() &&
                                        mirStaticTextStorage(
                                            *program, entry.first.identity);
                               }));
              rejected.errors.back().borrow = {
                  .kind = staticStore ? MirBorrowRejectionKind::StaticRetention
                          : text      ? MirBorrowRejectionKind::CallerRetention
                                      : MirBorrowRejectionKind::CallerReference,
                  .loan = loan};
              return rejected;
            }
      if (const auto found = ambient.find(instruction.id);
          found != ambient.end()) {
        std::vector<MirPersistentStorageAccess> queried;
        if (query) {
          // A live checked loan into a current-thread TLS slot proves Ready.
          // Preserve that fact through nested helper calls, not just a direct
          // Ensure instruction. Captured referents may belong to another
          // thread and never establish readiness of the local instance.
          std::vector<SymbolId> ready;
          const auto retainOrigin = [&](MirPlaceId source) {
            if (source == 0)
              return;
            const auto origin =
                canonicalPlace(body, source, bindingLoans, active);
            if (origin.ambiguous)
              ready.push_back(0); // Unknown origins cannot authorize skipping.
            else if (origin.root == MirPlaceRootKind::Symbol &&
                     origin.capture == 0)
              ready.push_back(origin.symbol);
          };
          for (const auto id : liveLoanIds()) {
            const auto &loan = body.loans[id - 1];
            retainOrigin(loan.source);
            for (const auto &dependency : loan.additionalDependencies)
              retainOrigin(dependency.source);
          }
          if (const auto inputs = staged.find(instruction.id);
              inputs != staged.end())
            for (const auto &input : inputs->second)
              retainOrigin(input.source);
          queried = (*query)(block.id, instruction.id, ready);
        }
        const auto checkAccess = [&](const MirPersistentStorageAccess &access)
            -> std::optional<MirVerificationResult> {
          const MirCanonicalPlace place{.root = MirPlaceRootKind::Symbol,
                                        .symbol = access.symbol,
                                        .projections = access.projections};
          return checkCanonicalPlace(
              0, place, access.access == AccessMode::Mutable,
              "an ambient source call or cleanup", instruction.id);
        };
        if (query) {
          for (const auto &access : queried)
            if (auto invalid = checkAccess(access))
              return *invalid;
        } else {
          for (const auto *access : found->second) {
            if (access->block != block.id)
              continue;
            if (auto invalid = checkAccess(*access))
              return *invalid;
          }
        }
      }
      const MirRangeIteration *parkedRange = nullptr;
      for (const auto &range : body.rangeIterations) {
        if (!range.endpointParking)
          continue;
        const auto *cursor = body.findLoan(range.endpointParking->cursor);
        if (cursor && isParkedLoan(active[cursor->id - 1])) {
          if (parkedRange)
            return failure(body, owner,
                           "nested range endpoint parking is invalid", block.id,
                           instruction.id);
          parkedRange = &range;
        }
      }
      if (parkedRange) {
        const auto &parking = *parkedRange->endpointParking;
        const bool restore =
            instruction.kind == MirInstructionKind::RestoreRangeCursor &&
            (instruction.id == parking.restore ||
             std::find(parking.failureRestores.begin(),
                       parking.failureRestores.end(),
                       instruction.id) != parking.failureRestores.end());
        if (!restore && instruction.id != parking.endReceiver &&
            instruction.id != parking.endCall)
          return failure(body, owner,
                         "only the exact readonly range endpoint may execute "
                         "while its cursor is parked",
                         block.id, instruction.id);
      } else if (hasLoanState(isParkedLoan)) {
        return failure(body, owner,
                       "parked loan has no exact range endpoint inventory",
                       block.id, instruction.id);
      }
      if (instruction.kind == MirInstructionKind::ParkRangeCursor ||
          instruction.kind == MirInstructionKind::RestoreRangeCursor) {
        const auto found = std::find_if(
            body.rangeIterations.begin(), body.rangeIterations.end(),
            [&](const auto &range) {
              if (!range.endpointParking ||
                  range.hirStatement != instruction.hirStatement ||
                  range.endpointParking->cursor != instruction.loan ||
                  range.endpointParking->endValue != instruction.hirValue)
                return false;
              const auto &parking = *range.endpointParking;
              return instruction.kind == MirInstructionKind::ParkRangeCursor
                         ? parking.park == instruction.id
                         : parking.restore == instruction.id ||
                               std::find(parking.failureRestores.begin(),
                                         parking.failureRestores.end(),
                                         instruction.id) !=
                                   parking.failureRestores.end();
            });
        const auto *cursor =
            instruction.loan ? body.findLoan(*instruction.loan) : nullptr;
        const auto *parent = cursor ? body.findLoan(cursor->parent) : nullptr;
        if (found == body.rangeIterations.end() || !cursor || !parent ||
            cursor->kind != MirLoanKind::Stored || cursor->entry ||
            cursor->escapes || cursor->access != AccessMode::Mutable ||
            parent->id != found->rangeLoan ||
            parent->access != AccessMode::Mutable)
          return failure(
              body, owner,
              "range endpoint control has no exact fresh mutable cursor",
              block.id, instruction.id);
        const bool park =
            instruction.kind == MirInstructionKind::ParkRangeCursor;
        if (park) {
          if (parkedRange ||
              active[cursor->id - 1] != MirLoanFlowState::Active ||
              active[parent->id - 1] != MirLoanFlowState::Suspended)
            return failure(body, owner,
                           "range cursor cannot park outside its active "
                           "exclusive lifetime",
                           block.id, instruction.id);
          for (const auto child : children[parent->id - 1])
            if (child != cursor->id &&
                active[child - 1] != MirLoanFlowState::Inactive)
              return failure(body, owner,
                             "range cursor cannot park with another active "
                             "traversal child",
                             block.id, instruction.id);
          for (const auto &loan : body.loans) {
            if (!mirLoanRetainsDependency(body, loan.id, cursor->id))
              continue;
            auto &state = changingLoan(loan.id);
            if (state == MirLoanFlowState::Active)
              state = MirLoanFlowState::ParkedActive;
            else if (state == MirLoanFlowState::Suspended)
              state = MirLoanFlowState::ParkedSuspended;
            else if (state != MirLoanFlowState::Inactive)
              return failure(body, owner,
                             "range cursor cannot park a conditional or "
                             "reserved descendant",
                             block.id, instruction.id);
          }
          changingLoan(parent->id) = MirLoanFlowState::Active;
        } else {
          if (parkedRange != &*found ||
              active[cursor->id - 1] != MirLoanFlowState::ParkedActive ||
              active[parent->id - 1] != MirLoanFlowState::Active)
            return failure(body, owner,
                           "range cursor restore has no exact parked lifetime",
                           block.id, instruction.id);
          for (const auto &loan : body.loans) {
            if (!mirLoanRetainsDependency(body, loan.id, cursor->id))
              continue;
            auto &state = changingLoan(loan.id);
            if (state == MirLoanFlowState::ParkedActive)
              state = MirLoanFlowState::Active;
            else if (state == MirLoanFlowState::ParkedSuspended)
              state = MirLoanFlowState::Suspended;
          }
          changingLoan(parent->id) = MirLoanFlowState::Suspended;
        }
        continue;
      }
      if (activatedForCommit) {
        const MirCanonicalPlace destination =
            instruction.destination
                ? canonicalPlace(body, *instruction.destination, bindingLoans,
                                 active)
                : MirCanonicalPlace{};
        if (((instruction.kind != MirInstructionKind::Assign ||
              instruction.operation != MirOperation::Assign) &&
             instruction.kind != MirInstructionKind::CleanupBeforeAssign) ||
            !instruction.destination || destination.ambiguous ||
            destination.throughLoan != *activatedForCommit) {
          return failure(body, owner,
                         "two-phase loan " +
                             std::to_string(*activatedForCommit) +
                             " is not committed by the immediately following "
                             "plain assignment",
                         block.id, instruction.id);
        }
        activatedForCommit.reset();
      }
      const bool hasReservation = hasLoanState([](MirLoanFlowState state) {
        return state == MirLoanFlowState::Reserved;
      });
      if (hasReservation && (instruction.rawMemoryAccess ||
                             instruction.synchronization.kind !=
                                 SynchronizationOperationKind::None)) {
        return failure(body, owner,
                       "raw memory or synchronization may invalidate an "
                       "active two-phase borrow reservation",
                       block.id, instruction.id);
      }
      if (instruction.kind == MirInstructionKind::EndBorrow) {
        const MirLoanId loan = *instruction.loan;
        const auto &record = body.loans[loan - 1];
        if (body.kind == MirBodyKind::Constructor && record.escapes &&
            record.kind == MirLoanKind::Stored &&
            (record.storedField != 0 || baseCarrierLoans.contains(loan)) &&
            block.activeFailure == 0) {
          return failure(body, owner,
                         "constructor field dependency cannot retire on a "
                         "successful construction path",
                         block.id, instruction.id);
        }
        const MirLoanFlowState before = active[loan - 1];
        const bool conditional = replacedDependencies.contains(loan) ||
                                 conditionalViewDependencies.contains(loan) ||
                                 (conditionalDependencies.contains(loan) &&
                                  !body.loans[loan - 1].entry &&
                                  body.loans[loan - 1].carriers.empty());
        const bool reserved = active[loan - 1] == MirLoanFlowState::Reserved;
        if (active[loan - 1] == MirLoanFlowState::Inactive && !conditional) {
          return failure(body, owner,
                         "loan " + std::to_string(loan) +
                             " is ended while it is inactive",
                         block.id, instruction.id);
        }
        if (loanFlowContains(active[loan - 1], MirLoanFlowState::Suspended)) {
          return failure(body, owner,
                         "loan " + std::to_string(loan) +
                             " is ended before its active child reborrow",
                         block.id, instruction.id);
        }
        if (std::any_of(children[loan - 1].begin(), children[loan - 1].end(),
                        [&](MirLoanId child) {
                          return active[child - 1] !=
                                 MirLoanFlowState::Inactive;
                        })) {
          return failure(body, owner,
                         "loan " + std::to_string(loan) +
                             " is ended before its child reborrow",
                         block.id, instruction.id);
        }
        if (std::any_of(dependentShells[loan - 1].begin(),
                        dependentShells[loan - 1].end(), [&](MirLoanId shell) {
                          return active[shell - 1] !=
                                 MirLoanFlowState::Inactive;
                        })) {
          return failure(body, owner,
                         "stored dependency loan " + std::to_string(loan) +
                             " is ended before its carrier-shell loan",
                         block.id, instruction.id);
        }
        if (const auto found = retiringHandoffs.find(instruction.id);
            found != retiringHandoffs.end()) {
          const auto &handoff = handoffs[found->second - 1];
          if (before != MirLoanFlowState::Active || conditional || reserved)
            return failure(body, owner,
                           "selected reference handoff requires one definitely "
                           "active dependency group",
                           block.id, instruction.id);
          handedOffSelections.insert(handoff->successors.begin(),
                                     handoff->successors.end());
        }
        changingLoan(loan) = MirLoanFlowState::Inactive;
        if (record.referenceSelection) {
          // A selected scalar may retain independently borrowed owners just
          // as an aggregate can. Restore each suspended capability only after
          // its last overlapping child ends; the first owner is not special.
          auto parents = additionalLoanAuthorities(body, record);
          if (record.parent)
            parents.push_back(record.parent);
          for (const auto parent : parents) {
            const bool sibling = std::any_of(
                children[parent - 1].begin(), children[parent - 1].end(),
                [&](MirLoanId child) {
                  return (loanFlowContains(active[child - 1],
                                           MirLoanFlowState::Active) ||
                          loanFlowContains(active[child - 1],
                                           MirLoanFlowState::Suspended)) &&
                         suspendsParentCapability(body.loans[child - 1],
                                                  parent);
                });
            const bool suspended = suspendsParentCapability(record, parent);
            if (active[parent - 1] != (suspended || sibling
                                           ? MirLoanFlowState::Suspended
                                           : MirLoanFlowState::Active))
              return failure(body, owner,
                             "selected reference ends with an inconsistent "
                             "external parent state",
                             block.id, instruction.id);
            if (suspended && !sibling)
              changingLoan(parent) = MirLoanFlowState::Active;
          }
          continue;
        }
        const MirLoanId parent = body.loans[loan - 1].parent;
        if (parent != 0) {
          if (before == MirLoanFlowState::Inactive && conditional)
            continue;
          if (reserved) {
            const auto ancestors = reservationAncestors(record);
            if (!ancestors.empty()) {
              for (const auto ancestor : ancestors)
                if (active[ancestor - 1] != MirLoanFlowState::Reserved)
                  return failure(body, owner,
                                 "nested reservation loses its reserved "
                                 "receiver ancestry",
                                 block.id, instruction.id);
              // An unactivated failure rolls back to the ordinary exclusive
              // accessor chain before that chain's child-first cleanup.
              for (std::size_t index = 0; index < ancestors.size(); ++index)
                changingLoan(ancestors[index]) =
                    index == 0 ? MirLoanFlowState::Active
                               : MirLoanFlowState::Suspended;
              const auto outer = body.loans[ancestors.back() - 1].parent;
              if (outer != 0 &&
                  body.loans[outer - 1].access == AccessMode::Mutable)
                changingLoan(outer) = MirLoanFlowState::Suspended;
              continue;
            }
            if (!reservationParentReady(parent, loan)) {
              return failure(body, owner,
                             "ending two-phase reservation " +
                                 std::to_string(loan) + " finds parent loan " +
                                 std::to_string(parent) +
                                 " in an inconsistent flow state",
                             block.id, instruction.id);
            }
            continue;
          }
          const auto suspendsParentFor = [&](MirLoanId child) {
            return suspendsParentCapability(body.loans[child - 1], parent);
          };
          const bool siblingSuspends = std::any_of(
              children[parent - 1].begin(), children[parent - 1].end(),
              [&](MirLoanId child) {
                return (loanFlowContains(active[child - 1],
                                         MirLoanFlowState::Active) ||
                        loanFlowContains(active[child - 1],
                                         MirLoanFlowState::Suspended)) &&
                       suspendsParentFor(child);
              });
          const bool suspendsParent =
              suspendsParentFor(loan) || siblingSuspends;
          const MirLoanFlowState expectedParent =
              suspendsParent ? MirLoanFlowState::Suspended
                             : MirLoanFlowState::Active;
          const bool conditionalParent =
              conditional && conditionalDependencies.contains(parent) &&
              !loanFlowContains(active[parent - 1],
                                MirLoanFlowState::Reserved) &&
              loanFlowContains(active[parent - 1], expectedParent);
          if (active[parent - 1] != expectedParent && !conditionalParent) {
            return failure(body, owner,
                           "ending child loan " + std::to_string(loan) +
                               " finds parent loan " + std::to_string(parent) +
                               " in an inconsistent flow state",
                           block.id, instruction.id);
          }
          if (suspendsParent) {
            if (!siblingSuspends) {
              changingLoan(parent) =
                  loanFlowContains(active[parent - 1],
                                   MirLoanFlowState::Inactive)
                      ? MirLoanFlowState::MaybeActive
                      : MirLoanFlowState::Active;
            }
          }
        }
        continue;
      }

      if (instruction.loan) {
        if (auto invalid = requireStoredDependency(
                *instruction.loan, "loan production or activation",
                instruction.id)) {
          return *invalid;
        }
        const auto &produced = body.loans[*instruction.loan - 1];
        const auto authorities = additionalLoanAuthorities(body, produced);
        for (const auto &dependency : produced.additionalDependencies) {
          const auto authority =
              dependency.parent != 0
                  ? dependency.parent
                  : dependencyAuthority(body, dependency.source);
          if (std::find(authorities.begin(), authorities.end(), authority) ==
              authorities.end())
            continue;
          if ((active[authority - 1] != MirLoanFlowState::Active &&
               active[authority - 1] != MirLoanFlowState::Suspended) ||
              !loanPermitsPlace(
                  body, body.loans[authority - 1],
                  canonicalPlace(body, dependency.source, bindingLoans, active),
                  dependency.access, bindingLoans, active))
            return failure(body, owner,
                           "composed loan dependency lacks a live input "
                           "authority with the required access",
                           block.id, instruction.id);
          if (auto invalid = requireStoredDependency(
                  authority, "composed loan dependency", instruction.id))
            return *invalid;
        }
      }

      if (instruction.kind == MirInstructionKind::ActivateBorrow) {
        const MirLoanId loan = *instruction.loan;
        const MirLoan &reserved = body.loans[loan - 1];
        if (!reserved.twoPhase ||
            active[loan - 1] != MirLoanFlowState::Reserved) {
          return failure(body, owner,
                         "loan " + std::to_string(loan) +
                             " is activated without one live two-phase "
                             "reservation",
                         block.id, instruction.id);
        }
        const MirLoanId parent = reserved.parent;
        const auto ancestors = reservationAncestors(reserved);
        const MirLoanId outer = ancestors.empty()
                                    ? parent
                                    : body.loans[ancestors.back() - 1].parent;
        if ((!ancestors.empty() &&
             std::any_of(ancestors.begin(), ancestors.end(),
                         [&](MirLoanId ancestor) {
                           return active[ancestor - 1] !=
                                  MirLoanFlowState::Reserved;
                         })) ||
            (outer != 0 &&
             (ancestors.empty()
                  ? !reservationParentReady(outer, loan)
                  : active[outer - 1] != MirLoanFlowState::Active))) {
          return failure(body, owner,
                         "two-phase loan " + std::to_string(loan) +
                             " cannot activate while its parent loan is not "
                             "active",
                         block.id, instruction.id);
        }
        const MirCanonicalPlace reservedPlace =
            canonicalPlace(body, reserved.source, bindingLoans, active);
        if (reservedPlace.ambiguous) {
          return failure(body, owner,
                         "two-phase loan " + std::to_string(loan) +
                             " has an ambiguous reserved place",
                         block.id, instruction.id);
        }
        for (const auto id : liveLoanIds()) {
          const auto &other = body.loans[id - 1];
          if (other.id == loan || other.id == parent ||
              active[other.id - 1] == MirLoanFlowState::Inactive ||
              isLoanAncestor(body, other.id, loan) ||
              abstractAuthorityForLoan(other, reserved)) {
            continue;
          }
          const MirCanonicalPlace otherPlace =
              canonicalPlace(body, other.source, bindingLoans, active);
          if (abstractStoredEntry(body, other) &&
              sameCanonicalRoot(reservedPlace, otherPlace) &&
              !abstractStoredAccess(other, reservedPlace).overlaps)
            continue;
          if (canonicalPlacesOverlap(reservedPlace, otherPlace)) {
            return failure(body, owner,
                           "two-phase loan " + std::to_string(loan) +
                               " activates while overlapping loan " +
                               std::to_string(other.id) + " remains live",
                           block.id, instruction.id);
          }
        }
        for (const auto ancestor : ancestors)
          changingLoan(ancestor) = MirLoanFlowState::Suspended;
        if (outer != 0 && body.loans[outer - 1].access == AccessMode::Mutable)
          changingLoan(outer) = MirLoanFlowState::Suspended;
        changingLoan(loan) = MirLoanFlowState::Active;
        activatedForCommit = loan;
        continue;
      }

      if (instruction.kind == MirInstructionKind::Borrow && instruction.loan &&
          body.loans[*instruction.loan - 1].referenceSelection) {
        const auto &selected = body.loans[*instruction.loan - 1];
        const auto *extract = mir_detail::linearDefinition(
            body, selected.referenceSelection->value);
        if (!extract || !extract->payloadExtractionKind || selected.twoPhase ||
            selected.entry || selected.escapes ||
            selected.kind != MirLoanKind::Local ||
            active[selected.id - 1] != MirLoanFlowState::Inactive)
          return failure(body, owner,
                         "selected reference lacks an exact local activation",
                         block.id, instruction.id);
        const bool transferredProducer =
            *extract->payloadExtractionKind ==
                PayloadExtractionKind::TransferReference &&
            selected.producedBy == extract->hirValue;
        const MirLoan *transferredGroup = nullptr;
        if (*extract->payloadExtractionKind ==
                PayloadExtractionKind::TransferReference &&
            !transferredProducer) {
          const auto *parent = body.findLoan(selected.parent);
          if (!parent ||
              parent->referenceSelection != selected.referenceSelection ||
              std::any_of(selected.additionalDependencies.begin(),
                          selected.additionalDependencies.end(),
                          [&](const auto &dependency) {
                            return dependency.parent != parent->id;
                          }))
            return failure(body, owner,
                           "selected reference alias lacks its exact live "
                           "handoff successor parent",
                           block.id, instruction.id);
        }
        if (transferredProducer) {
          const auto &handoff = handoffs[selected.id - 1];
          if (!handoff || handoff->block != block.id ||
              !handedOffSelections.erase(selected.id) ||
              active[handoff->group - 1] != MirLoanFlowState::Inactive)
            return failure(body, owner,
                           "selected reference transfer requires a verified "
                           "whole-group arm handoff",
                           block.id, instruction.id);
          transferredGroup = body.findLoan(handoff->group);
        }
        std::vector<MirLoanId> suspended;
        const auto checkOrigin =
            [&](MirPlaceId source, MirLoanId declared,
                AccessMode access) -> std::optional<MirVerificationResult> {
          const auto parent =
              declared ? declared : dependencyAuthority(body, source);
          auto origin = canonicalPlace(body, source, bindingLoans, active);
          if (transferredGroup &&
              !loanPermitsPlace(body, *transferredGroup, origin, access,
                                bindingLoans, active))
            return failure(body, owner,
                           "selected reference handoff substitutes its "
                           "previous group's external authority",
                           block.id, instruction.id);
          if (parent) {
            if ((active[parent - 1] != MirLoanFlowState::Active &&
                 active[parent - 1] != MirLoanFlowState::Suspended) ||
                !loanPermitsPlace(body, body.loans[parent - 1], origin, access,
                                  bindingLoans, active))
              return failure(body, owner,
                             "selected reference lacks an active external "
                             "parent with the required access",
                             block.id, instruction.id);
            if (auto invalid = requireStoredDependency(
                    parent, "selected reference origin", instruction.id))
              return invalid;
            origin.throughLoan = parent;
            if (loanPermitsPlace(body, body.loans[parent - 1], origin,
                                 AccessMode::Mutable, bindingLoans, active) &&
                std::find(suspended.begin(), suspended.end(), parent) ==
                    suspended.end())
              suspended.push_back(parent);
          }
          return checkCanonicalPlace(
              source, origin, access == AccessMode::Mutable,
              "selected reference activation", instruction.id, parent);
        };
        if (auto invalid =
                checkOrigin(selected.source, selected.parent, selected.access))
          return *invalid;
        for (const auto &dependency : selected.additionalDependencies)
          if (auto invalid = checkOrigin(dependency.source, dependency.parent,
                                         dependency.access))
            return *invalid;
        for (const auto parent : suspended)
          changingLoan(parent) = MirLoanFlowState::Suspended;
        changingLoan(selected.id) = MirLoanFlowState::Active;
        continue;
      }

      if (instruction.kind == MirInstructionKind::Borrow && instruction.loan &&
          body.loans[*instruction.loan - 1].parent != 0) {
        const MirLoanId loan = *instruction.loan;
        const MirLoanId parent = body.loans[loan - 1].parent;
        if (body.loans[loan - 1].kind == MirLoanKind::Stored) {
          return failure(body, owner,
                         "stored child loan " + std::to_string(loan) +
                             " must be produced by a call or construct",
                         block.id, instruction.id);
        }
        if (active[loan - 1] != MirLoanFlowState::Inactive) {
          return failure(body, owner,
                         "loan " + std::to_string(loan) +
                             " is produced while it is already live",
                         block.id, instruction.id);
        }
        if (instruction.operands.size() != 1 ||
            instruction.operands.front().kind != MirOperandKind::Loan ||
            instruction.operands.front().loan != parent) {
          return failure(body, owner,
                         "child loan " + std::to_string(loan) +
                             " must borrow from its declared parent loan",
                         block.id, instruction.id);
        }
        if (active[parent - 1] == MirLoanFlowState::Inactive) {
          return failure(body, owner,
                         "child loan " + std::to_string(loan) +
                             " is created after parent loan " +
                             std::to_string(parent) + " has ended",
                         block.id, instruction.id);
        }
        if (active[parent - 1] != MirLoanFlowState::Active &&
            active[parent - 1] != MirLoanFlowState::Suspended) {
          if (auto invalid = requireActive(parent, "direct child reborrow",
                                           instruction.id)) {
            return *invalid;
          }
        }
        const MirCanonicalPlace childPlace = canonicalPlace(
            body, body.loans[loan - 1].source, bindingLoans, active);
        if (!loanPermitsPlace(body, body.loans[parent - 1], childPlace,
                              body.loans[loan - 1].access, bindingLoans,
                              active)) {
          return failure(body, owner,
                         "child loan " + std::to_string(loan) +
                             " cannot exclusively reborrow a read-only parent",
                         block.id, instruction.id);
        }
        for (const auto id : liveLoanIds()) {
          const auto &other = body.loans[id - 1];
          if (other.id == parent ||
              active[other.id - 1] == MirLoanFlowState::Inactive ||
              isLoanAncestor(body, other.id, parent) ||
              passedElement(other.id, parent, instruction.id) ||
              abstractAuthorityForLoan(other, body.loans[loan - 1])) {
            continue;
          }
          const MirCanonicalPlace otherPlace =
              canonicalPlace(body, other.source, bindingLoans, active);
          // A by-value carrier formal's entry Stored group is the external
          // dependency its shell holds. A reborrow of that shell which names
          // the group as its stored dependency is derived from it, not a
          // competing sibling (issue #221): the group must grant at least the
          // child's access, and both must reach the same canonical root.
          const MirLoan &child = body.loans[loan - 1];
          if (child.storedDependency == other.id &&
              other.kind == MirLoanKind::Stored && other.entry &&
              !other.escapes && other.parent == 0 &&
              (other.access == AccessMode::Mutable ||
               child.access == AccessMode::ReadOnly) &&
              !childPlace.ambiguous && !otherPlace.ambiguous &&
              sameCanonicalRoot(childPlace, otherPlace))
            continue;
          if (abstractStoredEntry(body, other) &&
              sameCanonicalRoot(childPlace, otherPlace) &&
              !abstractStoredAccess(other, childPlace).overlaps)
            continue;
          const bool primaryOverlap =
              canonicalPlacesOverlap(childPlace, otherPlace);
          bool overlaps = primaryOverlap;
          bool otherWrites =
              primaryOverlap && other.access == AccessMode::Mutable;
          for (const auto &dependency : other.additionalDependencies) {
            const bool overlap = canonicalPlacesOverlap(
                childPlace,
                canonicalPlace(body, dependency.source, bindingLoans, active));
            overlaps = overlaps || overlap;
            otherWrites = otherWrites ||
                          (overlap && dependency.access == AccessMode::Mutable);
          }
          const bool sharedEphemeralAccess =
              body.loans[loan - 1].kind == MirLoanKind::CallResult &&
              other.kind == MirLoanKind::CallResult;
          const auto &parentLoan = body.loans[parent - 1];
          const bool plainReferenceAccess =
              (parentLoan.kind == MirLoanKind::Parameter ||
               parentLoan.kind == MirLoanKind::Local) &&
              parentLoan.storedDependency == 0;
          // A read-only child of a parent that grants no mutation over the
          // child place shares access with every read-only sibling, whatever
          // kind of loan the parent is.
          const bool sharedReadOnlyAccess =
              body.loans[loan - 1].access == AccessMode::ReadOnly &&
              !otherWrites &&
              (sharedEphemeralAccess || plainReferenceAccess ||
               !loanPermitsPlace(body, parentLoan, childPlace,
                                 AccessMode::Mutable, bindingLoans, active));
          if (overlaps && !sharedReadOnlyAccess) {
            // Overlapping live sibling loans are a source aliasing
            // violation, not an internal inconsistency.
            MirVerificationResult rejected =
                failure(body, owner,
                        "child loan " + std::to_string(loan) +
                            " conflicts with active sibling loan " +
                            std::to_string(other.id),
                        block.id, instruction.id);
            rejected.errors.back().borrow = {
                .kind = MirBorrowRejectionKind::Conflict,
                .write = body.loans[loan - 1].access == AccessMode::Mutable,
                .loanAccess = other.access,
                .loan = other.id,
                .instruction = MirInstructionKind::Borrow};
            return rejected;
          }
        }
        if (loanPermitsPlace(body, body.loans[parent - 1], childPlace,
                             AccessMode::Mutable, bindingLoans, active)) {
          changingLoan(parent) = MirLoanFlowState::Suspended;
        }
        changingLoan(loan) = MirLoanFlowState::Active;
        continue;
      }

      if (auto invalid = checkCallBorrowAliases(instruction)) {
        return *invalid;
      }

      const auto permitsSuspendedSharedOrigin = [&](const MirOperand &operand,
                                                    bool selectedOrigin) {
        const MirOperand &resolved = *callInputSource(operand);
        const MirInstruction *readInput =
            instruction.kind == MirInstructionKind::CallInput
                ? &instruction
                : (orderedInvocation(instruction) ? callInputDefinition(operand)
                                                  : nullptr);
        const bool sharedInput =
            readInput != nullptr &&
            readInput->callInputKind == HirCallInputKind::ReadBorrow &&
            readInput->info.type.kind == SemanticType::Reference &&
            readInput->info.type.referenceAccess == AccessMode::ReadOnly;
        // Preparing and consuming the same checked read input have the same
        // permission. A void/scalar-returning call need not publish a result
        // loan to read beside another shared child. A staged loan, if present,
        // must still be live when the invocation consumes it.
        if (sharedInput && readInput != &instruction && readInput->loan &&
            requireActive(*readInput->loan, "shared call input",
                          instruction.id))
          return false;
        if ((!sharedInput &&
             (!selectedOrigin ||
              (instruction.kind != MirInstructionKind::Call &&
               instruction.kind != MirInstructionKind::Construct) ||
              !instruction.loan)) ||
            (resolved.kind != MirOperandKind::Loan &&
             resolved.kind != MirOperandKind::BorrowRead)) {
          return false;
        }
        const MirLoan *produced =
            instruction.loan ? body.findLoan(*instruction.loan) : nullptr;
        const MirLoanId parent =
            sharedInput ? resolved.loan
                        : (produced == nullptr ? 0 : produced->parent);
        if (parent == 0 ||
            (!sharedInput && (produced == nullptr ||
                              (produced->kind != MirLoanKind::CallResult &&
                               produced->kind != MirLoanKind::Stored) ||
                              produced->access != AccessMode::ReadOnly)) ||
            active[parent - 1] != MirLoanFlowState::Suspended ||
            requireStoredDependency(parent, "shared reborrow input",
                                    instruction.id)) {
          return false;
        }
        bool throughParent =
            resolved.kind == MirOperandKind::Loan && resolved.loan == parent;
        if (!throughParent && resolved.place != 0) {
          const MirPlace *place = body.findPlace(resolved.place);
          throughParent = place != nullptr &&
                          place->root == MirPlaceRootKind::Binding &&
                          std::find(body.loans[parent - 1].carriers.begin(),
                                    body.loans[parent - 1].carriers.end(),
                                    place->binding) !=
                              body.loans[parent - 1].carriers.end();
          if (!throughParent) {
            throughParent =
                canonicalPlace(body, resolved.place, bindingLoans, active)
                    .throughLoan == parent;
          }
        }
        const auto &parentLoan = body.loans[parent - 1];
        const bool plainReferenceAccess =
            (parentLoan.kind == MirLoanKind::Parameter ||
             parentLoan.kind == MirLoanKind::Local) &&
            parentLoan.storedDependency == 0;
        return throughParent &&
               std::all_of(
                   children[parent - 1].begin(), children[parent - 1].end(),
                   [&](MirLoanId child) {
                     const MirLoan &sibling = body.loans[child - 1];
                     return active[child - 1] == MirLoanFlowState::Inactive ||
                            ((plainReferenceAccess ||
                              sibling.kind == MirLoanKind::CallResult ||
                              sibling.kind == MirLoanKind::Stored) &&
                             sibling.access == AccessMode::ReadOnly &&
                             std::all_of(sibling.additionalDependencies.begin(),
                                         sibling.additionalDependencies.end(),
                                         [](const auto &dependency) {
                                           return dependency.access ==
                                                  AccessMode::ReadOnly;
                                         }));
                   });
      };

      const auto permitsSuspendedReferenceAddress = [&](const MirOperand
                                                            &operand) {
        // Reference initialization publishes an already checked child
        // address. Its retained loan is provenance, not an executable
        // access through the temporarily suspended parent. No other
        // operand family gains permission to use that parent.
        if (instruction.kind != MirInstructionKind::Initialize ||
            instruction.operands.size() != 1 || !instruction.destination ||
            operand.kind != MirOperandKind::Loan || operand.value != 0)
          return false;
        const MirPlace *destination = body.findPlace(*instruction.destination);
        const MirPlace *address = body.findPlace(operand.place);
        const MirLoan *retained = body.findLoan(operand.loan);
        if (destination == nullptr ||
            destination->root != MirPlaceRootKind::Binding ||
            !destination->projections.empty() ||
            destination->type.kind != SemanticType::Reference ||
            destination->type.referenceAccess != AccessMode::ReadOnly ||
            destination->type.arguments.size() != 1 ||
            destination->type.arguments.front() != operand.type ||
            instruction.info.type != destination->type || address == nullptr ||
            address->root != MirPlaceRootKind::Loan ||
            !address->projections.empty() || address->type != operand.type ||
            address->access != AccessMode::ReadOnly || retained == nullptr ||
            active[retained->id - 1] != MirLoanFlowState::Suspended ||
            std::find(retained->carriers.begin(), retained->carriers.end(),
                      destination->binding) == retained->carriers.end() ||
            requireStoredDependency(
                retained->id, "reference address provenance", instruction.id))
          return false;
        MirLoanId link = address->loan;
        std::unordered_set<MirLoanId> visited;
        while (link != retained->id) {
          const MirLoan *child = body.findLoan(link);
          if (child == nullptr || !visited.insert(link).second ||
              child->kind != MirLoanKind::CallResult || child->entry ||
              child->escapes || !child->carriers.empty() ||
              child->producedBy == 0 || child->access != AccessMode::ReadOnly ||
              active[child->id - 1] != MirLoanFlowState::Active ||
              requireStoredDependency(
                  child->id, "reference address publication", instruction.id))
            return false;
          link = child->parent;
        }
        if (visited.empty())
          return false;
        return std::all_of(
            children[retained->id - 1].begin(),
            children[retained->id - 1].end(), [&](MirLoanId siblingId) {
              const MirLoan &sibling = body.loans[siblingId - 1];
              return active[siblingId - 1] == MirLoanFlowState::Inactive ||
                     (sibling.kind == MirLoanKind::CallResult &&
                      sibling.access == AccessMode::ReadOnly);
            });
      };

      if (instruction.receiver) {
        const bool selectedOrigin =
            instruction.borrowOrigin == BorrowOriginKind::Receiver;
        if (!permitsSuspendedSharedOrigin(*instruction.receiver,
                                          selectedOrigin)) {
          if (auto invalid = checkOperand(*instruction.receiver, "a receiver",
                                          instruction.id)) {
            return *invalid;
          }
        }
      }
      for (std::size_t operandIndex = 0;
           operandIndex < instruction.operands.size(); ++operandIndex) {
        const MirOperand &operand = instruction.operands[operandIndex];
        const bool selectedOrigin =
            instruction.borrowOrigin == BorrowOriginKind::Argument &&
            instruction.borrowArgument == operandIndex;
        // A payload extraction reads only its selected field: a loan that
        // another payload field of the same alternative selected is disjoint.
        siblingPayloadLoans.clear();
        if (instruction.kind == MirInstructionKind::Compute &&
            instruction.operation == MirOperation::PayloadExtract &&
            instruction.enumVariant && instruction.payloadIndex &&
            operand.place != 0) {
          for (const MirLoan &loan : body.loans) {
            if (!loan.referenceSelection)
              continue;
            const MirValue *selected =
                body.findValue(loan.referenceSelection->value);
            const MirBlock *defining =
                selected ? body.findBlock(selected->definitionBlock) : nullptr;
            if (defining == nullptr)
              continue;
            for (const MirInstruction &producer : defining->instructions)
              if (producer.id == selected->definition &&
                  producer.kind == MirInstructionKind::Compute &&
                  producer.operation == MirOperation::PayloadExtract &&
                  producer.enumVariant == instruction.enumVariant &&
                  producer.payloadIndex && producer.operands.size() == 1 &&
                  producer.operands.front().place == operand.place &&
                  *producer.payloadIndex != *instruction.payloadIndex)
                siblingPayloadLoans.insert(loan.id);
          }
        }
        if (!permitsSuspendedSharedOrigin(operand, selectedOrigin) &&
            !permitsSuspendedReferenceAddress(operand)) {
          if (auto invalid = checkOperand(operand, "an instruction operand",
                                          instruction.id)) {
            return *invalid;
          }
        }
        siblingPayloadLoans.clear();
      }
      std::vector<std::pair<MirCanonicalPlace, AccessMode>> parallelAccesses;
      for (const auto &task : instruction.scopedThreadTasks) {
        if (task.dependency == 0)
          continue;
        if (body.findLoan(task.dependency) == nullptr)
          return failure(body, owner,
                         "parallel task has no body-local dependency loan",
                         block.id, instruction.id);
        if (auto invalid = requireActive(task.dependency, "parallel task scope",
                                         instruction.id))
          return *invalid;
        const auto &loan = *body.findLoan(task.dependency);
        std::vector<MirLoanDependency> accesses = loan.additionalDependencies;
        accesses.insert(accesses.begin(),
                        {.source = loan.source,
                         .designatedFields = loan.designatedFields,
                         .access = loan.access,
                         .conditions = loan.conditions});
        std::vector<std::pair<MirCanonicalPlace, AccessMode>> taskAccesses;
        for (const auto &access : accesses) {
          auto origin =
              canonicalPlace(body, loan.entry ? loan.source : access.source,
                             bindingLoans, active);
          if (loan.entry && loan.kind == MirLoanKind::Stored) {
            // Entry dependencies are field-relative contracts. In particular
            // additional entries deliberately have no concrete source ID.
            // Preserve their carrier/pack-element prefix and selected field
            // instead of comparing a missing source as an unknown alias.
            for (const auto field : access.designatedFields)
              origin.projections.push_back(
                  {.kind = MirProjectionKind::Field, .field = field});
            origin.projections.push_back(
                {.kind = MirProjectionKind::Dereference});
          }
          for (const auto &[previous, mode] : parallelAccesses)
            if ((access.access == AccessMode::Mutable ||
                 mode == AccessMode::Mutable) &&
                canonicalPlacesOverlap(origin, previous))
              return failure(body, owner,
                             "parallel task loans have conflicting access",
                             block.id, instruction.id);
          taskAccesses.emplace_back(std::move(origin), access.access);
        }
        parallelAccesses.insert(parallelAccesses.end(), taskAccesses.begin(),
                                taskAccesses.end());
      }
      if (instruction.retainedOwnerPlace) {
        const MirPlace *referent =
            instruction.operands.size() == 1
                ? body.findPlace(instruction.operands.front().place)
                : nullptr;
        // The stage's exact, temporary accessor loan supplies execution
        // access; it does not make other aliases to the owner consumable.
        // The local shape and program proof independently bind this loan to
        // this anchor and to a transparent UniqueOwner accessor.
        if (referent == nullptr || referent->root != MirPlaceRootKind::Loan)
          return failure(body, owner,
                         "retained owner has no exact accessor loan", block.id,
                         instruction.id);
        if (auto invalid = checkPlace(*instruction.retainedOwnerPlace, true,
                                      "retained owner consumption",
                                      instruction.id, referent->loan))
          return *invalid;
      }
      if (instruction.destination) {
        bool carrierDrop = false;
        if (instruction.kind == MirInstructionKind::Drop) {
          const MirPlace *dropped = body.findPlace(*instruction.destination);
          if (dropped != nullptr &&
              dropped->root == MirPlaceRootKind::Binding &&
              dropped->projections.empty() &&
              dropped->traits.containsBorrowedState) {
            const auto found = bindingLoans.find(dropped->binding);
            MirLoanId carrierLoan = 0;
            bool ambiguous = false;
            if (found != bindingLoans.end()) {
              for (const MirLoanId loan : found->second) {
                if (active[loan - 1] == MirLoanFlowState::Inactive) {
                  continue;
                }
                if (carrierLoan != 0) {
                  ambiguous = true;
                  break;
                }
                carrierLoan = loan;
              }
            }
            if (!ambiguous && carrierLoan != 0) {
              carrierDrop = true;
              if (auto invalid =
                      requireActive(carrierLoan, "an instruction destination",
                                    instruction.id)) {
                return *invalid;
              }
              if (auto invalid = checkPlace(*instruction.destination, true,
                                            "a carrier shell drop",
                                            instruction.id, carrierLoan)) {
                return *invalid;
              }
            }
          }
        }
        if (!carrierDrop) {
          if (auto invalid =
                  checkPlace(*instruction.destination, true,
                             "an instruction destination", instruction.id)) {
            return *invalid;
          }
        }
      }

      if (instruction.loan) {
        const MirLoanId loan = *instruction.loan;
        const MirLoanId parent = body.loans[loan - 1].parent;
        // A field-mapped shared carrier borrowing an exclusive abstract
        // entry must retain that parent. Otherwise it would evade suspension
        // by masquerading as an unrelated root loan of caller-owned storage.
        if (parent == 0 && body.loans[loan - 1].kind == MirLoanKind::Stored &&
            body.loans[loan - 1].access == AccessMode::ReadOnly &&
            !instruction.borrowFields.empty()) {
          const auto referent = canonicalPlace(
              body, body.loans[loan - 1].source, bindingLoans, active);
          for (const auto &entry : body.loans)
            if (entry.id != loan && abstractStoredEntry(body, entry) &&
                active[entry.id - 1] != MirLoanFlowState::Inactive &&
                loanPermitsPlace(body, entry, referent, AccessMode::Mutable,
                                 bindingLoans, active))
              return failure(body, owner,
                             "mapped shared carrier loses its exclusive "
                             "abstract parent",
                             block.id, instruction.id);
        }
        if (parent != 0) {
          MirLoanId selectedAlias = 0;
          bool calleePublishedDependency = false;
          const auto operandFromParent = [&](const MirOperand &operand) {
            // A shared reference that a call published from the declared
            // parent carries that parent's authority; reading through it
            // reborrows the same referent under the parent.
            const auto sharedPublishedChild = [&](MirLoanId childId) {
              const auto *child = body.findLoan(childId);
              return child != nullptr &&
                     child->kind == MirLoanKind::CallResult &&
                     child->parent == parent &&
                     child->access == AccessMode::ReadOnly &&
                     body.loans[loan - 1].access == AccessMode::ReadOnly &&
                     active[child->id - 1] == MirLoanFlowState::Active &&
                     active[parent - 1] == MirLoanFlowState::Active;
            };
            const auto mappedAliasDependency = [&](MirLoanId aliasId) {
              const auto *alias = body.findLoan(aliasId);
              const auto &dependency = body.loans[parent - 1];
              const auto &result = body.loans[loan - 1];
              if (alias == nullptr || alias->storedDependency != parent ||
                  active[aliasId - 1] != MirLoanFlowState::Active ||
                  active[parent - 1] != MirLoanFlowState::Active ||
                  dependency.kind != MirLoanKind::Stored ||
                  instruction.kind != MirInstructionKind::Call ||
                  instruction.borrowFields.size() != 1)
                return false;
              const auto &mapping = instruction.borrowFields.front();
              const bool referenceResult =
                  result.kind == MirLoanKind::CallResult &&
                  mapping.resultFields.empty();
              const bool carrierResult =
                  result.kind == MirLoanKind::Stored &&
                  instruction.info.category == ValueCategory::Value &&
                  instruction.info.type.kind == SemanticType::Class &&
                  instruction.info.traits.containsBorrowedState &&
                  !mapping.resultFields.empty() &&
                  result.additionalDependencies.empty() &&
                  (result.designatedFields.empty() ||
                   result.designatedFields == mapping.resultFields);
              if ((!referenceResult && !carrierResult) ||
                  mapping.sourceFields.empty() ||
                  mapping.origin != instruction.borrowOrigin ||
                  mapping.access != result.access ||
                  (mapping.origin == BorrowOriginKind::Argument &&
                   mapping.parameter != instruction.borrowArgument))
                return false;
              // The selected alias explicitly retains this exact dependency;
              // unrelated overlapping owners are not interchangeable. The
              // field map names the referent path, and the independent program
              // check substitutes that path against the selected input type.
              // This body check also verifies active access to the published
              // referent rather than accepting the alias link by itself.
              const bool permitted = loanPermitsPlace(
                  body, dependency,
                  canonicalPlace(body, result.source, bindingLoans, active),
                  result.access, bindingLoans, active);
              if (permitted)
                // This exact input alias authorizes the reborrow; it is not
                // an independent overlapping sibling. No other alias is
                // exempted merely for retaining the same external owner.
                selectedAlias = aliasId;
              return permitted;
            };
            const MirOperand *resolved = callInputSource(operand);
            // A temporary's exclusive stored group may hand a read-only
            // result to its parent only when the group retires immediately
            // at publication, before any access: no exclusive sibling then
            // overlaps the shared result. That group is the handoff alias.
            const auto exclusiveGroupRetired = [&](MirLoanId group) {
              const MirBlock *continuation = &block;
              auto next = std::find_if(block.instructions.begin(),
                                       block.instructions.end(),
                                       [&](const auto &candidate) {
                                         return candidate.id == instruction.id;
                                       });
              if (next == block.instructions.end())
                return false;
              ++next;
              if (next == block.instructions.end() &&
                  block.terminator.kind == MirTerminatorKind::Invoke &&
                  block.terminator.invokeInstruction == instruction.id) {
                continuation = body.findBlock(block.terminator.target);
                if (!continuation)
                  return false;
                next = continuation->instructions.begin();
              }
              // A group whose carrier's cleanup does not use its stored
              // references may also retire after that carrier's drop: only
              // ends, the result's own publication and that drop intervene.
              const MirLoan *retiring = body.findLoan(group);
              if (!retiring || retiring->lifecycleBound)
                return false;
              for (; next != continuation->instructions.end(); ++next) {
                if (next->kind == MirInstructionKind::EndBorrow &&
                    next->loan == group) {
                  selectedAlias = group;
                  return true;
                }
                // The result published as a return loan or bound to a
                // reference binding.
                const bool publication =
                    (next->kind == MirInstructionKind::Borrow ||
                     next->kind == MirInstructionKind::Initialize) &&
                    next->operands.size() == 1 &&
                    next->operands.front().kind == MirOperandKind::Loan &&
                    next->operands.front().loan == loan;
                if (next->kind != MirInstructionKind::EndBorrow &&
                    next->kind != MirInstructionKind::Drop && !publication)
                  return false;
              }
              return false;
            };
            // The receiver's mapping, and the named argument lanes a stored
            // class region's union result also borrows. Those lanes are the
            // result's further dependencies, each checked as such.
            const BorrowedFieldOrigin *receiverMapping = nullptr;
            std::size_t laneMappings = 0;
            bool mappingsExact = true;
            for (const auto &candidate : instruction.borrowFields) {
              if (candidate.origin == BorrowOriginKind::Receiver &&
                  receiverMapping == nullptr)
                receiverMapping = &candidate;
              else if (candidate.origin == BorrowOriginKind::Argument &&
                       candidate.access == AccessMode::ReadOnly &&
                       std::find(instruction.borrowArguments.begin(),
                                 instruction.borrowArguments.end(),
                                 candidate.parameter) !=
                           instruction.borrowArguments.end())
                ++laneMappings;
              else
                mappingsExact = false;
            }
            if (instruction.kind == MirInstructionKind::Call &&
                instruction.borrowOrigin == BorrowOriginKind::Receiver &&
                instruction.receiver == operand && receiverMapping &&
                mappingsExact && operand.kind == MirOperandKind::Value) {
              const auto *stage =
                  mir_detail::definitionFor(body, operand.value);
              const auto *shell =
                  stage && stage->loan ? body.findLoan(*stage->loan) : nullptr;
              const auto *place = body.findPlace(resolved->place);
              const auto carrier =
                  place ? findMirTemporaryCarrierDependency(body, *place)
                        : MirTemporaryCarrierDependency{};
              const auto &result = body.loans[loan - 1];
              const auto &mapping = *receiverMapping;
              // The relayed result is either a reference into the stored
              // referent or a further carrier whose mapped fields hold that
              // same referent (a subview); its group names exactly those
              // fields.
              const bool relayedResult =
                  (result.kind == MirLoanKind::CallResult &&
                   mapping.resultFields.empty()) ||
                  (result.kind == MirLoanKind::Stored &&
                   instruction.info.category == ValueCategory::Value &&
                   instruction.info.traits.containsBorrowedState &&
                   !mapping.resultFields.empty() &&
                   result.designatedFields == mapping.resultFields &&
                   result.conditions.empty() && !result.entry &&
                   !result.escapes && !result.twoPhase);
              // A fresh carrier's physical shell and external stored group
              // are distinct authorities. Follow their exact staged identity
              // to the original parameter, not an overlapping owner. Shared
              // extraction can coexist with cleanup of the still-live shell.
              if (stage && stage->kind == MirInstructionKind::CallInput &&
                  stage->callInputRole == MirCallInputRole::Receiver &&
                  stage->callSite == instruction.callSite &&
                  (stage->callInputKind ==
                       HirCallInputKind::ReadTemporaryBorrow ||
                   stage->callInputKind ==
                       HirCallInputKind::MutableTemporaryBorrow) &&
                  shell && carrier && shell->source == place->id &&
                  shell->kind == MirLoanKind::CallArgument &&
                  shell->storedDependency == carrier.loan->id &&
                  carrier.loan->parent == parent &&
                  // Further stored paths of the carrier are other fields'
                  // owners; the result relays the primary path exactly.
                  std::none_of(carrier.loan->additionalDependencies.begin(),
                               carrier.loan->additionalDependencies.end(),
                               [&](const MirLoanDependency &other) {
                                 return other.designatedFields ==
                                        mapping.sourceFields;
                               }) &&
                  (carrier.loan->access == AccessMode::ReadOnly ||
                   exclusiveGroupRetired(carrier.loan->id)) &&
                  relayedResult && result.access == AccessMode::ReadOnly &&
                  result.additionalDependencies.size() == laneMappings &&
                  std::all_of(result.additionalDependencies.begin(),
                              result.additionalDependencies.end(),
                              [&](const MirLoanDependency &lane) {
                                return lane.access == AccessMode::ReadOnly &&
                                       lane.source != carrier.loan->source;
                              }) &&
                  carrier.loan->source == result.source &&
                  mapping.origin == BorrowOriginKind::Receiver &&
                  mapping.access == AccessMode::ReadOnly &&
                  mapping.resultConditions.empty() &&
                  mapping.sourceFields == carrier.loan->designatedFields &&
                  mapping.sourceConditions == carrier.loan->conditions &&
                  active[shell->id - 1] == MirLoanFlowState::Active &&
                  active[carrier.loan->id - 1] == MirLoanFlowState::Active &&
                  (active[parent - 1] == MirLoanFlowState::Active ||
                   (carrier.loan->access == AccessMode::Mutable &&
                    active[parent - 1] == MirLoanFlowState::Suspended) ||
                   // A shared group taken from an exclusive authority
                   // suspends it; the shared result may join that group's
                   // readers while every live child of the authority reads.
                   (carrier.loan->access == AccessMode::ReadOnly &&
                    active[parent - 1] == MirLoanFlowState::Suspended &&
                    std::all_of(children[parent - 1].begin(),
                                children[parent - 1].end(),
                                [&](MirLoanId child) {
                                  return active[child - 1] ==
                                             MirLoanFlowState::Inactive ||
                                         body.loans[child - 1].access ==
                                             AccessMode::ReadOnly;
                                }))))
                return true;
            }
            bool movedCarrier = resolved->kind == MirOperandKind::Move;
            if (resolved->kind == MirOperandKind::Value) {
              const MirValue *value = body.findValue(resolved->value);
              const MirInstruction *producer = nullptr;
              if (value != nullptr) {
                for (const MirBlock &candidateBlock : body.blocks) {
                  const auto found =
                      std::find_if(candidateBlock.instructions.begin(),
                                   candidateBlock.instructions.end(),
                                   [&](const MirInstruction &candidate) {
                                     return candidate.id == value->definition;
                                   });
                  if (found != candidateBlock.instructions.end()) {
                    producer = &*found;
                    break;
                  }
                }
              }
              if (producer != nullptr &&
                  producer->kind == MirInstructionKind::Move &&
                  producer->operands.size() == 1) {
                movedCarrier = true;
                resolved = callInputSource(producer->operands.front());
              }
              // A borrowing object moves into the payload with its borrow. The
              // group of a guard, or an exclusive one, ends as soon as the
              // enum's is published.
              if (producer != nullptr &&
                  stagedPayloadConstruction(instruction) &&
                  operand.kind == MirOperandKind::Value) {
                const auto *stage =
                    mir_detail::definitionFor(body, operand.value);
                const bool staged =
                    stage && stage->kind == MirInstructionKind::CallInput &&
                    stage->callSite == instruction.callSite &&
                    stage->callInputRole == MirCallInputRole::Argument &&
                    stage->callInputIndex < instruction.operands.size() &&
                    instruction.operands[stage->callInputIndex] == operand;
                const bool transferred =
                    staged && stage->preparedParameterDrop &&
                    std::any_of(
                        instruction.lifecycle.begin(),
                        instruction.lifecycle.end(), [&](const auto &event) {
                          return event.kind ==
                                     MirLifecycleEventKind::TransferOut &&
                                 event.source ==
                                     *stage->preparedParameterDrop &&
                                 !event.conditional;
                        });
                const auto &result = body.loans[loan - 1];
                const auto handsOver = [&](MirLoanId id) {
                  const auto *guard = body.findLoan(id);
                  if (!guard ||
                      guard->lifecycleBound != result.lifecycleBound ||
                      (guard->lifecycleBound ? !transferred : !staged) ||
                      guard->kind != MirLoanKind::Stored || guard->entry ||
                      guard->escapes || guard->parent != parent ||
                      guard->source != result.source ||
                      guard->access != result.access ||
                      result.kind != MirLoanKind::Stored ||
                      active[guard->id - 1] != MirLoanFlowState::Active)
                    return false;
                  if (!guard->lifecycleBound &&
                      guard->access == AccessMode::ReadOnly)
                    return stage->callInputKind == HirCallInputKind::MoveValue;
                  const auto publication = std::find_if(
                      block.instructions.begin(), block.instructions.end(),
                      [&](const auto &candidate) {
                        return candidate.id == instruction.id;
                      });
                  if (publication == block.instructions.end())
                    return false;
                  for (auto next = std::next(publication);
                       next != block.instructions.end() &&
                       next->kind == MirInstructionKind::EndBorrow;
                       ++next)
                    if (next->loan == guard->id) {
                      selectedAlias = guard->id;
                      return true;
                    }
                  return false;
                };
                const auto *place = body.findPlace(resolved->place);
                const auto held =
                    producer->kind == MirInstructionKind::Move && place &&
                            place->root == MirPlaceRootKind::Binding &&
                            place->projections.empty()
                        ? bindingLoans.find(place->binding)
                        : bindingLoans.end();
                if (staged &&
                    (held != bindingLoans.end()
                         ? std::any_of(held->second.begin(), held->second.end(),
                                       handsOver)
                         : (producer->kind == MirInstructionKind::Construct ||
                            producer->kind == MirInstructionKind::Call) &&
                               producer->loan &&
                               producer->result == resolved->value &&
                               handsOver(*producer->loan)))
                  return true;
              }
              if (producer != nullptr &&
                  stagedPayloadConstruction(instruction) &&
                  stagedPayloadConstruction(*producer) && producer->loan &&
                  producer->result == resolved->value) {
                const auto *stage =
                    operand.kind == MirOperandKind::Value
                        ? mir_detail::definitionFor(body, operand.value)
                        : nullptr;
                const auto *retained = body.findLoan(*producer->loan);
                const auto &result = body.loans[loan - 1];
                const auto uniqueInputUse = [&](MirValueId id,
                                                MirInstructionId consumer,
                                                std::size_t index) {
                  const auto uses = body.usesOf(id);
                  return uses.size() == 1 &&
                         uses.front().kind ==
                             MirValueUseKind::InstructionOperand &&
                         uses.front().instruction == consumer &&
                         uses.front().operandIndex == index;
                };
                bool retiredAtPublication = false;
                const auto publication = std::find_if(
                    block.instructions.begin(), block.instructions.end(),
                    [&](const auto &candidate) {
                      return candidate.id == instruction.id;
                    });
                if (publication != block.instructions.end())
                  for (auto next = std::next(publication);
                       next != block.instructions.end() &&
                       next->kind == MirInstructionKind::EndBorrow;
                       ++next)
                    if (next->loan == producer->loan)
                      retiredAtPublication = true;
                const bool sharedCopy =
                    retained != nullptr && producer->info.traits.copyable &&
                    retained->access == AccessMode::ReadOnly &&
                    result.access == AccessMode::ReadOnly &&
                    std::all_of(retained->additionalDependencies.begin(),
                                retained->additionalDependencies.end(),
                                [](const auto &dependency) {
                                  return dependency.access ==
                                         AccessMode::ReadOnly;
                                });
                const bool exclusiveTransfer =
                    stage != nullptr && stage->result && retained != nullptr &&
                    producer->info.traits.movable &&
                    retained->access == result.access &&
                    (retained->access == AccessMode::Mutable ||
                     std::any_of(retained->additionalDependencies.begin(),
                                 retained->additionalDependencies.end(),
                                 [](const auto &dependency) {
                                   return dependency.access ==
                                          AccessMode::Mutable;
                                 })) &&
                    uniqueInputUse(*producer->result, stage->id, 0) &&
                    uniqueInputUse(*stage->result, instruction.id,
                                   stage->callInputIndex) &&
                    retiredAtPublication;
                // A staged copy of a fresh shared carrier retains the exact
                // producer's live external authority. Neither a coincident
                // origin place nor a dependency annotation can substitute for
                // this SSA producer/stage/group chain. A fresh carrier with
                // exclusive dependencies has one use and retires its old group
                // immediately at successful publication, before any access.
                if (stage != nullptr &&
                    stage->kind == MirInstructionKind::CallInput &&
                    stage->callSite == instruction.callSite &&
                    stage->callInputRole == MirCallInputRole::Argument &&
                    stage->callInputIndex < instruction.parameterTypes.size() &&
                    instruction.operands[stage->callInputIndex] == operand &&
                    instruction.parameterTypes[stage->callInputIndex] ==
                        producer->info.type &&
                    stage->info.type == producer->info.type &&
                    stage->callInputKind == HirCallInputKind::Value &&
                    !stage->preparedParameterDrop &&
                    stage->operands.size() == 1 &&
                    stage->operands.front() == *resolved &&
                    retained != nullptr &&
                    retained->kind == MirLoanKind::Stored && !retained->entry &&
                    !retained->escapes &&
                    retained->producedBy == producer->hirValue &&
                    retained->parent == parent &&
                    retained->source == result.source &&
                    (sharedCopy || exclusiveTransfer) &&
                    active[retained->id - 1] == MirLoanFlowState::Active &&
                    result.kind == MirLoanKind::Stored) {
                  if (exclusiveTransfer)
                    selectedAlias = retained->id;
                  return true;
                }
              }
              if (producer != nullptr &&
                  producer->kind == MirInstructionKind::Construct &&
                  producer->constructorTarget && producer->loan &&
                  producer->result == resolved->value &&
                  instruction.borrowOrigin == BorrowOriginKind::Argument &&
                  instruction.borrowArgument <
                      instruction.parameterTypes.size() &&
                  instruction.parameterTypes[instruction.borrowArgument] ==
                      producer->info.type &&
                  producer->info.type.kind == SemanticType::Class) {
                const auto *stage =
                    operand.kind == MirOperandKind::Value
                        ? mir_detail::definitionFor(body, operand.value)
                        : nullptr;
                const auto *retained = body.findLoan(*producer->loan);
                const auto &result = body.loans[loan - 1];
                // Consuming a fresh owning carrier transfers its exact
                // external ancestry, just like consuming a named carrier.
                // The prepared parameter must own this same SSA producer;
                // overlapping places or an arbitrary stored loan are not
                // sufficient evidence of that transfer.
                if (stage != nullptr &&
                    stage->kind == MirInstructionKind::CallInput &&
                    stage->callSite == instruction.hirValue &&
                    stage->callInputRole == MirCallInputRole::Argument &&
                    stage->callInputIndex == instruction.borrowArgument &&
                    stage->callInputKind == HirCallInputKind::MoveValue &&
                    stage->preparedParameterDrop &&
                    stage->operands.size() == 1 &&
                    stage->operands.front() == *resolved &&
                    std::any_of(
                        instruction.lifecycle.begin(),
                        instruction.lifecycle.end(),
                        [&](const auto &event) {
                          return event.kind ==
                                     MirLifecycleEventKind::TransferOut &&
                                 event.source ==
                                     *stage->preparedParameterDrop &&
                                 !event.conditional && !event.failureCleanup;
                        }) &&
                    retained != nullptr &&
                    retained->kind == MirLoanKind::Stored && !retained->entry &&
                    !retained->escapes &&
                    retained->producedBy == producer->hirValue &&
                    retained->parent == parent &&
                    retained->source == result.source &&
                    retained->access == result.access &&
                    active[retained->id - 1] == MirLoanFlowState::Active &&
                    result.kind == MirLoanKind::Stored)
                  return true;
              }
              if (producer != nullptr && producer->loan &&
                  abstractStoredEntry(body, body.loans[parent - 1])) {
                const auto *retained = body.findLoan(*producer->loan);
                if (retained != nullptr &&
                    active[retained->id - 1] == MirLoanFlowState::Active &&
                    retained->access == AccessMode::ReadOnly &&
                    loanPermitsPlace(body, body.loans[parent - 1],
                                     canonicalPlace(body, retained->source,
                                                    bindingLoans, active),
                                     body.loans[loan - 1].access, bindingLoans,
                                     active))
                  return true;
              }
            }
            // A shared result read through references to the carrier that
            // holds the parent. Program verification replays the exact field
            // path.
            const auto *path = body.findPlace(resolved->place);
            if (body.loans[loan - 1].access == AccessMode::ReadOnly &&
                (resolved->kind == MirOperandKind::BorrowRead ||
                 resolved->kind == MirOperandKind::Loan) &&
                path && path->root == MirPlaceRootKind::Binding &&
                mirPlainStoredDependency(body.findLoan(parent))) {
              std::vector<HirBindingId> pending{path->binding};
              std::set<HirBindingId> reached;
              while (!pending.empty()) {
                const auto local = pending.back();
                pending.pop_back();
                const auto held = bindingLoans.find(local);
                if (!reached.insert(local).second || held == bindingLoans.end())
                  continue;
                for (const auto id : held->second) {
                  if (active[id - 1] == MirLoanFlowState::Inactive)
                    continue;
                  if (id == parent)
                    return true;
                  const auto *source =
                      body.findPlace(body.loans[id - 1].source);
                  if (source && source->root == MirPlaceRootKind::Binding)
                    pending.push_back(source->binding);
                }
              }
            }
            if (resolved->kind == MirOperandKind::Loan) {
              return resolved->loan == parent ||
                     mappedAliasDependency(resolved->loan) ||
                     sharedPublishedChild(resolved->loan);
            }
            if (resolved->place == 0) {
              return false;
            }
            const MirPlace *place = body.findPlace(resolved->place);
            if (place != nullptr && place->root == MirPlaceRootKind::Binding &&
                (std::find(body.loans[parent - 1].carriers.begin(),
                           body.loans[parent - 1].carriers.end(),
                           place->binding) !=
                     body.loans[parent - 1].carriers.end() ||
                 (place->projections.empty() &&
                  mir_detail::bindingReceivedStoredLoan(body, place->binding,
                                                        parent)))) {
              return true;
            }
            const MirCanonicalPlace operandPlace =
                canonicalPlace(body, resolved->place, bindingLoans, active);
            if (operandPlace.throughLoan == parent)
              return true;
            if (sharedPublishedChild(operandPlace.throughLoan))
              return true;
            // A reference-field projection of an incoming carrier (including
            // `this`) has a concrete place rather than a Loan operand. Its
            // abstract stored entry is nevertheless the exact authority for
            // that referent. Reuse the field/access proof, requiring the
            // selected input to name the result origin exactly; mere overlap
            // with the carrier shell cannot establish this ancestry.
            const auto &dependency = body.loans[parent - 1];
            const auto &result = body.loans[loan - 1];
            const auto *stage = callInputDefinition(operand);
            // A callee's verified construction may grant result exclusion
            // independently of its shared input address. The parent retains
            // that input's actual permission and lifetime; program contracts
            // separately bind the result to the exact callee/constructor.
            // Either parent access permits the shared input: reaching it
            // through `mut T&` rather than `T&` grants no less. The result's
            // own designated field is provenance, not another dependency.
            const bool publishedDependency =
                result.kind == MirLoanKind::Stored && result.lifecycleBound &&
                !result.entry && !result.escapes && !result.twoPhase &&
                result.access == AccessMode::Mutable &&
                result.additionalDependencies.empty() &&
                instruction.borrowAccess == result.access &&
                instruction.hirValue == result.producedBy &&
                instruction.result &&
                instruction.info.traits.containsBorrowedState &&
                instruction.borrowArguments.empty() &&
                instruction.borrowFields.empty() &&
                ((instruction.kind == MirInstructionKind::Call &&
                  instruction.intrinsic == IntrinsicKind::None &&
                  instruction.functionTarget) ||
                 (instruction.kind == MirInstructionKind::Construct &&
                  instruction.constructorTarget)) &&
                stage && stage->callSite == instruction.callSite &&
                stage->callInputKind == HirCallInputKind::ReadBorrow &&
                resolved->kind == MirOperandKind::BorrowRead &&
                ((instruction.borrowOrigin == BorrowOriginKind::Receiver &&
                  stage->callInputRole == MirCallInputRole::Receiver &&
                  stage->callInputIndex == 0) ||
                 (instruction.borrowOrigin == BorrowOriginKind::Argument &&
                  stage->callInputRole == MirCallInputRole::Argument &&
                  stage->callInputIndex == instruction.borrowArgument));
            const AccessMode inputAccess =
                publishedDependency ? AccessMode::ReadOnly : result.access;
            // A mapped accessor receives the containing carrier, while its
            // result names the selected stored referent. Bind that exact
            // staged input and field path before asking the abstract entry
            // for permission; overlapping receiver storage is insufficient.
            auto selectedInput = operandPlace;
            if (stage && stage->callSite == instruction.callSite &&
                instruction.kind == MirInstructionKind::Call &&
                instruction.functionTarget &&
                instruction.borrowFields.size() == 1 &&
                result.kind == MirLoanKind::Stored &&
                result.additionalDependencies.empty()) {
              const auto &mapping = instruction.borrowFields.front();
              const bool receiverInput =
                  mapping.origin == BorrowOriginKind::Receiver &&
                  instruction.borrowOrigin == BorrowOriginKind::Receiver &&
                  instruction.receiver == operand &&
                  stage->callInputRole == MirCallInputRole::Receiver &&
                  stage->callInputIndex == 0;
              const bool argumentInput =
                  mapping.origin == BorrowOriginKind::Argument &&
                  instruction.borrowOrigin == BorrowOriginKind::Argument &&
                  mapping.parameter == instruction.borrowArgument &&
                  stage->callInputRole == MirCallInputRole::Argument &&
                  stage->callInputIndex == mapping.parameter;
              if ((receiverInput || argumentInput) &&
                  !mapping.sourceFields.empty() &&
                  mapping.sourceConditions.empty() &&
                  mapping.resultConditions.empty() &&
                  mapping.resultFields == result.designatedFields &&
                  mapping.access == result.access) {
                for (const auto field : mapping.sourceFields)
                  selectedInput.projections.push_back(
                      {.kind = MirProjectionKind::Field, .field = field});
                selectedInput.projections.push_back(
                    {.kind = MirProjectionKind::Dereference});
              }
            }
            if ((resolved->kind == MirOperandKind::BorrowRead ||
                 resolved->kind == MirOperandKind::BorrowWrite) &&
                (inputAccess == AccessMode::ReadOnly ||
                 resolved->kind == MirOperandKind::BorrowWrite) &&
                abstractStoredEntry(body, dependency) &&
                active[parent - 1] == MirLoanFlowState::Active &&
                sameCanonicalPlace(selectedInput,
                                   canonicalPlace(body, result.source,
                                                  bindingLoans, active)) &&
                loanPermitsPlace(body, dependency, selectedInput, inputAccess,
                                 bindingLoans, active)) {
              calleePublishedDependency = publishedDependency;
              // A formal carrier's alias selects this referent through the
              // stored reference that the parent entry describes. Like a
              // mapped field alias, it authorizes the reborrow rather than
              // competing with it as an overlapping sibling. A local reborrow
              // of that formal (a shared reference or range binding) retains
              // the same stored dependency and selects it the same way, but
              // only within its own permission: a shared alias exempts its
              // suspended ancestors for a shared result, never an exclusive
              // one. Unrelated overlapping loans still conflict below.
              if (operandPlace.throughLoan != 0) {
                const MirLoan &alias = body.loans[operandPlace.throughLoan - 1];
                if (alias.storedDependency == parent &&
                    active[alias.id - 1] == MirLoanFlowState::Active &&
                    (alias.entry || alias.access == AccessMode::Mutable ||
                     body.loans[loan - 1].access == AccessMode::ReadOnly))
                  selectedAlias = alias.id;
              }
              return true;
            }
            if (mappedAliasDependency(operandPlace.throughLoan))
              return true;
            if (place != nullptr && place->root == MirPlaceRootKind::Binding) {
              const auto aliases = bindingLoans.find(place->binding);
              if (aliases != bindingLoans.end() &&
                  std::count_if(aliases->second.begin(), aliases->second.end(),
                                [&](MirLoanId id) {
                                  return active[id - 1] !=
                                         MirLoanFlowState::Inactive;
                                }) == 1 &&
                  std::any_of(aliases->second.begin(), aliases->second.end(),
                              mappedAliasDependency))
                return true;
            }
            // An owned argument forwards the external ancestry of its
            // consumed carrier, rather than borrowing that carrier shell.
            // Call-input/lifecycle verification separately proves the exact
            // by-value transfer; this check binds its active stored loan to
            // the declared parent instead of accepting any overlapping owner.
            const auto inheritedParent = [&](MirLoanId id) {
              const auto *transferred = body.findLoan(id);
              return transferred && transferred->kind == MirLoanKind::Stored &&
                     transferred->parent == parent &&
                     active[transferred->id - 1] != MirLoanFlowState::Inactive;
            };
            const auto binding =
                place && place->root == MirPlaceRootKind::Binding &&
                        place->projections.empty()
                    ? bindingLoans.find(place->binding)
                    : bindingLoans.end();
            // A fresh carrier moved out of its materialized temporary hands
            // over that temporary's own Stored group.
            const auto *movedTemporary =
                movedCarrier ? body.findPlace(resolved->place) : nullptr;
            const auto temporaryCarrier =
                movedTemporary &&
                        (movedTemporary->root == MirPlaceRootKind::Value ||
                         movedTemporary->root == MirPlaceRootKind::Temporary)
                    ? findMirTemporaryCarrierDependency(body, *movedTemporary)
                    : MirTemporaryCarrierDependency{};
            const bool exactAncestry =
                inheritedParent(operandPlace.throughLoan) ||
                (temporaryCarrier &&
                 inheritedParent(temporaryCarrier.loan->id)) ||
                (binding != bindingLoans.end() &&
                 std::count_if(binding->second.begin(), binding->second.end(),
                               [&](MirLoanId id) {
                                 return active[id - 1] !=
                                        MirLoanFlowState::Inactive;
                               }) == 1 &&
                 std::any_of(binding->second.begin(), binding->second.end(),
                             inheritedParent));
            const auto resultKind = body.loans[loan - 1].kind;
            const bool transfersBorrow =
                (instruction.kind == MirInstructionKind::Call &&
                 instruction.functionTarget &&
                 resultKind == MirLoanKind::CallResult) ||
                (instruction.kind == MirInstructionKind::Construct &&
                 instruction.constructorTarget &&
                 resultKind == MirLoanKind::Stored);
            if (movedCarrier && exactAncestry && transfersBorrow &&
                instruction.borrowOrigin == BorrowOriginKind::Argument) {
              const auto *stage = callInputDefinition(operand);
              const auto &result = body.loans[loan - 1];
              const auto uses = stage && stage->result
                                    ? body.usesOf(*stage->result)
                                    : std::vector<MirValueUse>{};
              const bool exactStage =
                  stage && stage->result && stage->preparedParameterDrop &&
                  stage->callSite == instruction.callSite &&
                  stage->callInputRole == MirCallInputRole::Argument &&
                  stage->callInputIndex == instruction.borrowArgument &&
                  stage->callInputIndex < instruction.parameterTypes.size() &&
                  instruction.parameterTypes[stage->callInputIndex] ==
                      stage->info.type &&
                  stage->info.type.kind != SemanticType::Reference &&
                  stage->info.traits.containsBorrowedState &&
                  stage->callInputKind == HirCallInputKind::MoveValue &&
                  uses.size() == 1 &&
                  uses.front().kind == MirValueUseKind::InstructionOperand &&
                  uses.front().instruction == instruction.id &&
                  uses.front().operandIndex == stage->callInputIndex &&
                  std::any_of(
                      instruction.lifecycle.begin(),
                      instruction.lifecycle.end(),
                      [&](const auto &e) {
                        return e.kind == MirLifecycleEventKind::TransferOut &&
                               e.source == *stage->preparedParameterDrop &&
                               !e.conditional && !e.failureCleanup;
                      });
              const auto transfersAtPublication = [&](MirLoanId transferred) {
                if (!exactStage || !inheritedParent(transferred))
                  return false;
                const auto &group = body.loans[transferred - 1];
                if (active[transferred - 1] != MirLoanFlowState::Active ||
                    !sameCanonicalPlace(canonicalPlace(body, group.source,
                                                       bindingLoans, active),
                                        canonicalPlace(body, result.source,
                                                       bindingLoans, active)) ||
                    (result.access == AccessMode::Mutable &&
                     group.access != AccessMode::Mutable))
                  return false;
                // Read-only authority may be shared: the consumed group can
                // end later in its full expression, as other shared loans of
                // the referent may overlap the published reference.
                if (result.access == AccessMode::ReadOnly &&
                    group.access == AccessMode::ReadOnly) {
                  selectedAlias = transferred;
                  return true;
                }
                const MirBlock *continuation = &block;
                auto next = std::find_if(
                    block.instructions.begin(), block.instructions.end(),
                    [&](const auto &candidate) {
                      return candidate.id == instruction.id;
                    });
                if (next == block.instructions.end())
                  return false;
                ++next;
                if (next == block.instructions.end() &&
                    block.terminator.kind == MirTerminatorKind::Invoke &&
                    block.terminator.invokeInstruction == instruction.id) {
                  continuation = body.findBlock(block.terminator.target);
                  if (!continuation)
                    return false;
                  next = continuation->instructions.begin();
                }
                for (; next != continuation->instructions.end() &&
                       next->kind == MirInstructionKind::EndBorrow;
                     ++next)
                  if (next->loan == transferred) {
                    selectedAlias = transferred;
                    return true;
                  }
                return false;
              };
              // The callee's complete return mapping is independently checked
              // at program level. Here the exact single-use staged move owns
              // this input group and its normal continuation retires that
              // group before any access. Only that consumed alias may overlap
              // the newly published external reference during the handoff.
              if (transfersAtPublication(operandPlace.throughLoan) ||
                  (temporaryCarrier &&
                   transfersAtPublication(temporaryCarrier.loan->id)) ||
                  (binding != bindingLoans.end() &&
                   std::any_of(binding->second.begin(), binding->second.end(),
                               transfersAtPublication)))
                return true;
            }
            // A generated move construction consumes its moved carrier just
            // as an owned parameter does: its nominal `T&&` formal only
            // selects the special member, and the result relocates the same
            // stored references, so it forwards that exact ancestry too.
            const bool generatedMove =
                instruction.kind == MirInstructionKind::Construct &&
                !instruction.constructorTarget &&
                instruction.constructorKind == ConstructorKind::Move &&
                instruction.operands.size() == 1 &&
                instruction.borrowArgument == 0 &&
                instruction.borrowArguments.empty() &&
                instruction.borrowFields.empty();
            return movedCarrier &&
                   instruction.borrowOrigin == BorrowOriginKind::Argument &&
                   instruction.borrowArgument <
                       instruction.parameterTypes.size() &&
                   (generatedMove ||
                    instruction.parameterTypes[instruction.borrowArgument]
                            .kind != SemanticType::Reference) &&
                   body.loans[loan - 1].kind == MirLoanKind::Stored &&
                   exactAncestry;
          };
          bool selectedOriginFromParent = false;
          if (instruction.borrowOrigin == BorrowOriginKind::Receiver &&
              instruction.receiver) {
            selectedOriginFromParent = operandFromParent(*instruction.receiver);
          } else if (instruction.borrowOrigin == BorrowOriginKind::Argument &&
                     instruction.borrowArgument < instruction.operands.size()) {
            selectedOriginFromParent = operandFromParent(
                instruction.operands[instruction.borrowArgument]);
          }
          // Payload fields are independently bound to their exact ordered
          // argument facts by program verification. This body-local check
          // additionally requires a real staged input through the declared
          // parent, then applies the ordinary liveness/exclusion rules below.
          if (stagedPayloadConstruction(instruction))
            selectedOriginFromParent =
                std::any_of(instruction.operands.begin(),
                            instruction.operands.end(), operandFromParent);
          const bool derivedCallResult =
              instruction.kind == MirInstructionKind::Call &&
              body.loans[loan - 1].kind == MirLoanKind::CallResult;
          const bool derivedStoredCarrier =
              (instruction.kind == MirInstructionKind::Call ||
               instruction.kind == MirInstructionKind::Construct ||
               (instruction.kind == MirInstructionKind::Compute &&
                (instruction.operation == MirOperation::Closure ||
                 stagedPayloadConstruction(instruction)))) &&
              body.loans[loan - 1].kind == MirLoanKind::Stored;
          if ((!derivedCallResult && !derivedStoredCarrier) ||
              !selectedOriginFromParent) {
            return failure(body, owner,
                           "derived loan " + std::to_string(loan) +
                               " must be produced through its declared "
                               "parent loan",
                           block.id, instruction.id);
          }
          if (active[loan - 1] != MirLoanFlowState::Inactive) {
            return failure(body, owner,
                           "loan " + std::to_string(loan) +
                               " is produced while it is already live",
                           block.id, instruction.id);
          }
          if (active[parent - 1] == MirLoanFlowState::Inactive ||
              (body.loans[loan - 1].twoPhase &&
               !(reservationAncestors(body.loans[loan - 1]).empty()
                     ? reservationParentReady(parent, loan)
                     : active[parent - 1] == MirLoanFlowState::Active))) {
            return failure(body, owner,
                           "derived loan " + std::to_string(loan) +
                               " is created without one active parent loan " +
                               std::to_string(parent),
                           block.id, instruction.id);
          }
          const MirCanonicalPlace childPlace = canonicalPlace(
              body, body.loans[loan - 1].source, bindingLoans, active);
          const bool fieldMapped = fieldMappedLoans.contains(loan);
          const AccessMode parentPermission = calleePublishedDependency
                                                  ? AccessMode::ReadOnly
                                                  : body.loans[loan - 1].access;
          if (fieldMapped
                  ? !loanPermitsPlace(body, body.loans[parent - 1], childPlace,
                                      parentPermission, bindingLoans, active)
                  : (!calleePublishedDependency &&
                     body.loans[parent - 1].access != AccessMode::Mutable &&
                     body.loans[loan - 1].access != AccessMode::ReadOnly)) {
            return failure(body, owner,
                           "derived loan " + std::to_string(loan) +
                               " cannot mutably reborrow a read-only parent",
                           block.id, instruction.id);
          }
          // A composed parent protects each of its sources; a child derived
          // through any one of them is contained, as a direct reborrow is.
          auto parentSources = body.loans[parent - 1].additionalSources();
          parentSources.insert(parentSources.begin(),
                               body.loans[parent - 1].source);
          if (!fieldMapped &&
              std::none_of(parentSources.begin(), parentSources.end(),
                           [&](MirPlaceId source) {
                             return canonicalPlaceContains(
                                 canonicalPlace(body, source, bindingLoans,
                                                active),
                                 childPlace);
                           })) {
            return failure(body, owner,
                           "derived loan " + std::to_string(loan) +
                               " is not contained within storage protected "
                               "by parent loan " +
                               std::to_string(parent),
                           block.id, instruction.id);
          }
          const auto inheritedFormalShell = [&](const MirLoan &other) {
            const auto &result = body.loans[loan - 1];
            const auto &selected = body.loans[parent - 1];
            if (!other.entry || other.kind != MirLoanKind::Parameter ||
                active[other.id - 1] != MirLoanFlowState::Active ||
                result.kind != MirLoanKind::Stored ||
                result.access != AccessMode::ReadOnly ||
                selected.kind != MirLoanKind::Stored ||
                selected.access != AccessMode::ReadOnly ||
                active[parent - 1] != MirLoanFlowState::Active)
              return false;
            const auto *dependency = body.findLoan(other.storedDependency);
            if (!dependency || !abstractStoredEntry(body, *dependency) ||
                other.source != dependency->source ||
                active[dependency->id - 1] == MirLoanFlowState::Inactive ||
                !isLoanAncestor(body, dependency->id, parent))
              return false;
            const auto access = abstractStoredAccess(*dependency, childPlace);
            // The exact formal shell and its abstract external entry are one
            // incoming authority. A shared descendant keeps that relationship
            // through its checked parent; it does not acquire a competing
            // physical-shell borrow. Owned fields and unrelated aliases remain
            // ordinary overlapping loans.
            return access.referent && !access.invalidReferentProjection &&
                   loanPermitsPlace(body, *dependency, childPlace,
                                    AccessMode::ReadOnly, bindingLoans, active);
          };
          for (const auto id : liveLoanIds()) {
            const auto &other = body.loans[id - 1];
            if (other.id == parent ||
                active[other.id - 1] == MirLoanFlowState::Inactive ||
                isLoanAncestor(body, other.id, parent) ||
                passedElement(other.id, parent, instruction.id) ||
                (selectedAlias != 0 &&
                 (other.id == selectedAlias ||
                  isLoanAncestor(body, other.id, selectedAlias))) ||
                abstractAuthorityForLoan(other, body.loans[loan - 1]) ||
                inheritedFormalShell(other)) {
              continue;
            }
            const MirCanonicalPlace otherPlace =
                canonicalPlace(body, other.source, bindingLoans, active);
            if (abstractStoredEntry(body, other) &&
                sameCanonicalRoot(childPlace, otherPlace) &&
                !abstractStoredAccess(other, childPlace).overlaps)
              continue;
            // As for a direct child: a loan that names a by-value carrier
            // formal's entry Stored group as its stored dependency is derived
            // from that group (issue #221).
            {
              const MirLoan &derived = body.loans[loan - 1];
              if (derived.storedDependency == other.id &&
                  other.kind == MirLoanKind::Stored && other.entry &&
                  !other.escapes && other.parent == 0 &&
                  (other.access == AccessMode::Mutable ||
                   derived.access == AccessMode::ReadOnly) &&
                  !childPlace.ambiguous && !otherPlace.ambiguous &&
                  sameCanonicalRoot(childPlace, otherPlace))
                continue;
            }
            const bool compatibleReadOnlyDependency =
                (body.loans[loan - 1].kind == MirLoanKind::CallResult ||
                 body.loans[loan - 1].kind == MirLoanKind::Stored) &&
                body.loans[loan - 1].access == AccessMode::ReadOnly &&
                other.access == AccessMode::ReadOnly;
            const bool compatibleReservationRead =
                body.loans[loan - 1].access == AccessMode::ReadOnly &&
                active[other.id - 1] == MirLoanFlowState::Reserved;
            if (canonicalPlacesOverlap(childPlace, otherPlace) &&
                !compatibleReadOnlyDependency && !compatibleReservationRead) {
              // Overlapping live sibling loans are a source aliasing
              // violation, not an internal inconsistency.
              MirVerificationResult rejected =
                  failure(body, owner,
                          "derived loan " + std::to_string(loan) +
                              " conflicts with active sibling loan " +
                              std::to_string(other.id),
                          block.id, instruction.id);
              rejected.errors.back().borrow = {
                  .kind = MirBorrowRejectionKind::Conflict,
                  .write = body.loans[loan - 1].access == AccessMode::Mutable,
                  .loanAccess = other.access,
                  .loan = other.id,
                  .instruction = MirInstructionKind::Borrow};
              return rejected;
            }
          }
          if (!body.loans[loan - 1].twoPhase &&
              (fieldMapped
                   ? loanPermitsPlace(body, body.loans[parent - 1], childPlace,
                                      AccessMode::Mutable, bindingLoans, active)
                   : body.loans[parent - 1].access == AccessMode::Mutable)) {
            changingLoan(parent) = MirLoanFlowState::Suspended;
          }
          changingLoan(loan) = body.loans[loan - 1].twoPhase
                                   ? MirLoanFlowState::Reserved
                                   : MirLoanFlowState::Active;
          if (body.loans[loan - 1].twoPhase) {
            const auto ancestors = reservationAncestors(body.loans[loan - 1]);
            MirLoanId child = loan;
            for (std::size_t index = 0; index < ancestors.size(); ++index) {
              const auto ancestor = ancestors[index];
              const auto expected = index == 0 ? MirLoanFlowState::Active
                                               : MirLoanFlowState::Suspended;
              if (active[ancestor - 1] != expected ||
                  std::any_of(children[ancestor - 1].begin(),
                              children[ancestor - 1].end(),
                              [&](MirLoanId sibling) {
                                return sibling != child &&
                                       active[sibling - 1] !=
                                           MirLoanFlowState::Inactive;
                              }))
                return failure(body, owner,
                               "nested reservation requires one exact "
                               "unretained receiver chain",
                               block.id, instruction.id);
              changingLoan(ancestor) = MirLoanFlowState::Reserved;
              child = ancestor;
            }
            if (!ancestors.empty()) {
              const auto outer = body.loans[ancestors.back() - 1].parent;
              if (outer != 0 &&
                  body.loans[outer - 1].access == AccessMode::Mutable) {
                if (active[outer - 1] != MirLoanFlowState::Suspended ||
                    std::any_of(children[outer - 1].begin(),
                                children[outer - 1].end(),
                                [&](MirLoanId sibling) {
                                  return sibling != ancestors.back() &&
                                         active[sibling - 1] !=
                                             MirLoanFlowState::Inactive;
                                }))
                  return failure(body, owner,
                                 "nested reservation cannot reactivate a "
                                 "parent with another live child",
                                 block.id, instruction.id);
                changingLoan(outer) = MirLoanFlowState::Active;
              }
            }
          }
          continue;
        }
        // Re-executing one producer of a parentless shared stored group
        // adds another value protected by the same conservative owner set.
        // Ordinary source-access checks above still apply on every iteration.
        // Expired copies remain expired in carried-value flow; this does not
        // reactivate their authority or allow exclusive/parented transitions.
        const bool repeatedSharedStore =
            replacedDependencies.contains(loan) &&
            producerCounts[loan - 1] == 1 &&
            (active[loan - 1] == MirLoanFlowState::Active ||
             active[loan - 1] == MirLoanFlowState::MaybeActive);
        // Storing an exclusive borrow twice would leave two of them, unless
        // the second is of a later element.
        if (repeatedSharedStore && !plainSharedDependency(loan) &&
            std::none_of(yieldedBorrows.begin(), yieldedBorrows.end(),
                         [&](const YieldedBorrow &yielded) {
                           return yielded.group == loan &&
                                  passedElement(loan,
                                                yielded.range->elementLoan,
                                                instruction.id);
                         })) {
          auto rejected = failure(body, owner,
                                  "exclusive loan " + std::to_string(loan) +
                                      " is stored while it may be live",
                                  block.id, instruction.id);
          rejected.errors.back().borrow = {.kind =
                                               MirBorrowRejectionKind::Conflict,
                                           .write = true,
                                           .loanAccess = AccessMode::Mutable,
                                           .loan = loan,
                                           .instruction = instruction.kind};
          return rejected;
        }
        if (active[loan - 1] != MirLoanFlowState::Inactive &&
            !repeatedSharedStore) {
          return failure(body, owner,
                         "loan " + std::to_string(loan) +
                             " is produced while it is already live",
                         block.id, instruction.id);
        }
        changingLoan(loan) = body.loans[loan - 1].twoPhase
                                 ? MirLoanFlowState::Reserved
                                 : MirLoanFlowState::Active;
      }
    }

    observeBorrowing({block.id, 0, false});
    if (activatedForCommit) {
      return failure(body, owner,
                     "two-phase loan " + std::to_string(*activatedForCommit) +
                         " is activated at the end of a block without its "
                         "immediate committing assignment",
                     block.id);
    }

    if (hasLoanState(isParkedLoan)) {
      const auto found =
          std::find_if(body.rangeIterations.begin(), body.rangeIterations.end(),
                       [&](const auto &range) {
                         const auto *cursor =
                             range.endpointParking
                                 ? body.findLoan(range.endpointParking->cursor)
                                 : nullptr;
                         return cursor && isParkedLoan(active[cursor->id - 1]);
                       });
      if (found == body.rangeIterations.end() ||
          block.terminator.kind != MirTerminatorKind::Invoke ||
          block.terminator.invokeInstruction != found->endpointParking->endCall)
        return failure(body, owner,
                       "parked cursor crosses a non-endpoint control-flow edge",
                       block.id);
    }

    if (const auto read = carried.unavailableExits.find(block.id);
        read != carried.unavailableExits.end() && read->second)
      for (const auto loan : *read->second) {
        // Initialization and aggregate construction retain dependencies too:
        // a return cannot erase their expiry merely by avoiding Assign.
        // Explicit return-loan transfers keep their existing authority checks.
        // Ending a callee-local capability does not expire its caller-owned
        // referent. This exception is solely for value return publication;
        // all store/ordinary read checks still require active dependencies,
        // and program verification checks every declared return supplier.
        if (block.terminator.kind == MirTerminatorKind::Return &&
            !block.terminator.returnLoan &&
            body.returnType.kind == SemanticType::Class &&
            body.findLoan(loan) &&
            mir_detail::callerOwnedSharedContents(body, *body.findLoan(loan)))
          continue;
        if (block.terminator.kind == MirTerminatorKind::Return &&
            !block.terminator.returnLoan &&
            (plainStoredDependency(loan) ||
             mirBodyDependency(body, loan, true))) {
          auto rejected =
              failure(body, owner,
                      "returned value carries unavailable dependency loan " +
                          std::to_string(loan),
                      block.id);
          rejected.errors.back().borrow = {
              .kind = MirBorrowRejectionKind::Escape, .loan = loan};
          return rejected;
        }
        if (replacedDependencies.contains(loan)) {
          auto rejected =
              failure(body, owner,
                      "stored value uses unavailable dependency loan " +
                          std::to_string(loan) + " at a block exit",
                      block.id);
          rejected.errors.back().borrow = {
              .kind = MirBorrowRejectionKind::ExpiredDependency, .loan = loan};
          return rejected;
        }
      }
    if (block.terminator.value) {
      if (auto invalid =
              checkOperand(*block.terminator.value, "a terminator")) {
        return *invalid;
      }
    }
    if (block.terminator.returnLoan) {
      if (auto invalid = requireActive(*block.terminator.returnLoan,
                                       "a return dependency")) {
        return *invalid;
      }
    }
    if (block.terminator.kind == MirTerminatorKind::Return ||
        block.terminator.kind == MirTerminatorKind::PropagateFailure ||
        block.terminator.kind == MirTerminatorKind::ContainFailure ||
        block.terminator.kind == MirTerminatorKind::Exit) {
      for (const MirLoan &loan : body.loans) {
        // A conditional field's exact external group must still be live when
        // construction succeeds, independently of whether cleanup uses it.
        // This additional rejection never grants publication authority.
        if (body.kind == MirBodyKind::Constructor &&
            block.terminator.kind == MirTerminatorKind::Return &&
            loan.kind == MirLoanKind::Stored && loan.escapes &&
            loan.storedField != 0 && !loan.conditions.empty() &&
            active[loan.id - 1] != MirLoanFlowState::Active)
          return failure(body, owner,
                         "conditional constructor field publication is not "
                         "active at normal exit",
                         block.id);
        // A successful constructor publishes every cleanup-bound field along
        // with its dependency. An inactive loan is not harmless here: it
        // would let the constructed guard outlive the resource its destructor
        // still accesses. Failure exits instead retire it after rollback.
        if (body.kind == MirBodyKind::Constructor &&
            block.terminator.kind == MirTerminatorKind::Return &&
            loan.lifecycleBound && loan.kind == MirLoanKind::Stored &&
            loan.escapes && loan.storedField != 0 &&
            active[loan.id - 1] != MirLoanFlowState::Active) {
          return failure(body, owner,
                         "cleanup-bound constructor field dependency is not "
                         "active at successful publication",
                         block.id);
        }
        if (active[loan.id - 1] == MirLoanFlowState::Inactive) {
          continue;
        }
        // A task contains its failure where the body would propagate it.
        if (block.terminator.kind == MirTerminatorKind::PropagateFailure ||
            (body.asyncResume &&
             block.terminator.kind == MirTerminatorKind::ContainFailure)) {
          return failure(body, owner,
                         "loan " + std::to_string(loan.id) +
                             " remains active at a failure exit",
                         block.id);
        }
        // A returned shell carries this exact caller-owned dependency out of
        // the body. The entry itself is not globally escaping: every other
        // return and every failure/ordinary exit must still end its lifetime.
        const MirLoan *returned =
            block.terminator.kind == MirTerminatorKind::Return &&
                    block.terminator.returnLoan
                ? body.findLoan(*block.terminator.returnLoan)
                : nullptr;
        const bool returnedRestoreWitness =
            loan.entry && returned && returned->storedDependency == loan.id &&
            mir_detail::restoredBorrowAuthority(body, *returned);
        // A by-value carrier parameter's entry names the external owners its
        // stored references reach. A returned borrow of one of those
        // referents (itself a borrowed carrier) keeps that caller-owned
        // dependency, not the parameter's own storage.
        const MirPlace *entrySource = body.findPlace(loan.source);
        const bool byValueCarrierEntry =
            loan.kind == MirLoanKind::Stored && loan.entry && !loan.escapes &&
            loan.parent == 0 && loan.storedDependency == 0 &&
            !loan.lifecycleBound && loan.producedBy == 0 &&
            loan.storedField == 0 && !loan.designatedFields.empty() &&
            loan.conditions.empty() && entrySource != nullptr &&
            entrySource->root == MirPlaceRootKind::Binding &&
            entrySource->projections.empty() &&
            entrySource->initiallyAvailable &&
            entrySource->type.kind == SemanticType::Class &&
            std::find(loan.carriers.begin(), loan.carriers.end(),
                      entrySource->binding) != loan.carriers.end();
        if ((abstractStoredEntry(body, loan) || returnedRestoreWitness ||
             byValueCarrierEntry) &&
            returned != nullptr && returned->kind == MirLoanKind::Return &&
            returned->escapes &&
            active[returned->id - 1] == MirLoanFlowState::Active &&
            returned->storedDependency == loan.id) {
          continue;
        }
        if (body.kind == MirBodyKind::Constructor &&
            block.terminator.kind == MirTerminatorKind::Return &&
            abstractStoredEntry(body, loan) &&
            std::any_of(body.loans.begin(), body.loans.end(),
                        [&](const MirLoan &published) {
                          return published.kind == MirLoanKind::Stored &&
                                 published.escapes &&
                                 published.storedField != 0 &&
                                 published.storedDependency == loan.id &&
                                 active[published.id - 1] ==
                                     MirLoanFlowState::Active;
                        }))
          continue;
        if (!loan.escapes) {
          return failure(body, owner,
                         "non-escaping loan " + std::to_string(loan.id) +
                             " remains active at a body exit",
                         block.id);
        }
        if (loan.kind != MirLoanKind::Stored &&
            (!block.terminator.returnLoan ||
             *block.terminator.returnLoan != loan.id)) {
          return failure(body, owner,
                         "escaping loan " + std::to_string(loan.id) +
                             " remains active on a return edge that does not "
                             "return it",
                         block.id);
        }
      }
    }

    SparseLoans outgoingLoans;
    for (const auto id : liveLoanIds())
      outgoingLoans.emplace_back(id, active[id - 1]);
    const auto outgoing = snapshot(std::move(outgoingLoans));
    const auto validJoin = [&](MirLoanId loan, MirLoanFlowState before,
                               MirLoanFlowState incoming) {
      const bool sharedStore = replacedDependencies.contains(loan) ||
                               conditionalViewDependencies.contains(loan);
      return before == incoming ||
             ((conditionalDependencies.contains(loan) || sharedStore) &&
              !isParkedLoan(before) && !isParkedLoan(incoming) &&
              !loanFlowContains(before, MirLoanFlowState::Reserved) &&
              !loanFlowContains(incoming, MirLoanFlowState::Reserved) &&
              (!sharedStore ||
               (!loanFlowContains(before, MirLoanFlowState::Suspended) &&
                !loanFlowContains(incoming, MirLoanFlowState::Suspended))));
    };
    for (const MirBlockId successor : successors(block.terminator)) {
      auto successorPublications = published;
      if (block.terminator.kind == MirTerminatorKind::Invoke &&
          successor == block.terminator.elseTarget)
        if (const auto found =
                publications.find(block.terminator.invokeInstruction);
            found != publications.end())
          for (const MirLoanId loan : found->second)
            successorPublications.erase(loan);
      auto &knownPublications = publishedEntries[successor - 1];
      const auto beforePublications = knownPublications.size();
      knownPublications.insert(successorPublications.begin(),
                               successorPublications.end());
      const bool publicationChanged =
          knownPublications.size() != beforePublications;
      auto &entry = blockEntries[successor - 1];
      if (!entry) {
        entry = outgoing;
        pending.push(successor);
        continue;
      }
      if (*entry == outgoing) {
        if (publicationChanged)
          pending.push(successor);
        continue;
      }
      if (std::holds_alternative<MirLoanState>(*entry) ||
          std::holds_alternative<MirLoanState>(outgoing)) {
        MirLoanState joined(body.loans.size(), MirLoanFlowState::Inactive);
        if (const auto *dense = std::get_if<MirLoanState>(&*entry))
          joined = *dense;
        else
          for (const auto &[id, state] : std::get<SparseLoans>(*entry))
            joined[id - 1] = state;
        bool changed = false;
        for (std::size_t i = 0; i < active.size(); ++i) {
          const auto before = joined[i];
          const auto incoming = active[i];
          if (before == incoming)
            continue;
          if (!validJoin(i + 1, before, incoming))
            return failure(
                body, owner,
                "loan " + std::to_string(i + 1) +
                    " has inconsistent active/suspended state at CFG join",
                successor);
          joined[i] = static_cast<MirLoanFlowState>(
              static_cast<unsigned>(before) | static_cast<unsigned>(incoming));
          changed = changed || joined[i] != before;
        }
        if (changed || publicationChanged) {
          entry = std::move(joined);
          pending.push(successor);
        }
        continue;
      }
      const auto &previousLoans = std::get<SparseLoans>(*entry);
      const auto &nextLoans = std::get<SparseLoans>(outgoing);
      SparseLoans joined;
      auto left = previousLoans.begin();
      auto right = nextLoans.begin();
      while (left != previousLoans.end() || right != nextLoans.end()) {
        const MirLoanId loan = left == previousLoans.end() ? right->first
                               : right == nextLoans.end()
                                   ? left->first
                                   : std::min(left->first, right->first);
        const auto before = left != previousLoans.end() && left->first == loan
                                ? (left++)->second
                                : MirLoanFlowState::Inactive;
        const auto incoming = right != nextLoans.end() && right->first == loan
                                  ? (right++)->second
                                  : MirLoanFlowState::Inactive;
        if (!validJoin(loan, before, incoming)) {
          return failure(
              body, owner,
              "loan " + std::to_string(loan) +
                  " has inconsistent active/suspended state at CFG join",
              successor);
        }
        joined.emplace_back(loan, static_cast<MirLoanFlowState>(
                                      static_cast<unsigned>(before) |
                                      static_cast<unsigned>(incoming)));
      }
      if (joined != previousLoans || publicationChanged) {
        entry = snapshot(std::move(joined));
        pending.push(successor);
      }
    }
  }
  return {};
}

[[nodiscard]] MirVerificationResult
verifyMirLoanFlow(const MirBody &body, std::size_t owner,
                  std::span<const MirPersistentStorageAccess> hidden = {},
                  std::vector<MirPersistentStorageAccess> *direct = nullptr,
                  const MirPersistentStorageEffectQuery *query = nullptr,
                  std::span<const SymbolId> persistent = {},
                  MirPlaceObservationSink *observations = nullptr,
                  const MirProgram *program = nullptr,
                  MirCarrierAnalysis *analysis = nullptr,
                  mir_detail::VerificationSession *reuse = nullptr,
                  std::string_view structuralKey = {}) {
  const mir_detail::MirBodyReadScope readScope(body);
  // Always reconstruct what each value carries from actual stores and the
  // current callees. The lowering inventory alone cannot establish lifetime.
  const auto carried =
      analysis ? analysis->flow(body) : deriveMirCarrierFlow(body, program);
  std::string loanKey;
  if (reuse && !structuralKey.empty() && hidden.empty() && !direct && !query &&
      persistent.empty() && !observations) {
    loanKey = mir_detail::functionLoanVerificationKey(
        structuralKey, carried, reuse->identitiesFor(body));
    if (!loanKey.empty() && reuse->reuseVerifiedFunction(loanKey))
      return {};
  }
  auto result = verifyMirLoanState(body, owner, carried, hidden, direct, query,
                                   persistent, observations, program);
  if (!loanKey.empty() && result.valid())
    reuse->rememberVerifiedFunction(std::move(loanKey));
  return result;
}

void advanceLifecycleState(MirLifecycleState &state,
                           const MirLifecycleEvent &event) {
  switch (event.kind) {
  case MirLifecycleEventKind::Initialize:
    state.set(event.target - 1, OwnershipStateSet::Available);
    break;
  case MirLifecycleEventKind::Move:
    state.set(event.source - 1, OwnershipStateSet::Moved);
    state.set(event.target - 1, OwnershipStateSet::Available);
    break;
  case MirLifecycleEventKind::Reparent:
    state.set(event.source - 1, OwnershipStateSet::Uninitialized);
    state.set(event.target - 1, OwnershipStateSet::Available);
    break;
  case MirLifecycleEventKind::Replace:
    state.set(event.source - 1, OwnershipStateSet::Moved);
    if (event.target != 0)
      state.set(event.target - 1, OwnershipStateSet::Available);
    break;
  case MirLifecycleEventKind::TransferOut:
  case MirLifecycleEventKind::Drop:
    state.set(event.source - 1, OwnershipStateSet::Uninitialized);
    break;
  }
}

[[nodiscard]] MirVerificationResult
verifyMirLifecycleFlow(const MirBody &body, std::size_t owner,
                       MirPlaceObservationSink *observations = nullptr) {
  if (body.dropObligations.empty()) {
    return {};
  }

  std::unordered_map<MirLoanId, std::vector<MirDropObligationId>> carrierDrops;
  std::unordered_set<MirDropObligationId> receiverCarrierDrops;
  std::unordered_map<MirLoanId, MirCallInputRole> callInputRoles;
  std::unordered_map<MirPlaceId, std::vector<const MirDropObligation *>>
      valueDropsByPlace;
  for (const auto &drop : body.dropObligations)
    if (drop.kind == MirDropObligationKind::Value)
      valueDropsByPlace[drop.place].push_back(&drop);
  std::unordered_map<MirInstructionId, MirDropObligationId> temporaryInputDrops;
  for (const MirBlock &block : body.blocks)
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.kind == MirInstructionKind::CallInput &&
          instruction.loan && instruction.callInputRole)
        callInputRoles.emplace(*instruction.loan, *instruction.callInputRole);
      if (instruction.kind != MirInstructionKind::CallInput ||
          (instruction.callInputKind != HirCallInputKind::ReadTemporaryBorrow &&
           instruction.callInputKind !=
               HirCallInputKind::MutableTemporaryBorrow))
        continue;
      const auto place = instruction.operands.size() == 1
                             ? instruction.operands.front().place
                             : 0;
      const auto found = valueDropsByPlace.find(place);
      const MirDropObligation *exact = nullptr;
      if (found != valueDropsByPlace.end())
        for (const auto *drop : found->second)
          if (drop->value == instruction.hirValue) {
            if (exact)
              return failure(body, owner,
                             "temporary input has ambiguous owner obligations",
                             block.id, instruction.id);
            exact = drop;
          }
      if (!exact)
        return failure(body, owner,
                       "temporary input lacks its exact owner obligation",
                       block.id, instruction.id);
      temporaryInputDrops.emplace(instruction.id, exact->id);
    }
  for (const MirDropObligation &drop : body.dropObligations) {
    const MirPlace *place = body.findPlace(drop.place);
    const auto carrier = place == nullptr
                             ? MirTemporaryCarrierDependency{}
                             : findMirTemporaryCarrierDependency(body, *place);
    if (!carrier || carrier.drop->id != drop.id)
      continue;
    bool borrowed = false;
    bool receiver = false;
    for (const MirLoan &loan : body.loans) {
      if ((loan.kind != MirLoanKind::CallArgument &&
           loan.kind != MirLoanKind::CallResult) ||
          loan.source != place->id || loan.storedDependency != carrier.loan->id)
        continue;
      borrowed = true;
      const auto role = callInputRoles.find(loan.id);
      receiver |= loan.kind == MirLoanKind::CallResult ||
                  role == callInputRoles.end() ||
                  role->second != MirCallInputRole::Argument;
    }
    // A returned/stored carrier may publish its dependency before the later
    // ownership transfer. An ephemeral receiver or a result borrowing its
    // physical storage keeps this exact shell until its value cleanup. A
    // shell borrowed only for one call's argument (prefix `?`'s test) may be
    // consumed after that loan ends, as loan flow requires of every move; its
    // complete stored dependency still outlives the obligation.
    if (!borrowed)
      continue;
    if (receiver)
      receiverCarrierDrops.insert(drop.id);
    for (const MirLoan &loan : body.loans) {
      if (mirLoanRetainsDependency(body, carrier.loan->id, loan.id))
        carrierDrops[loan.id].push_back(drop.id);
    }
  }

  // Drop obligations by the full expression that retires them, in order.
  std::unordered_map<HirFullExpressionId,
                     std::vector<const MirDropObligation *>>
      fullExpressionObligations;
  for (const MirDropObligation &obligation : body.dropObligations) {
    fullExpressionObligations[obligation.fullExpression].push_back(&obligation);
  }

  MirLifecycleState initial(body.dropObligations.size(),
                            OwnershipStateSet::Uninitialized);
  for (const MirDropObligation &obligation : body.dropObligations) {
    if (obligation.initiallyActive) {
      initial.set(obligation.id - 1, OwnershipStateSet::Available);
    }
  }
  std::vector<std::optional<MirLifecycleState>> entries(body.blocks.size());
  entries[body.entry - 1] = initial;
  // Structural publication owns cleanup flags and retirement. Only an
  // ambiguous consuming source may additionally ask the exact feasible-path
  // proof below; it cannot relax initialization, cleanup or loan endpoints.
  std::function<bool(MirBlockId, MirInstructionId, std::size_t,
                     MirDropObligationId)>
      availableOnFeasiblePath;
  const auto applyInstructions =
      [&](const MirBlock &block, MirLifecycleState &state,
          bool validate) -> std::optional<MirVerificationResult> {
    if (validate && observations)
      observations->lifecycle({block.id, 0, false, true}, state, true);
    std::size_t lifecycleIndex = 0;
    const auto require = [&](MirDropObligationId obligation,
                             OwnershipState required, const char *operation,
                             MirInstructionId instruction)
        -> std::optional<MirVerificationResult> {
      if (validate && !state[obligation - 1].definitely(required)) {
        if (required == OwnershipState::Available &&
            state[obligation - 1].contains(OwnershipState::Available) &&
            availableOnFeasiblePath &&
            availableOnFeasiblePath(block.id, instruction, lifecycleIndex,
                                    obligation))
          return std::nullopt;
        return failure(body, owner,
                       std::string(operation) + " requires obligation " +
                           std::to_string(obligation) +
                           " in a definite state (actual " +
                           std::to_string(state[obligation - 1].bits) + ")",
                       block.id, instruction);
      }
      return std::nullopt;
    };

    for (const MirInstruction &instruction : block.instructions) {
      if (validate && observations)
        observations->lifecycle({block.id, instruction.id, false}, state);
      lifecycleIndex = 0;
      if (validate) {
        const auto borrowed = temporaryInputDrops.find(instruction.id);
        if (borrowed != temporaryInputDrops.end() &&
            !state[borrowed->second - 1].definitely(OwnershipState::Available))
          return failure(body, owner,
                         "temporary borrow requires its exact owner to be live "
                         "on every incoming path",
                         block.id, instruction.id);
      }
      if (validate && instruction.kind == MirInstructionKind::EndBorrow &&
          instruction.loan) {
        const auto *loan = body.findLoan(*instruction.loan);
        if (body.kind == MirBodyKind::Constructor && loan != nullptr &&
            loan->kind == MirLoanKind::Stored && loan->escapes &&
            loan->storedField != 0) {
          for (const auto &drop : body.dropObligations) {
            if (drop.kind == MirDropObligationKind::ConstructionRollback) {
              if (auto invalid = require(
                      drop.id, OwnershipState::Uninitialized,
                      "constructor dependency retirement after rollback",
                      instruction.id))
                return *invalid;
            }
          }
        }
        const auto found = carrierDrops.find(*instruction.loan);
        if (found != carrierDrops.end()) {
          for (const auto drop : found->second) {
            if (auto invalid = require(
                    drop, OwnershipState::Uninitialized,
                    "temporary carrier dependency retirement", instruction.id))
              return *invalid;
          }
        }
      }
      for (const MirLifecycleEvent &event : instruction.lifecycle) {
        if (validate && receiverCarrierDrops.contains(event.source) &&
            event.kind != MirLifecycleEventKind::Drop) {
          return failure(body, owner,
                         "ephemeral receiver carrier must retain its exact "
                         "value obligation until cleanup",
                         block.id, instruction.id);
        }
        switch (event.kind) {
        case MirLifecycleEventKind::Initialize:
          if (auto invalid =
                  require(event.target, OwnershipState::Uninitialized,
                          "initialization", instruction.id)) {
            return *invalid;
          }
          break;
        case MirLifecycleEventKind::Move:
          if (auto invalid = require(event.source, OwnershipState::Available,
                                     "move", instruction.id)) {
            return *invalid;
          }
          if (auto invalid =
                  require(event.target, OwnershipState::Uninitialized,
                          "move destination", instruction.id)) {
            return *invalid;
          }
          break;
        case MirLifecycleEventKind::Reparent:
          if (auto invalid = require(event.source, OwnershipState::Available,
                                     "reparent", instruction.id)) {
            return *invalid;
          }
          if (auto invalid =
                  require(event.target, OwnershipState::Uninitialized,
                          "reparent destination", instruction.id)) {
            return *invalid;
          }
          break;
        case MirLifecycleEventKind::Replace:
          if (auto invalid = require(event.source, OwnershipState::Available,
                                     "replacement source", instruction.id)) {
            return *invalid;
          }
          if (validate && event.target != 0 &&
              state[event.target - 1].contains(OwnershipState::Uninitialized)) {
            return failure(body, owner,
                           "replacement targets an inactive obligation",
                           block.id, instruction.id);
          }
          break;
        case MirLifecycleEventKind::TransferOut:
          if (auto invalid = require(event.source, OwnershipState::Available,
                                     "transfer", instruction.id)) {
            return *invalid;
          }
          break;
        case MirLifecycleEventKind::Drop: {
          const OwnershipStateSet before = state[event.source - 1];
          if (validate && before.definitely(OwnershipState::Uninitialized)) {
            return failure(body, owner, "drop targets an inactive obligation",
                           block.id, instruction.id);
          }
          const bool requiresConditional =
              before.contains(OwnershipState::Uninitialized);
          if (validate && event.conditional != requiresConditional) {
            return failure(body, owner,
                           "drop conditionality disagrees with path state",
                           block.id, instruction.id);
          }
          break;
        }
        }
        advanceLifecycleState(state, event);
        ++lifecycleIndex;
      }
      if (validate && observations)
        observations->lifecycle({block.id, instruction.id, true}, state,
                                !instruction.lifecycle.empty());
      if (const auto retired = validate && instruction.fullExpressionEnd != 0
                                   ? fullExpressionObligations.find(
                                         instruction.fullExpressionEnd)
                                   : fullExpressionObligations.end();
          retired != fullExpressionObligations.end()) {
        for (const MirDropObligation *obligation : retired->second) {
          if (!state[obligation->id - 1].definitely(
                  OwnershipState::Uninitialized)) {
            return failure(
                body, owner,
                "full-expression boundary retains active drop obligation " +
                    std::to_string(obligation->id),
                block.id, instruction.id);
          }
        }
      }
      if (validate && instruction.cleanupBoundaryEnd != 0) {
        const MirCleanupBoundary &boundary =
            body.cleanupBoundaries[instruction.cleanupBoundaryEnd - 1];
        for (const MirDropObligationId obligation : boundary.obligations) {
          if (!state[obligation - 1].definitely(
                  OwnershipState::Uninitialized)) {
            return failure(
                body, owner,
                "lexical cleanup boundary retains active drop obligation " +
                    std::to_string(obligation),
                block.id, instruction.id);
          }
        }
      }
    }
    if (validate && observations)
      observations->lifecycle({block.id, 0, false}, state);
    return std::nullopt;
  };

  const auto applyInvokeSuccess =
      [&](const MirBlock &block, MirLifecycleState &state,
          bool validate) -> std::optional<MirVerificationResult> {
    for (const MirLifecycleEvent &event : block.terminator.successLifecycle) {
      if (validate && (event.kind != MirLifecycleEventKind::Initialize ||
                       event.target == 0 || event.target > state.size() ||
                       !state[event.target - 1].definitely(
                           OwnershipState::Uninitialized))) {
        return failure(body, owner,
                       "invoke success initialization requires an exact "
                       "uninitialized obligation",
                       block.id, block.terminator.invokeInstruction);
      }
      if (event.target != 0 && event.target <= state.size()) {
        state.set(event.target - 1, OwnershipStateSet::Available);
      }
    }
    return std::nullopt;
  };

  // First converge every block entry. Validating while the worklist is still
  // incomplete is order-dependent: a conditional drop may initially see only
  // the inactive predecessor and reject before the active predecessor joins.
  using LifecycleEntries = std::vector<std::optional<MirLifecycleState>>;
  const auto converge = [&](LifecycleEntries &states, bool feasible) {
    std::queue<MirBlockId> pending;
    pending.push(body.entry);
    while (!pending.empty()) {
      const MirBlockId blockId = pending.front();
      pending.pop();
      const MirBlock &block = body.blocks[blockId - 1];
      MirLifecycleState state = *states[blockId - 1];
      (void)applyInstructions(block, state, false);

      const auto outgoingBlocks =
          feasible ? ownershipSuccessors(body, block.terminator)
                   : successors(block.terminator);
      for (const MirBlockId successor : outgoingBlocks) {
        MirLifecycleState outgoing = state;
        if (block.terminator.kind == MirTerminatorKind::Invoke &&
            successor == block.terminator.target) {
          (void)applyInvokeSuccess(block, outgoing, false);
        }
        std::optional<MirLifecycleState> &entry = states[successor - 1];
        if (!entry) {
          entry = std::move(outgoing);
          pending.push(successor);
        } else if (entry->join(outgoing, std::bit_or<>{})) {
          pending.push(successor);
        }
      }
    }
  };
  converge(entries, false);

  // Cleanup publication is structural: a conditional temporary still needs
  // its guarded drop even when a literal makes that drop a runtime no-op.
  // Keep those checks unchanged. Lazily refine only consuming-source
  // availability, sharing the ownership verifier's exact literal proof and
  // the very same obligation transfer/join rules above. Unknown conditions
  // retain both successors; no semantic flag or backend assumption is used.
  std::optional<LifecycleEntries> feasibleEntries;
  struct FeasibleCursor {
    MirBlockId block = 0;
    std::size_t instruction = 0;
    std::size_t event = 0;
    MirLifecycleState state;
  } cursor;
  const auto feasibleAvailable = [&](MirBlockId blockId,
                                     MirInstructionId instructionId,
                                     std::size_t eventIndex,
                                     MirDropObligationId obligation) {
    if (!feasibleEntries) {
      feasibleEntries.emplace(body.blocks.size());
      (*feasibleEntries)[body.entry - 1] = initial;
      converge(*feasibleEntries, true);
    }
    const auto &entry = (*feasibleEntries)[blockId - 1];
    if (!entry)
      return false; // Dead/unclassified blocks retain structural validation.
    if (cursor.block != blockId)
      cursor = {.block = blockId, .state = *entry};
    const auto &instructions = body.blocks[blockId - 1].instructions;
    // Queries follow validation order. Replaying each prefix incrementally
    // avoids quadratic rescanning when a block consumes many distinct owners.
    while (cursor.instruction < instructions.size()) {
      const auto &instruction = instructions[cursor.instruction];
      const bool target = instruction.id == instructionId;
      const std::size_t limit =
          target ? eventIndex : instruction.lifecycle.size();
      if (limit > instruction.lifecycle.size() || cursor.event > limit)
        return false;
      while (cursor.event < limit)
        advanceLifecycleState(cursor.state,
                              instruction.lifecycle[cursor.event++]);
      if (target)
        return cursor.state[obligation - 1].definitely(
            OwnershipState::Available);
      ++cursor.instruction;
      cursor.event = 0;
    }
    return false;
  };
  // Keep the callback non-owning: ordinary bodies must not allocate a closure
  // or build a second dataflow merely because this optional proof is available.
  availableOnFeasiblePath = std::cref(feasibleAvailable);

  // Then validate each reachable block against its final joined entry state.
  for (const MirBlock &block : body.blocks) {
    if (!entries[block.id - 1]) {
      continue;
    }
    MirLifecycleState state = *entries[block.id - 1];
    for (const auto &range : body.rangeIterations) {
      if (!range.materializesElementValue ||
          (block.id != range.conditionEntryBlock &&
           block.id != range.conditionBlock &&
           block.id != range.incrementBlock && block.id != range.cleanupBlock &&
           block.id != range.exitBlock))
        continue;
      for (const auto drop : {range.elementOwnerDrop, range.elementSourceDrop})
        if (drop > state.size())
          return failure(body, owner,
                         "materialized iteration value has an invalid "
                         "owned lifetime identity",
                         block.id);
        else if (drop != 0 &&
                 !state[drop - 1].definitely(OwnershipState::Uninitialized))
          return failure(body, owner,
                         "materialized iteration value retains an owned "
                         "lifetime across a range boundary",
                         block.id);
    }
    if (auto invalid = applyInstructions(block, state, true)) {
      return *invalid;
    }

    if (block.terminator.kind == MirTerminatorKind::Return ||
        block.terminator.kind == MirTerminatorKind::PropagateFailure ||
        block.terminator.kind == MirTerminatorKind::ContainFailure ||
        block.terminator.kind == MirTerminatorKind::Exit) {
      for (std::size_t index = 0; index < state.size(); ++index)
        if (!state[index].definitely(OwnershipState::Uninitialized))
          return failure(body, owner,
                         "body exit retains active drop obligation " +
                             std::to_string(index + 1),
                         block.id);
    }

    if (block.terminator.kind == MirTerminatorKind::Invoke) {
      MirLifecycleState success = state;
      if (auto invalid = applyInvokeSuccess(block, success, true)) {
        return *invalid;
      }
    }
  }
  return {};
}

} // namespace

bool mir_detail::loanProtectsPlace(
    const MirBody &body, MirLoanId loanId, MirPlaceId placeId,
    const std::unordered_map<HirBindingId, std::vector<MirLoanId>> &bindings) {
  const MirLoan *loan = body.findLoan(loanId);
  if (loan == nullptr)
    return false;
  const MirLoanState inactive(body.loans.size(), MirLoanFlowState::Inactive);
  const MirCanonicalPlace child =
      canonicalPlace(body, placeId, bindings, inactive);
  if (child.ambiguous)
    return false;
  const auto contains = [&](MirPlaceId source) {
    if (source == 0)
      return false;
    const MirCanonicalPlace parent =
        canonicalPlace(body, source, bindings, inactive);
    if (!canonicalPlaceContains(parent, child))
      return false;
    return loan->kind != MirLoanKind::Stored ||
           std::any_of(
               child.projections.begin() +
                   static_cast<std::ptrdiff_t>(parent.projections.size()),
               child.projections.end(),
               [](const MirPlaceProjection &projection) {
                 return projection.kind == MirProjectionKind::Dereference;
               });
  };
  return contains(loan->source) ||
         std::any_of(loan->additionalDependencies.begin(),
                     loan->additionalDependencies.end(),
                     [&](const auto &dependency) {
                       return contains(dependency.source);
                     });
}

MirVerificationResult verifyMirPersistentStorageLoanFlow(
    const MirBody &body, std::size_t owner,
    std::span<const MirPersistentStorageAccess> hidden,
    std::vector<MirPersistentStorageAccess> *direct,
    const MirPersistentStorageEffectQuery *query,
    std::span<const SymbolId> persistent, const MirProgram *program,
    MirCarrierAnalysis *analysis) {
  return verifyMirLoanFlow(
      body, owner, hidden, direct, query, persistent, nullptr, program,
      analysis && program == &analysis->program() ? analysis : nullptr);
}

bool mirCanonicalPlaceContains(const MirBody &body, MirPlaceId parent,
                               MirPlaceId child) {
  std::unordered_map<HirBindingId, std::vector<MirLoanId>> bindingLoans;
  for (const MirLoan &loan : body.loans)
    for (const HirBindingId carrier : loan.carriers)
      bindingLoans[carrier].push_back(loan.id);
  const MirLoanState inactive(body.loans.size(), MirLoanFlowState::Inactive);
  return canonicalPlaceContains(
      canonicalPlace(body, parent, bindingLoans, inactive),
      canonicalPlace(body, child, bindingLoans, inactive));
}

void rebuildMirReachability(MirBody &body) {
  const std::vector<bool> reachable = reachableBlocks(body);
  for (std::size_t index = 0; index < body.blocks.size(); ++index) {
    body.blocks[index].reachable = reachable[index];
  }
}

bool rebuildMirValueUses(MirBody &body) {
  std::vector<std::vector<MirValueUse>> uses;
  const bool valid = collectMirValueUses(body, uses);
  body.valueUses = std::move(uses);
  return valid;
}

bool collectMirValueUses(const MirBody &body,
                         std::vector<std::vector<MirValueUse>> &uses) {
  uses.assign(body.values.size(), {});
  bool valid = true;
  const auto addUse = [&](MirValueUse use) {
    if (use.value == 0 || use.value > uses.size()) {
      valid = false;
      return;
    }
    uses[use.value - 1].push_back(std::move(use));
  };

  for (const MirPlace &place : body.places) {
    if (place.root == MirPlaceRootKind::Value) {
      addUse({.value = place.value,
              .kind = MirValueUseKind::PlaceRoot,
              .place = place.id});
    }
    for (const MirPlaceProjection &projection : place.projections) {
      if (projection.kind == MirProjectionKind::Index ||
          projection.kind == MirProjectionKind::RawIndex) {
        if (projection.index == 0) {
          continue;
        }
        addUse({.value = projection.index,
                .kind = MirValueUseKind::PlaceIndex,
                .place = place.id});
      }
    }
  }

  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.tombstone) {
        continue;
      }
      if (instruction.receiver &&
          instruction.receiver->kind == MirOperandKind::Value) {
        addUse({.value = instruction.receiver->value,
                .kind = MirValueUseKind::InstructionReceiver,
                .block = block.id,
                .instruction = instruction.id});
      }
      for (std::size_t index = 0; index < instruction.operands.size();
           ++index) {
        if (instruction.operands[index].kind == MirOperandKind::Value) {
          addUse({.value = instruction.operands[index].value,
                  .kind = MirValueUseKind::InstructionOperand,
                  .block = block.id,
                  .instruction = instruction.id,
                  .operandIndex = index});
        }
      }
    }
    if (block.terminator.value &&
        block.terminator.value->kind == MirOperandKind::Value) {
      addUse({.value = block.terminator.value->value,
              .kind = MirValueUseKind::Terminator,
              .block = block.id});
    }
    const auto addEdgeUses = [&](MirBlockId target, std::size_t edgeIndex,
                                 const std::vector<MirOperand> &arguments) {
      for (std::size_t index = 0; index < arguments.size(); ++index) {
        if (arguments[index].kind != MirOperandKind::Value) {
          continue;
        }
        addUse({.value = arguments[index].value,
                .kind = MirValueUseKind::EdgeArgument,
                .block = block.id,
                .edgeTarget = target,
                .edgeIndex = edgeIndex,
                .operandIndex = index});
      }
    };
    addEdgeUses(block.terminator.target, 0, block.terminator.targetArguments);
    addEdgeUses(block.terminator.elseTarget, 1, block.terminator.elseArguments);
    for (std::size_t index = 0; index < block.terminator.switchTargets.size();
         ++index) {
      const MirSwitchTarget &target = block.terminator.switchTargets[index];
      addEdgeUses(target.target, index + 2, target.arguments);
    }
  }
  return valid;
}

std::vector<MirSourceValueEvent>
mir_detail::deriveMirSourceValueEvents(const MirBody &body) {
  std::vector<MirSourceValueEvent> events;
  if (!body.sourceDebug.tables || !body.loans.empty())
    return events;
  std::unordered_map<MirPlaceId, SourceLocalId> locals;
  std::unordered_map<HirBindingId, unsigned> bindings;
  for (const auto &place : body.places)
    if (place.binding)
      ++bindings[place.binding];
  for (const auto &local : body.sourceDebug.tables->locals) {
    const auto *place = body.findPlace(local.place);
    // Scalar availability covers more types than the current recoverable
    // debug-value profile. Do not widen value-event publication with it.
    if (local.policy == MirSourceLocalPolicy::ExistingPlace && place &&
        tracksScalarInitialization(*place) &&
        isIntegralInitializationType(place->type) &&
        bindings[place->binding] == 1)
      locals.emplace(place->id, local.declaration.id);
  }
  std::unordered_set<SourceLocalId> excluded;
  std::unordered_set<SymbolId> movedRoots;
  const auto exclude = [&](MirPlaceId place) {
    if (const auto it = locals.find(place); it != locals.end())
      excluded.insert(it->second);
  };
  for (const auto &drop : body.dropObligations)
    exclude(drop.place);
  for (const auto &block : body.blocks) {
    for (const auto &instruction : block.instructions) {
      if (instruction.tombstone)
        continue;
      if (instruction.receiver)
        exclude(instruction.receiver->place);
      if (instruction.successResultDestination)
        exclude(*instruction.successResultDestination);
      if (instruction.ownership &&
          (instruction.ownership->kind == OwnershipEventKind::Move ||
           instruction.ownership->kind == OwnershipEventKind::ConsumeReceiver))
        movedRoots.insert(instruction.ownership->place.root);
      const bool load =
          instruction.kind == MirInstructionKind::Load &&
          instruction.operands.size() == 1 && instruction.result &&
          instruction.operands.front().kind == MirOperandKind::Copy;
      for (const auto &operand : instruction.operands)
        if (!load)
          exclude(operand.place);
      if (instruction.destination) {
        const auto found = locals.find(*instruction.destination);
        if (found != locals.end()) {
          if ((instruction.kind != MirInstructionKind::Initialize &&
               !(instruction.kind == MirInstructionKind::Assign &&
                 instruction.operation == MirOperation::Assign)) ||
              instruction.operands.size() != 1 ||
              instruction.operands.front().kind != MirOperandKind::Value) {
            excluded.insert(found->second);
          } else {
            events.push_back({found->second,
                              {block.id, instruction.id, true},
                              instruction.operands.front().value});
          }
        }
      }
      if (load)
        if (const auto found = locals.find(instruction.operands.front().place);
            found != locals.end())
          events.push_back({found->second,
                            {block.id, instruction.id, true},
                            *instruction.result});
    }
    if (block.terminator.value)
      exclude(block.terminator.value->place);
    for (const auto &operand : block.terminator.targetArguments)
      exclude(operand.place);
    for (const auto &operand : block.terminator.elseArguments)
      exclude(operand.place);
    for (const auto &target : block.terminator.switchTargets)
      for (const auto &operand : target.arguments)
        exclude(operand.place);
  }
  for (const auto &[place, local] : locals)
    if (const auto &key = body.findPlace(place)->key;
        key && movedRoots.contains(key->root))
      excluded.insert(local);
  std::erase_if(events, [&](const auto &event) {
    return excluded.contains(event.local);
  });
  return events;
}

mir_detail::MirDebugRepairUndo
mir_detail::repairMirSourceDebug(const MirBody &before, MirBody &candidate,
                                 const MirDebugEditEffect &effect) {
  MirDebugRepairUndo undo;
  if (!before.sourceDebug.tables || !candidate.sourceDebug.tables)
    return undo;
  auto &tables = *candidate.sourceDebug.tables;
  const auto removed = [&](const MirSourceLocalEnd &end) {
    return std::find(effect.removedBlocks.begin(), effect.removedBlocks.end(),
                     end.point.block) != effect.removedBlocks.end() ||
           (end.point.instruction &&
            std::find(effect.removedInstructions.begin(),
                      effect.removedInstructions.end(),
                      end.point.instruction) !=
                effect.removedInstructions.end());
  };
  std::unordered_set<SourceLocalId> affected;
  for (std::size_t i = 0; i < tables.localEnds.size(); ++i)
    if (removed(tables.localEnds[i])) {
      affected.insert(tables.localEnds[i].local);
      undo.ends.emplace_back(i, tables.localEnds[i]);
    }
  const auto *promoted = before.findPlace(effect.promotedPlace);
  std::unordered_set<SourceLocalId> invalidValues = affected;
  for (const auto &event : tables.valueEvents) {
    const auto *value = before.findValue(event.value);
    const auto &local = tables.locals[event.local - 1];
    const auto *place = before.findPlace(local.place);
    const bool promotion =
        promoted && place && sameScalarInitializationStorage(*promoted, *place);
    if ((!promotion && removed({event.local, event.point})) || !value ||
        std::find(effect.removedInstructions.begin(),
                  effect.removedInstructions.end(),
                  value->definition) != effect.removedInstructions.end())
      invalidValues.insert(event.local);
  }
  for (std::size_t i = 0; i < tables.valueEvents.size(); ++i)
    if (invalidValues.contains(tables.valueEvents[i].local))
      undo.valueEvents.emplace_back(i, tables.valueEvents[i]);
  std::erase_if(tables.valueEvents, [&](const auto &event) {
    return invalidValues.contains(event.local);
  });
  for (std::size_t i = 0; i < tables.locals.size(); ++i) {
    auto &local = tables.locals[i];
    const auto *place = before.findPlace(local.place);
    if (local.policy == MirSourceLocalPolicy::ExistingPlace &&
        (affected.contains(local.declaration.id) ||
         (promoted && place &&
          sameScalarInitializationStorage(*promoted, *place)))) {
      undo.locals.push_back({i, local.place, local.policy});
      local.place = 0;
      local.policy = MirSourceLocalPolicy::OptimizedOut;
    }
  }
  std::erase_if(tables.localEnds, removed);
  return undo;
}

void mir_detail::MirDebugRepairUndo::restore(MirBody &body) const {
  if (!body.sourceDebug.tables)
    return;
  auto &tables = *body.sourceDebug.tables;
  for (const auto &local : locals) {
    tables.locals[local.index].place = local.place;
    tables.locals[local.index].policy = local.policy;
  }
  for (const auto &[index, end] : ends)
    tables.localEnds.insert(
        tables.localEnds.begin() + static_cast<std::ptrdiff_t>(index), end);
  for (const auto &[index, event] : valueEvents)
    tables.valueEvents.insert(
        tables.valueEvents.begin() + static_cast<std::ptrdiff_t>(index), event);
}

std::optional<MirScalarPromotionRewrite>
rewriteMirScalarPlace(MirBody &body, MirPlaceId placeId) {
  if (!verifyMirBody(body).valid()) {
    return std::nullopt;
  }
  const MirPlace *sourcePlace = body.findPlace(placeId);
  if (sourcePlace == nullptr ||
      mirRangePublishedElementOwner(body, placeId) != nullptr ||
      sourcePlace->root != MirPlaceRootKind::Binding ||
      sourcePlace->binding == 0 || !sourcePlace->projections.empty() ||
      sourcePlace->access != AccessMode::Mutable ||
      sourcePlace->initiallyAvailable ||
      !isMirBlockParameterType(sourcePlace->type) ||
      sourcePlace->traits.drop != DropKind::Trivial ||
      sourcePlace->traits.containsBorrowedState ||
      !body.failureRecords.empty() || !body.cleanupBoundaries.empty() ||
      std::any_of(
          body.loans.begin(), body.loans.end(),
          [&](const MirLoan &loan) { return loan.protectsSource(placeId); }) ||
      std::any_of(body.dropObligations.begin(), body.dropObligations.end(),
                  [&](const MirDropObligation &drop) {
                    return drop.place == placeId;
                  })) {
    return std::nullopt;
  }
  const MirPlace place = *sourcePlace;
  const auto sameStorage = [&](const MirPlace &other) {
    if (other.id == place.id) {
      return false;
    }
    if (place.key && other.key) {
      return *place.key == *other.key;
    }
    return other.root == MirPlaceRootKind::Binding &&
           other.binding == place.binding;
  };
  if (std::any_of(body.places.begin(), body.places.end(), sameStorage)) {
    return std::nullopt;
  }

  std::vector<MirInstructionId> writes;
  std::vector<MirInstructionId> loads;
  const MirInstruction *provenanceLoad = nullptr;
  for (const MirBlock &block : body.blocks) {
    if (!block.reachable || block.failureParameter != 0 ||
        block.activeFailure != 0 ||
        block.terminator.kind == MirTerminatorKind::Invoke ||
        (block.terminator.value && block.terminator.value->place == placeId)) {
      return std::nullopt;
    }
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.tombstone) {
        continue;
      }
      const bool destination =
          instruction.destination && *instruction.destination == placeId;
      const bool operand = std::any_of(
          instruction.operands.begin(), instruction.operands.end(),
          [&](const MirOperand &value) { return value.place == placeId; });
      const bool receiver =
          instruction.receiver && instruction.receiver->place == placeId;
      if (!destination && !operand && !receiver &&
          instruction.successResultDestination != placeId) {
        continue;
      }
      const bool neutral =
          instruction.unsafeOperation == UnsafeOperationKind::None &&
          !instruction.rawMemoryAccess &&
          instruction.synchronization.kind ==
              SynchronizationOperationKind::None &&
          instruction.definedFailure.empty() &&
          instruction.localFailureSites.empty() &&
          instruction.lifecycle.empty() && instruction.fullExpressionEnd == 0 &&
          instruction.cleanupBoundaryEnd == 0 && !receiver;
      if (destination) {
        const bool simpleWrite =
            neutral && instruction.operands.size() == 1 &&
            (instruction.operands.front().kind == MirOperandKind::Value ||
             instruction.operands.front().kind == MirOperandKind::Constant) &&
            (instruction.kind == MirInstructionKind::Initialize ||
             (instruction.kind == MirInstructionKind::Assign &&
              instruction.operation == MirOperation::Assign));
        if (!simpleWrite) {
          return std::nullopt;
        }
        writes.push_back(instruction.id);
        continue;
      }
      const bool simpleLoad =
          neutral && instruction.kind == MirInstructionKind::Load &&
          instruction.result && instruction.operands.size() == 1 &&
          instruction.operands.front().kind == MirOperandKind::Copy;
      if (!simpleLoad) {
        return std::nullopt;
      }
      loads.push_back(instruction.id);
      if (provenanceLoad == nullptr) {
        provenanceLoad = &instruction;
      }
    }
  }
  if (writes.empty() || loads.empty() || provenanceLoad == nullptr ||
      provenanceLoad->hirValue == 0) {
    return std::nullopt;
  }

  const auto successorIds = [](const MirTerminator &terminator) {
    std::vector<MirBlockId> result;
    switch (terminator.kind) {
    case MirTerminatorKind::Goto:
    case MirTerminatorKind::Suspend:
    case MirTerminatorKind::ResumeDispatch:
    case MirTerminatorKind::SuspendReturn:
      result.push_back(terminator.target);
      break;
    case MirTerminatorKind::Branch:
      result.push_back(terminator.target);
      result.push_back(terminator.elseTarget);
      break;
    case MirTerminatorKind::Switch:
      result.push_back(terminator.target);
      for (const MirSwitchTarget &target : terminator.switchTargets) {
        result.push_back(target.target);
      }
      break;
    case MirTerminatorKind::None:
    case MirTerminatorKind::Invoke:
    case MirTerminatorKind::ContinueFailure:
    case MirTerminatorKind::Return:
    case MirTerminatorKind::PropagateFailure:
    case MirTerminatorKind::Unreachable:
    case MirTerminatorKind::Exit:
    case MirTerminatorKind::ContainFailure:
    case MirTerminatorKind::TerminateCleanupFailure:
      break;
    }
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
  };

  std::vector<std::vector<MirBlockId>> predecessors(body.blocks.size());
  std::vector<std::size_t> incoming(body.blocks.size(), 0);
  for (const MirBlock &block : body.blocks) {
    for (const MirBlockId target : successorIds(block.terminator)) {
      if (target == 0 || target > body.blocks.size()) {
        return std::nullopt;
      }
      predecessors[target - 1].push_back(block.id);
      ++incoming[target - 1];
    }
  }
  std::queue<MirBlockId> ready;
  for (std::size_t index = 0; index < incoming.size(); ++index) {
    if (incoming[index] == 0) {
      ready.push(index + 1);
    }
  }
  std::vector<MirBlockId> order;
  while (!ready.empty()) {
    const MirBlockId block = ready.front();
    ready.pop();
    order.push_back(block);
    for (const MirBlockId target :
         successorIds(body.blocks[block - 1].terminator)) {
      if (--incoming[target - 1] == 0) {
        ready.push(target);
      }
    }
  }
  if (order.size() != body.blocks.size() || order.front() != body.entry) {
    return std::nullopt;
  }

  MirBody candidate = body;
  MirScalarPromotionRewrite rewrite{.place = placeId};
  std::vector<std::optional<MirOperand>> outgoing(candidate.blocks.size());
  const auto appendArgument = [](MirTerminator &terminator, MirBlockId target,
                                 const MirOperand &argument) {
    bool matched = false;
    if ((terminator.kind == MirTerminatorKind::Goto ||
         terminator.kind == MirTerminatorKind::Branch ||
         terminator.kind == MirTerminatorKind::Switch) &&
        terminator.target == target) {
      terminator.targetArguments.push_back(argument);
      matched = true;
    }
    if (terminator.kind == MirTerminatorKind::Branch &&
        terminator.elseTarget == target) {
      terminator.elseArguments.push_back(argument);
      matched = true;
    }
    if (terminator.kind == MirTerminatorKind::Switch) {
      for (MirSwitchTarget &edge : terminator.switchTargets) {
        if (edge.target == target) {
          edge.arguments.push_back(argument);
          matched = true;
        }
      }
    }
    return matched;
  };
  const auto replacementIdentity = [](const MirInstruction &source,
                                      MirOperand operand) {
    MirInstruction result;
    result.id = source.id;
    result.kind = MirInstructionKind::Compute;
    result.hirValue = source.hirValue;
    result.hirStatement = source.hirStatement;
    result.result = source.result;
    result.operands.push_back(std::move(operand));
    result.operation = MirOperation::Identity;
    result.info = source.info;
    return result;
  };

  for (const MirBlockId blockId : order) {
    MirBlock &block = candidate.blocks[blockId - 1];
    std::optional<MirOperand> current;
    const std::vector<MirBlockId> &incomingBlocks = predecessors[blockId - 1];
    if (blockId != candidate.entry) {
      if (incomingBlocks.empty()) {
        return std::nullopt;
      }
      for (const MirBlockId predecessor : incomingBlocks) {
        if (!outgoing[predecessor - 1]) {
          return std::nullopt;
        }
        if (!current) {
          current = outgoing[predecessor - 1];
        } else if (*current != *outgoing[predecessor - 1]) {
          current.reset();
          break;
        }
      }
      if (!current) {
        const MirValueId parameterValue = candidate.values.size() + 1;
        ExpressionInfo info = provenanceLoad->info;
        info.type = place.type;
        candidate.values.push_back({.id = parameterValue,
                                    .sourceValue = provenanceLoad->hirValue,
                                    .info = info,
                                    .definitionBlock = blockId});
        block.parameters.push_back(
            {.value = parameterValue,
             .type = place.type,
             .sourceValue = provenanceLoad->hirValue,
             .sourceStatement = provenanceLoad->hirStatement});
        rewrite.parameterBlocks.push_back(blockId);
        rewrite.createdValues.push_back(parameterValue);
        for (const MirBlockId predecessor : incomingBlocks) {
          if (!appendArgument(candidate.blocks[predecessor - 1].terminator,
                              blockId, *outgoing[predecessor - 1])) {
            return std::nullopt;
          }
        }
        current = MirOperand{.kind = MirOperandKind::Value,
                             .value = parameterValue,
                             .type = place.type};
      }
    }

    for (MirInstruction &instruction : block.instructions) {
      if (instruction.tombstone) {
        continue;
      }
      const bool write = instruction.destination == placeId;
      const bool load = instruction.kind == MirInstructionKind::Load &&
                        instruction.operands.size() == 1 &&
                        instruction.operands.front().place == placeId;
      if (write) {
        current = instruction.operands.front();
        const bool liveResult =
            instruction.result &&
            !body.valueUses[*instruction.result - 1].empty();
        if (liveResult) {
          instruction = replacementIdentity(instruction, *current);
          rewrite.replacedInstructions.push_back(instruction.id);
        } else {
          const MirInstructionId id = instruction.id;
          instruction = makeMirInstructionTombstone(instruction);
          rewrite.removedInstructions.push_back(id);
        }
      } else if (load) {
        if (!current || !instruction.result) {
          return std::nullopt;
        }
        instruction = replacementIdentity(instruction, *current);
        rewrite.replacedInstructions.push_back(instruction.id);
      }
    }
    outgoing[blockId - 1] = current;
  }

  std::sort(rewrite.parameterBlocks.begin(), rewrite.parameterBlocks.end());
  std::sort(rewrite.replacedInstructions.begin(),
            rewrite.replacedInstructions.end());
  std::sort(rewrite.removedInstructions.begin(),
            rewrite.removedInstructions.end());
  (void)mir_detail::repairMirSourceDebug(
      body, candidate,
      {.promotedPlace = placeId,
       .removedInstructions = rewrite.removedInstructions});
  if (!rebuildMirValueUses(candidate)) {
    return std::nullopt;
  }
  rebuildMirReachability(candidate);
  if (!verifyMirBody(candidate).valid()) {
    return std::nullopt;
  }
  body = std::move(candidate);
  return rewrite;
}

std::optional<MirDeadInstructionRewrite>
rewriteMirDeadInstruction(MirProgram &program, MirBodyAddress address,
                          MirInstructionId instructionId) {
  if (!verifyMirProgram(program).valid()) {
    return std::nullopt;
  }
  return mir_detail::rewriteVerifiedMirDeadInstruction(program, address,
                                                       instructionId);
}

namespace {

// The body, block and instruction a dead-instruction rewrite would tombstone,
// when the instruction is an unused, effect-free computation nothing else
// refers to; the shared preconditions of the trial and the rewrite.
struct DeadInstructionTarget {
  const MirBody *body = nullptr;
  const MirBlock *block = nullptr;
  const MirInstruction *instruction = nullptr;
};

std::optional<DeadInstructionTarget>
deadInstructionTarget(const MirProgram &program, MirBodyAddress address,
                      MirInstructionId instructionId) {
  const MirBody *body = findMirBody(program, address);
  if (body == nullptr || instructionId == 0) {
    return std::nullopt;
  }
  const MirBlock *ownerBlock = nullptr;
  const MirInstruction *target = nullptr;
  for (const MirBlock &block : body->blocks) {
    const auto found =
        std::find_if(block.instructions.begin(), block.instructions.end(),
                     [&](const MirInstruction &instruction) {
                       return instruction.id == instructionId;
                     });
    if (found != block.instructions.end()) {
      ownerBlock = &block;
      target = &*found;
      break;
    }
  }
  if (ownerBlock == nullptr || target == nullptr || target->tombstone ||
      mirRangePublishedInstruction(*body, *target) != nullptr ||
      target->kind != MirInstructionKind::Compute || !target->result ||
      !body->usesOf(*target->result).empty()) {
    return std::nullopt;
  }
  const MirEffectTraits effect = effects(program, *target);
  const bool neutral =
      effect.removableWhenUnused && !effect.mayTrap && !effect.writesPlace &&
      !effect.readsUnknownMemory && !effect.writesUnknownMemory &&
      !effect.allocates && !effect.invokesRuntime && !effect.startsLoan &&
      !effect.endsLoan && !effect.dependsOnLoan && !effect.movesValue &&
      !effect.initializesValue && !effect.dropsValue &&
      !effect.invokesUserCode && !effect.targetDependent &&
      !effect.maySynchronize && !target->ownership &&
      target->lifecycle.empty() && target->fullExpressionEnd == 0 &&
      target->cleanupBoundaryEnd == 0 && target->definedFailure.empty() &&
      target->localFailureSites.empty() && !target->rawMemoryAccess &&
      target->unsafeOperation == UnsafeOperationKind::None &&
      target->hostedStartupOperation == 0 && !target->loan &&
      !target->programConstantSubstitution;
  if (!neutral) {
    return std::nullopt;
  }
  if (mirRecordPublishedConstructorInitializer(program, *body, address.owner,
                                               *target) != nullptr) {
    return std::nullopt;
  }
  return DeadInstructionTarget{
      .body = body, .block = ownerBlock, .instruction = target};
}

} // namespace

bool mir_detail::canRewriteVerifiedMirDeadInstruction(
    const MirProgram &program, MirBodyAddress address,
    MirInstructionId instructionId) {
  return deadInstructionTarget(program, address, instructionId).has_value();
}

std::optional<MirDeadInstructionRewrite>
mir_detail::rewriteVerifiedMirDeadInstruction(MirProgram &program,
                                              MirBodyAddress address,
                                              MirInstructionId instructionId) {
  const std::optional<DeadInstructionTarget> found =
      deadInstructionTarget(program, address, instructionId);
  if (!found) {
    return std::nullopt;
  }
  // The program is ours to mutate; the finder only reads it.
  MirBody *body = const_cast<MirBody *>(found->body);
  MirInstruction *target = const_cast<MirInstruction *>(found->instruction);
  const MirDeadInstructionRewrite rewrite{.body = address,
                                          .block = found->block->id,
                                          .instruction = target->id,
                                          .sourceValue = target->hirValue,
                                          .sourceStatement =
                                              target->hirStatement,
                                          .result = target->result};
  // Mutate in place; a refused rewrite restores the one instruction it
  // touched and the body-wide facts derived from it.
  const MirInstruction saved = *target;
  *target = makeMirInstructionTombstone(*target);
  const auto debugUndo = mir_detail::repairMirSourceDebug(
      *body, *body, {.removedInstructions = std::span(&instructionId, 1)});
  if (rebuildMirValueUses(*body)) {
    rebuildMirReachability(*body);
    if (verifyMirBody(*body, address.owner).valid()) {
      return rewrite;
    }
  }
  *target = saved;
  debugUndo.restore(*body);
  (void)rebuildMirValueUses(*body);
  rebuildMirReachability(*body);
  return std::nullopt;
}

std::optional<MirUnreachableBlockRewrite>
rewriteMirUnreachableBlock(MirBody &body, MirBlockId blockId) {
  if (!verifyMirBody(body).valid()) {
    return std::nullopt;
  }
  const MirBlock *source = body.findBlock(blockId);
  if (source == nullptr || source->id == body.entry || source->reachable ||
      source->programInitializationStep != 0 || source->failureParameter != 0 ||
      source->activeFailure != 0 || !source->parameters.empty() ||
      !body.loans.empty() || !body.cleanupBoundaries.empty() ||
      !body.dropObligations.empty() || !body.failureRecords.empty() ||
      !body.rangeIterations.empty() ||
      std::any_of(source->instructions.begin(), source->instructions.end(),
                  [](const MirInstruction &instruction) {
                    return instruction.hostedStartupOperation != 0 ||
                           instruction.constructorInitializer != 0 ||
                           instruction.preparedParameterDrop ||
                           instruction.successResultDrop ||
                           instruction.successResultDestination ||
                           instruction.loan || instruction.ownership ||
                           !instruction.lifecycle.empty() ||
                           instruction.fullExpressionEnd != 0 ||
                           instruction.cleanupBoundaryEnd != 0 ||
                           !instruction.definedFailure.empty() ||
                           !instruction.localFailureSites.empty() ||
                           instruction.rawMemoryAccess ||
                           instruction.synchronization.kind !=
                               SynchronizationOperationKind::None;
                  }) ||
      !source->terminator.successLifecycle.empty() ||
      source->terminator.hostedStartupOperation != 0 ||
      source->terminator.failureRecord != 0 ||
      source->terminator.invokeInstruction != 0 ||
      source->terminator.returnLoan) {
    return std::nullopt;
  }

  MirBody candidate = body;
  MirBlock &block = *candidate.findBlock(blockId);
  MirUnreachableBlockRewrite rewrite{.block = blockId,
                                     .sourceValue = block.terminator.hirValue,
                                     .sourceStatement =
                                         block.terminator.hirStatement};
  for (MirInstruction &instruction : block.instructions) {
    rewrite.removedInstructions.push_back(instruction.id);
    instruction = makeMirInstructionTombstone(instruction);
  }
  block.terminator = {.kind = MirTerminatorKind::Unreachable,
                      .hirValue = block.terminator.hirValue,
                      .hirStatement = block.terminator.hirStatement};
  (void)mir_detail::repairMirSourceDebug(
      body, candidate,
      {.removedInstructions = rewrite.removedInstructions,
       .removedBlocks = std::span(&blockId, 1)});
  if (!rebuildMirValueUses(candidate)) {
    return std::nullopt;
  }
  rebuildMirReachability(candidate);
  if (!verifyMirBody(candidate).valid()) {
    return std::nullopt;
  }
  body = std::move(candidate);
  return rewrite;
}

namespace {

[[nodiscard]] const MirInstruction *linearValueDefinition(const MirBody &body,
                                                          MirValueId valueId) {
  const MirValue *value = body.findValue(valueId);
  const MirBlock *block =
      value == nullptr ? nullptr : body.findBlock(value->definitionBlock);
  if (block == nullptr) {
    return nullptr;
  }
  const auto found =
      std::find_if(block->instructions.begin(), block->instructions.end(),
                   [&](const MirInstruction &instruction) {
                     return instruction.id == value->definition &&
                            instruction.result == valueId;
                   });
  return found == block->instructions.end() ? nullptr : &*found;
}

[[nodiscard]] bool hasOneExactValueUse(const MirBody &body, MirValueId valueId,
                                       MirValueUseKind expectedKind,
                                       MirInstructionId expectedInstruction,
                                       std::size_t expectedOperandIndex) {
  std::size_t count = 0;
  bool matched = false;
  const auto record = [&](MirValueUseKind kind,
                          MirInstructionId instruction = 0,
                          std::size_t operandIndex = 0) {
    ++count;
    matched = matched ||
              (kind == expectedKind && instruction == expectedInstruction &&
               (kind != MirValueUseKind::InstructionOperand ||
                operandIndex == expectedOperandIndex));
  };

  for (const MirPlace &place : body.places) {
    if (place.root == MirPlaceRootKind::Value && place.value == valueId) {
      record(MirValueUseKind::PlaceRoot);
    }
    for (const MirPlaceProjection &projection : place.projections) {
      if ((projection.kind == MirProjectionKind::Index ||
           projection.kind == MirProjectionKind::RawIndex) &&
          projection.index == valueId) {
        record(MirValueUseKind::PlaceIndex);
      }
    }
  }
  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.receiver &&
          instruction.receiver->kind == MirOperandKind::Value &&
          instruction.receiver->value == valueId) {
        record(MirValueUseKind::InstructionReceiver, instruction.id);
      }
      for (std::size_t index = 0; index < instruction.operands.size();
           ++index) {
        if (instruction.operands[index].kind == MirOperandKind::Value &&
            instruction.operands[index].value == valueId) {
          record(MirValueUseKind::InstructionOperand, instruction.id, index);
        }
      }
    }
    if (block.terminator.value &&
        block.terminator.value->kind == MirOperandKind::Value &&
        block.terminator.value->value == valueId) {
      record(MirValueUseKind::Terminator);
    }
  }
  return count == 1 && matched;
}

[[nodiscard]] bool consumedCallableReceiver(
    const MirBody &body, const MirOperand &operand,
    MirValueUseKind expectedUseKind, MirInstructionId expectedUseInstruction,
    std::size_t expectedOperandIndex = 0, std::size_t depth = 0) {
  if (depth > body.values.size() + body.instructionCount() ||
      operand.kind != MirOperandKind::Value) {
    return false;
  }
  if (!hasOneExactValueUse(body, operand.value, expectedUseKind,
                           expectedUseInstruction, expectedOperandIndex)) {
    // Owning moves retain one non-executable root for their full-expression
    // cleanup. It is not another invocation or an alias through which the
    // consumed receiver can be observed.
    std::size_t executableUses = 0;
    std::size_t lifetimeRoots = 0;
    std::size_t resultRoots = 0;
    const MirValue *value = body.findValue(operand.value);
    const MirInstruction *consumer = nullptr;
    for (const MirBlock &block : body.blocks)
      for (const MirInstruction &instruction : block.instructions)
        if (instruction.id == expectedUseInstruction)
          consumer = &instruction;
    for (const MirValueUse &use : body.usesOf(operand.value)) {
      if (use.kind == expectedUseKind &&
          use.instruction == expectedUseInstruction &&
          use.operandIndex == expectedOperandIndex) {
        ++executableUses;
        continue;
      }
      const MirPlace *place = use.kind == MirValueUseKind::PlaceRoot
                                  ? body.findPlace(use.place)
                                  : nullptr;
      if (value == nullptr || place == nullptr ||
          place->root != MirPlaceRootKind::Value ||
          place->value != operand.value || !place->projections.empty() ||
          place->type != value->info.type)
        return false;
      // The root of the loan that the call's own result holds on its closure,
      // as an async call's task does. Loan checks keep the closure until then.
      if (consumer != nullptr && consumer->callSite != 0 &&
          value->info.type.kind == SemanticType::Lambda &&
          std::any_of(body.loans.begin(), body.loans.end(),
                      [&](const MirLoan &loan) {
                        return loan.kind == MirLoanKind::Stored &&
                               loan.source == place->id &&
                               loan.producedBy == consumer->callSite;
                      })) {
        ++resultRoots;
        continue;
      }
      if (std::count_if(body.dropObligations.begin(),
                        body.dropObligations.end(), [&](const auto &drop) {
                          return drop.kind == MirDropObligationKind::Value &&
                                 drop.place == place->id &&
                                 drop.value == value->sourceValue &&
                                 drop.fullExpression != 0 &&
                                 drop.dropType.type == value->info.type;
                        }) != 1) {
        return false;
      }
      ++lifetimeRoots;
    }
    if (executableUses != 1 || lifetimeRoots > 1 || resultRoots > 1 ||
        lifetimeRoots + resultRoots == 0)
      return false;
  }

  const MirInstruction *definition = linearValueDefinition(body, operand.value);
  if (definition == nullptr) {
    return false;
  }
  // A closure formed or returned in this expression belongs to it alone, so
  // its one receiver stage consumes it.
  const auto freshClosure = [](const MirInstruction &producer) {
    return producer.info.type.kind == SemanticType::Lambda &&
           producer.info.category == ValueCategory::Value &&
           ((producer.kind == MirInstructionKind::Compute &&
             producer.operation == MirOperation::Closure) ||
            producer.kind == MirInstructionKind::Call);
  };
  if (depth != 0 && freshClosure(*definition))
    return true;
  if (definition->operands.size() != 1)
    return false;
  // Fresh owned receivers already have a full-expression materialization.
  // Invocation aliases that exact slot; it does not fabricate another Move.
  // CallInput verification owns its producer, loan, and cleanup schedule.
  if (definition->kind == MirInstructionKind::CallInput &&
      definition->callInputRole == MirCallInputRole::Receiver &&
      definition->callInputKind == HirCallInputKind::MutableTemporaryBorrow) {
    const MirPlace *place = body.findPlace(definition->operands.front().place);
    if (place != nullptr && place->traits.containsBorrowedState) {
      const auto carrier = findMirTemporaryCarrierDependency(body, *place);
      const auto *shell = body.findLoan(definition->loan.value_or(0));
      // The consuming invocation aliases the fresh materialization, never
      // its external referents. Its separate mutable shell capability must
      // retain the producer's complete stored group until the call retires.
      // The program verifier independently checks that group's exact origins,
      // access modes and conditional alternatives against the target summary.
      if (!carrier || shell == nullptr ||
          shell->kind != MirLoanKind::CallArgument || shell->parent != 0 ||
          shell->source != place->id ||
          shell->storedDependency != carrier.loan->id ||
          shell->producedBy != definition->callSite ||
          shell->access != AccessMode::Mutable)
        return false;
    }
    return expectedUseKind == MirValueUseKind::InstructionReceiver &&
           place != nullptr && !place->initiallyAvailable &&
           place->type.kind == SemanticType::Class && place->traits.movable &&
           definition->operands.front().kind == MirOperandKind::BorrowWrite &&
           findMirTemporaryMaterialization(body, *place, definition->hirValue)
                   .producer != nullptr;
  }
  if (definition->kind == MirInstructionKind::Move) {
    return definition->operands.front().kind == MirOperandKind::Move &&
           definition->ownership &&
           definition->ownership->kind == OwnershipEventKind::Move &&
           definition->ownership->before == OwnershipStateSet::Available &&
           definition->ownership->after == OwnershipStateSet::Moved;
  }
  if (definition->kind == MirInstructionKind::CallInput &&
      definition->callInputKind == HirCallInputKind::RetainedReceiver) {
    return expectedUseKind == MirValueUseKind::InstructionReceiver &&
           definition->callInputRole == MirCallInputRole::Receiver &&
           definition->ownership &&
           definition->ownership->kind == OwnershipEventKind::ConsumeReceiver;
  }
  if (definition->kind == MirInstructionKind::CallInput &&
      definition->callInputKind == HirCallInputKind::MoveValue) {
    return consumedCallableReceiver(body, definition->operands.front(),
                                    MirValueUseKind::InstructionOperand,
                                    definition->id, 0, depth + 1);
  }
  // A cleanup-free moved environment has no full-expression obligation to
  // retain, so its receiver stage is an ordinary value alias rather than a
  // MoveValue, as is a fresh environment's. The stage transfers nothing; its
  // source must still be the exact ownership Move that consumed the closure
  // or the instruction that produced it.
  if (definition->kind == MirInstructionKind::CallInput &&
      definition->callInputRole == MirCallInputRole::Receiver &&
      definition->callInputKind == HirCallInputKind::Value &&
      definition->info.type.kind == SemanticType::Lambda &&
      definition->operands.front().kind == MirOperandKind::Value &&
      definition->operands.front().type == definition->info.type &&
      !definition->preparedParameterDrop && !definition->destination &&
      definition->lifecycle.empty()) {
    const MirInstruction *move =
        linearValueDefinition(body, definition->operands.front().value);
    return expectedUseKind == MirValueUseKind::InstructionReceiver &&
           move != nullptr &&
           (move->kind == MirInstructionKind::Move || freshClosure(*move)) &&
           consumedCallableReceiver(body, definition->operands.front(),
                                    MirValueUseKind::InstructionOperand,
                                    definition->id, 0, depth + 1);
  }
  return definition->kind == MirInstructionKind::Compute &&
         definition->operation == MirOperation::Identity &&
         consumedCallableReceiver(body, definition->operands.front(),
                                  MirValueUseKind::InstructionOperand,
                                  definition->id, 0, depth + 1);
}

// The cleanup of a prepared argument when a later argument fails. Only the
// failure edge runs it, instead of the call, so it is not a second use.
[[nodiscard]] bool failureCleanupOf(const MirBody &body,
                                    const MirInstruction &instruction,
                                    MirPlaceId place) {
  return instruction.kind == MirInstructionKind::Drop &&
         instruction.destination == place && !instruction.receiver &&
         instruction.operands.empty() && instruction.lifecycle.size() == 1 &&
         instruction.lifecycle.front().kind == MirLifecycleEventKind::Drop &&
         instruction.lifecycle.front().failureCleanup && [&] {
           const auto *drop =
               body.findDropObligation(instruction.lifecycle.front().source);
           return drop != nullptr && drop->place == place;
         }();
}

[[nodiscard]] bool
movedValueIntoInstruction(const MirBody &body, const MirOperand &operand,
                          MirInstructionId expectedInstruction,
                          std::size_t expectedOperandIndex,
                          std::size_t depth = 0) {
  if (operand.kind != MirOperandKind::Value || depth > body.values.size()) {
    return false;
  }
  const MirInstruction *definition = linearValueDefinition(body, operand.value);
  if (definition != nullptr &&
      definition->kind == MirInstructionKind::CallInput &&
      definition->callInputKind == HirCallInputKind::MoveValue &&
      definition->operands.size() == 1 &&
      definition->info.type == operand.type &&
      definition->operands.front().type == operand.type &&
      hasOneExactValueUse(body, operand.value,
                          MirValueUseKind::InstructionOperand,
                          expectedInstruction, expectedOperandIndex)) {
    // Ordinary argument preparation can stage an owned carrier after its
    // explicit Move. Its source may retain a value-rooted cleanup identity,
    // which is metadata rather than a second executable use. The CallInput
    // verifier separately owns preparation, destination and transfer lifetime.
    return movedValueIntoInstruction(body, definition->operands.front(),
                                     definition->id, 0, depth + 1);
  }
  if (definition == nullptr || definition->kind != MirInstructionKind::Move ||
      definition->operands.size() != 1 ||
      definition->operands.front().kind != MirOperandKind::Move ||
      !definition->ownership ||
      definition->ownership->kind != OwnershipEventKind::Move ||
      definition->ownership->before != OwnershipStateSet::Available ||
      definition->ownership->after != OwnershipStateSet::Moved) {
    return false;
  }

  std::size_t executableUses = 0;
  bool matched = false;
  std::optional<MirPlaceId> bookkeepingPlace;
  for (const MirPlace &place : body.places) {
    if (place.root == MirPlaceRootKind::Value && place.value == operand.value) {
      const bool exactObligation = std::any_of(
          body.dropObligations.begin(), body.dropObligations.end(),
          [&](const MirDropObligation &obligation) {
            return obligation.kind == MirDropObligationKind::Value &&
                   obligation.place == place.id &&
                   obligation.value == definition->hirValue;
          });
      if (bookkeepingPlace || !place.projections.empty() ||
          place.sourceValue != definition->hirValue || !exactObligation) {
        return false;
      }
      bookkeepingPlace = place.id;
    }
    for (const MirPlaceProjection &projection : place.projections) {
      if ((projection.kind == MirProjectionKind::Index ||
           projection.kind == MirProjectionKind::RawIndex) &&
          projection.index == operand.value) {
        return false;
      }
    }
  }
  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &instruction : block.instructions) {
      if (bookkeepingPlace &&
          !failureCleanupOf(body, instruction, *bookkeepingPlace) &&
          ((instruction.destination &&
            *instruction.destination == *bookkeepingPlace) ||
           (instruction.receiver &&
            instruction.receiver->place == *bookkeepingPlace) ||
           std::any_of(instruction.operands.begin(), instruction.operands.end(),
                       [&](const MirOperand &candidate) {
                         return candidate.place == *bookkeepingPlace;
                       }))) {
        return false;
      }
      if (instruction.receiver &&
          instruction.receiver->kind == MirOperandKind::Value &&
          instruction.receiver->value == operand.value) {
        ++executableUses;
      }
      for (std::size_t index = 0; index < instruction.operands.size();
           ++index) {
        if (instruction.operands[index].kind != MirOperandKind::Value ||
            instruction.operands[index].value != operand.value) {
          continue;
        }
        ++executableUses;
        matched = matched || (instruction.id == expectedInstruction &&
                              index == expectedOperandIndex);
      }
    }
    if (block.terminator.value &&
        block.terminator.value->kind == MirOperandKind::Value &&
        block.terminator.value->value == operand.value) {
      ++executableUses;
    }
    if (bookkeepingPlace && block.terminator.value &&
        block.terminator.value->place == *bookkeepingPlace) {
      return false;
    }
  }
  return executableUses == 1 && matched;
}

[[nodiscard]] bool freshOwnedValueIntoInstruction(
    const MirProgram &program, const MirBody &body, const MirOperand &operand,
    MirInstructionId expectedInstruction, std::size_t expectedOperandIndex) {
  if (operand.kind != MirOperandKind::Value) {
    return false;
  }
  const MirInstruction *definition = linearValueDefinition(body, operand.value);
  const MirInstruction *producer = definition;
  const MirInstruction *preparation = nullptr;
  MirOperand producerResult = operand;
  // Copy preparation creates an independent owned parameter value. Passive
  // copyable values use Value rather than CopyValue because they need no
  // cleanup slot (including zero-state callable values in a forwarded pack).
  // The input retains its own lifetime; the prepared SSA result is consumed
  // exactly once. CallInput verification separately checks the concrete traits,
  // source and any prepared cleanup slot, just as for move preparation below.
  if (definition != nullptr &&
      definition->kind == MirInstructionKind::CallInput &&
      (definition->callInputKind == HirCallInputKind::CopyValue ||
       (definition->callInputKind == HirCallInputKind::Value &&
        definition->info.traits.drop == DropKind::Trivial &&
        !definition->info.traits.containsBorrowedState &&
        !definition->destination && !definition->preparedParameterDrop &&
        definition->lifecycle.empty())) &&
      definition->callInputRole == MirCallInputRole::Argument &&
      definition->info.type == operand.type &&
      definition->info.traits.copyable &&
      hasOneExactValueUse(body, operand.value,
                          MirValueUseKind::InstructionOperand,
                          expectedInstruction, expectedOperandIndex))
    return true;
  // Lexical lifetime also represents checked borrowed state. A carrier can
  // therefore need loan endpoints without any executable destruction. The
  // program verifier independently checks this concrete class cleanup fact.
  const auto cleanupFree = [&](const MirInstruction &value) {
    if (value.info.traits.drop == DropKind::Trivial)
      return true;
    if (value.info.type.kind != SemanticType::Class)
      return false;
    const auto found = std::find_if(program.classInstances().begin(),
                                    program.classInstances().end(),
                                    [&](const MirClassInstance &candidate) {
                                      return candidate.type == value.info.type;
                                    });
    return found != program.classInstances().end() &&
           !found->requiresActiveCleanup;
  };
  const auto exactPreparedSourceUse = [&](MirValueId valueId) {
    const MirInstruction *source = linearValueDefinition(body, valueId);
    if (source == nullptr || valueId == 0 || valueId > body.valueUses.size())
      return false;
    std::size_t executableUses = 0;
    MirPlaceId root = 0;
    for (const MirValueUse &use : body.valueUses[valueId - 1]) {
      if (use.kind == MirValueUseKind::PlaceRoot) {
        const auto *place = body.findPlace(use.place);
        if (root != 0 || place == nullptr || !place->projections.empty() ||
            place->sourceValue != source->hirValue ||
            place->type != source->info.type)
          return false;
        root = place->id;
        const auto count = std::count_if(
            body.dropObligations.begin(), body.dropObligations.end(),
            [&](const MirDropObligation &drop) {
              return drop.kind == MirDropObligationKind::Value &&
                     drop.place == root && drop.value == source->hirValue &&
                     drop.dropType.type == source->info.type;
            });
        if (count != 1)
          return false;
      } else if (use.kind == MirValueUseKind::InstructionOperand &&
                 use.instruction == definition->id && use.operandIndex == 0) {
        ++executableUses;
      } else {
        return false;
      }
    }
    // A value-rooted lifetime record is bookkeeping, not permission to read
    // or alias the fresh source through a second executable place.
    if (root != 0) {
      for (const auto &block : body.blocks) {
        for (const auto &instruction : block.instructions) {
          if (failureCleanupOf(body, instruction, root))
            continue;
          if (instruction.destination == root ||
              (instruction.receiver && instruction.receiver->place == root) ||
              std::any_of(
                  instruction.operands.begin(), instruction.operands.end(),
                  [&](const MirOperand &input) { return input.place == root; }))
            return false;
        }
        if (block.terminator.value && block.terminator.value->place == root)
          return false;
      }
    }
    return executableUses == 1;
  };
  if (definition != nullptr &&
      definition->kind == MirInstructionKind::CallInput &&
      (definition->callInputKind == HirCallInputKind::MoveValue ||
       // A fresh trivial object needs no prepared cleanup slot. The producer
       // and unique-use checks below still distinguish it from a local copy.
       (definition->callInputKind == HirCallInputKind::Value &&
        definition->info.type == operand.type && cleanupFree(*definition) &&
        !definition->destination && !definition->preparedParameterDrop &&
        definition->lifecycle.empty())) &&
      definition->operands.size() == 1 &&
      definition->operands.front().kind == MirOperandKind::Value &&
      exactPreparedSourceUse(definition->operands.front().value)) {
    producerResult = definition->operands.front();
    producer = linearValueDefinition(body, producerResult.value);
    preparation = definition->callInputKind == HirCallInputKind::MoveValue
                      ? definition
                      : nullptr;
  }
  const bool exactClosure = producer != nullptr &&
                            producer->kind == MirInstructionKind::Compute &&
                            producer->operation == MirOperation::Closure &&
                            producer->lambdaTarget.has_value();
  const bool exactFunctionItem =
      producer != nullptr && producer->kind == MirInstructionKind::Compute &&
      producer->operation == MirOperation::FunctionItem &&
      producer->functionTarget.has_value();
  const bool exactConstruction =
      producer != nullptr && producer->kind == MirInstructionKind::Construct &&
      producer->constructorTarget.has_value();
  // A call returning the concrete owner by value creates a fresh result.
  // Reference-returning calls expose their referent as a place instead.
  const auto *calledFunction =
      producer && producer->kind == MirInstructionKind::Call &&
              producer->functionTarget
          ? program.findFunctionInstance(*producer->functionTarget)
          : nullptr;
  const auto *calledLambda =
      producer && producer->kind == MirInstructionKind::Call &&
              producer->lambdaTarget
          ? program.findLambda(*producer->lambdaTarget)
          : nullptr;
  const bool exactCallResult =
      producer && producer->info.category == ValueCategory::Value &&
      ((calledFunction && calledFunction->returnType == operand.type) ||
       (calledLambda && calledLambda->returnType == operand.type));
  // A generated default with no selected schedule is a target-less
  // construction; the shared recognizer owns that representation.
  const bool exactDefaultConstruction =
      producer != nullptr &&
      mir_detail::generatedDefaultConstruction(*producer) &&
      producer->result.has_value() &&
      producer->info.type.kind == SemanticType::Class &&
      producer->info.category == ValueCategory::Value && !producer->receiver &&
      producer->operands.empty() && !producer->functionTarget &&
      !producer->constructorTarget && !producer->lambdaTarget &&
      !producer->nativeCallbackAdapter && !producer->threadTaskAdapter &&
      producer->intrinsic == IntrinsicKind::None &&
      producer->operation == MirOperation::None &&
      producer->synchronization.kind == SynchronizationOperationKind::None &&
      producer->definedFailure.empty() && producer->callableArguments.empty();
  if ((!exactClosure && !exactFunctionItem && !exactConstruction &&
       !exactDefaultConstruction && !exactCallResult) ||
      producer->result != std::optional{producerResult.value} ||
      producerResult.type != operand.type || definition == nullptr ||
      definition->result != operand.value ||
      definition->info.type != operand.type) {
    return false;
  }

  std::size_t executableUses = 0;
  bool matched = false;
  const MirInstruction *consumer = nullptr;
  std::optional<MirPlaceId> bookkeepingPlace;
  std::optional<MirDropObligationId> bookkeepingDrop;
  for (const MirPlace &place : body.places) {
    if (place.root == MirPlaceRootKind::Value && place.value == operand.value) {
      const auto found = std::find_if(
          body.dropObligations.begin(), body.dropObligations.end(),
          [&](const MirDropObligation &obligation) {
            return obligation.kind == MirDropObligationKind::Value &&
                   obligation.place == place.id &&
                   obligation.value == definition->hirValue &&
                   obligation.dropType.type == definition->info.type;
          });
      if (bookkeepingPlace || !place.projections.empty() ||
          place.sourceValue != definition->hirValue ||
          found == body.dropObligations.end()) {
        return false;
      }
      bookkeepingPlace = place.id;
      bookkeepingDrop = found->id;
    }
    for (const MirPlaceProjection &projection : place.projections) {
      if ((projection.kind == MirProjectionKind::Index ||
           projection.kind == MirProjectionKind::RawIndex) &&
          projection.index == operand.value) {
        return false;
      }
    }
  }
  if (preparation != nullptr) {
    const MirPlace *place = preparation->destination
                                ? body.findPlace(*preparation->destination)
                                : nullptr;
    const MirDropObligation *drop =
        preparation->preparedParameterDrop
            ? body.findDropObligation(*preparation->preparedParameterDrop)
            : nullptr;
    if (bookkeepingPlace || bookkeepingDrop || place == nullptr ||
        drop == nullptr || place->root != MirPlaceRootKind::Temporary ||
        !place->projections.empty() ||
        place->sourceValue != preparation->hirValue ||
        place->type != operand.type ||
        drop->kind != MirDropObligationKind::PreparedParameter ||
        drop->place != place->id || drop->dropType.type != operand.type ||
        drop->initiallyActive) {
      return false;
    }
    bookkeepingPlace = place->id;
    bookkeepingDrop = drop->id;
  }

  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &instruction : block.instructions) {
      if (bookkeepingPlace) {
        const bool usesBookkeeping =
            (instruction.destination &&
             *instruction.destination == *bookkeepingPlace) ||
            (instruction.receiver &&
             instruction.receiver->place == *bookkeepingPlace) ||
            std::any_of(instruction.operands.begin(),
                        instruction.operands.end(),
                        [&](const MirOperand &candidate) {
                          return candidate.place == *bookkeepingPlace;
                        });
        const bool exactPreparationDestination =
            instruction.id == definition->id && instruction.destination &&
            *instruction.destination == *bookkeepingPlace &&
            (!instruction.receiver ||
             instruction.receiver->place != *bookkeepingPlace) &&
            std::none_of(instruction.operands.begin(),
                         instruction.operands.end(),
                         [&](const MirOperand &candidate) {
                           return candidate.place == *bookkeepingPlace;
                         });
        if (usesBookkeeping && !exactPreparationDestination &&
            !failureCleanupOf(body, instruction, *bookkeepingPlace)) {
          return false;
        }
      }
      if (instruction.receiver &&
          instruction.receiver->kind == MirOperandKind::Value &&
          instruction.receiver->value == operand.value) {
        ++executableUses;
      }
      for (std::size_t index = 0; index < instruction.operands.size();
           ++index) {
        if (instruction.operands[index].kind != MirOperandKind::Value ||
            instruction.operands[index].value != operand.value) {
          continue;
        }
        ++executableUses;
        if (instruction.id == expectedInstruction &&
            index == expectedOperandIndex) {
          matched = true;
          consumer = &instruction;
        }
      }
    }
    if (block.terminator.value &&
        block.terminator.value->kind == MirOperandKind::Value &&
        block.terminator.value->value == operand.value) {
      ++executableUses;
    }
    if (bookkeepingPlace && block.terminator.value &&
        block.terminator.value->place == *bookkeepingPlace) {
      return false;
    }
  }
  if (executableUses != 1 || !matched || consumer == nullptr) {
    return false;
  }

  if (cleanupFree(*definition) && preparation == nullptr) {
    return !bookkeepingPlace && !bookkeepingDrop;
  }
  if (!bookkeepingPlace || !bookkeepingDrop) {
    return false;
  }
  const bool initialized =
      std::any_of(definition->lifecycle.begin(), definition->lifecycle.end(),
                  [&](const MirLifecycleEvent &event) {
                    if (event.target != *bookkeepingDrop || event.conditional ||
                        event.failureCleanup)
                      return false;
                    if (event.kind == MirLifecycleEventKind::Initialize)
                      return event.source == 0;
                    if (preparation == nullptr ||
                        event.kind != MirLifecycleEventKind::Reparent)
                      return false;
                    // A fresh owning closure/construction already has a live
                    // value obligation. Preparing it transfers that exact
                    // lifetime rather than initializing a second owner.
                    // The lifecycle verifier independently proves activation
                    // and the source-to-target state transition.
                    const auto *source = body.findDropObligation(event.source);
                    const auto *place = source == nullptr
                                            ? nullptr
                                            : body.findPlace(source->place);
                    return source != nullptr && place != nullptr &&
                           source->kind == MirDropObligationKind::Value &&
                           source->value == producer->hirValue &&
                           source->dropType.type == operand.type &&
                           place->root == MirPlaceRootKind::Value &&
                           place->value == producerResult.value &&
                           place->sourceValue == producer->hirValue &&
                           place->projections.empty();
                  });
  const bool transferred =
      std::any_of(consumer->lifecycle.begin(), consumer->lifecycle.end(),
                  [&](const MirLifecycleEvent &event) {
                    return event.kind == MirLifecycleEventKind::TransferOut &&
                           event.source == *bookkeepingDrop &&
                           event.target == 0 && !event.conditional &&
                           !event.failureCleanup;
                  });
  return initialized && transferred;
}

[[nodiscard]] bool
validDefinedFailureOperation(const DefinedFailureOperation &operation) {
  if (operation.propagation >= FailurePropagationKind::Count) {
    return false;
  }
  for (std::size_t originIndex = 0; originIndex < operation.localOrigins.size();
       ++originIndex) {
    const DefinedFailureOrigin &origin = operation.localOrigins[originIndex];
    if (origin.outcomes.empty() || origin.sourceUnit == 0 ||
        origin.end <= origin.start || origin.line < 1) {
      return false;
    }
    for (std::size_t previousIndex = 0; previousIndex < originIndex;
         ++previousIndex) {
      const DefinedFailureOrigin &previous =
          operation.localOrigins[previousIndex];
      if (previous.sourceUnit == origin.sourceUnit &&
          previous.start == origin.start && previous.end == origin.end &&
          previous.line == origin.line &&
          previous.outcomes == origin.outcomes) {
        return false;
      }
    }
    for (std::size_t index = 0; index < origin.outcomes.size(); ++index) {
      const DefinedFailureOutcome outcome = origin.outcomes[index];
      if (!validDefinedFailureOutcome(outcome)) {
        return false;
      }
      if (index != 0) {
        const DefinedFailureOutcome previous = origin.outcomes[index - 1];
        if (previous.code > outcome.code ||
            (previous.code == outcome.code &&
             previous.detail >= outcome.detail)) {
          return false;
        }
      }
    }
  }
  return true;
}

[[nodiscard]] bool
validFailureInstructionShape(const MirInstruction &instruction) {
  if (!validDefinedFailureOperation(instruction.definedFailure)) {
    return false;
  }
  if (instruction.localFailureSites.size() !=
          instruction.definedFailure.localOrigins.size() ||
      std::any_of(instruction.localFailureSites.begin(),
                  instruction.localFailureSites.end(),
                  [](FailureSiteId site) { return site == 0; })) {
    return false;
  }
  if (!instruction.definedFailure.localOrigins.empty() &&
      instruction.kind != MirInstructionKind::Compute &&
      instruction.kind != MirInstructionKind::Load &&
      instruction.kind != MirInstructionKind::Assign &&
      instruction.kind != MirInstructionKind::Modify &&
      instruction.kind != MirInstructionKind::Move &&
      instruction.kind != MirInstructionKind::Borrow &&
      instruction.kind != MirInstructionKind::CallInput &&
      instruction.kind != MirInstructionKind::Call &&
      instruction.kind != MirInstructionKind::AllocateObject &&
      instruction.kind != MirInstructionKind::EnsureThreadLocal &&
      instruction.kind != MirInstructionKind::CleanupBeforeAssign &&
      instruction.kind != MirInstructionKind::Construct) {
    return false;
  }
  if (intrinsicBooleanFailureOutcome(instruction.intrinsic) ||
      intrinsicTerminalFailureOutcome(instruction.intrinsic)) {
    const bool panic = instruction.intrinsic == IntrinsicKind::Panic;
    const auto terminal =
        intrinsicTerminalFailureOutcome(instruction.intrinsic);
    const std::vector<SemanticType> parameters =
        panic      ? std::vector<SemanticType>{SemanticType::StringView}
        : terminal ? std::vector<SemanticType>{}
                   : std::vector<SemanticType>{SemanticType::Bool};
    const DefinedFailureOutcome expected =
        terminal ? *terminal
                 : *intrinsicBooleanFailureOutcome(instruction.intrinsic);
    return instruction.kind == MirInstructionKind::Call &&
           !instruction.functionTarget && !instruction.constructorTarget &&
           !instruction.bodyTarget && !instruction.lambdaTarget &&
           !instruction.callableInvocation && !instruction.result &&
           !instruction.receiver && !instruction.destination &&
           instruction.info.type == SemanticType::Void &&
           instruction.neverReturns == terminal.has_value() &&
           instruction.tracksCaller ==
               (instruction.intrinsicCallContract
                    ? instruction.intrinsicCallContract->tracksCaller()
                    : intrinsicTracksCaller(instruction.intrinsic)) &&
           instruction.operands.size() == parameters.size() &&
           (parameters.empty() ||
            instruction.operands.front().type == parameters.front()) &&
           instruction.parameterTypes == parameters &&
           instruction.definedFailure.propagation ==
               FailurePropagationKind::None &&
           instruction.definedFailure.localOrigins.size() == 1 &&
           instruction.definedFailure.localOrigins.front().outcomes ==
               std::vector<DefinedFailureOutcome>{expected} &&
           instruction.lifecycle.empty() &&
           instruction.safetyDischarges.empty();
  }
  switch (instruction.definedFailure.propagation) {
  case FailurePropagationKind::None:
    return true;
  case FailurePropagationKind::DirectCall:
    return instruction.kind == MirInstructionKind::Call &&
           instruction.dispatch == CallDispatch::Static &&
           instruction.functionTarget.has_value();
  case FailurePropagationKind::VirtualCall:
    return instruction.kind == MirInstructionKind::Call &&
           instruction.dispatch == CallDispatch::Virtual &&
           instruction.functionTarget.has_value();
  case FailurePropagationKind::Constructor:
    return (instruction.kind == MirInstructionKind::Construct ||
            instruction.kind == MirInstructionKind::InitializeBase ||
            (instruction.kind == MirInstructionKind::Call &&
             ((instruction.intrinsic == IntrinsicKind::AllocateUniqueOwner &&
               instruction.objectAllocation != 0) ||
              ((instruction.intrinsic == IntrinsicKind::ObjectConstruct ||
                instruction.intrinsic == IntrinsicKind::ObjectConstructOwned) &&
               instruction.constructorKind == ConstructorKind::Ordinary &&
               !instruction.operands.empty() &&
               instruction.operands.size() ==
                   instruction.parameterTypes.size() &&
               instruction.parameterTypes.front().kind ==
                   SemanticType::RawPointer &&
               instruction.unsafeOperation ==
                   UnsafeOperationKind::ObjectLifetime)))) &&
           instruction.constructorTarget.has_value();
  case FailurePropagationKind::Callable:
    return instruction.kind == MirInstructionKind::Call &&
           (instruction.lambdaTarget.has_value() ||
            instruction.callableInvocation.has_value() ||
            instruction.intrinsic == IntrinsicKind::FunctionPointerInvoke);
  case FailurePropagationKind::TaskJoin:
    return instruction.kind == MirInstructionKind::Call &&
           (instruction.synchronization.kind ==
                SynchronizationOperationKind::ThreadJoin ||
            (instruction.intrinsic == IntrinsicKind::ThreadScope &&
             instruction.synchronization.kind ==
                 SynchronizationOperationKind::ThreadScope));
  case FailurePropagationKind::BodyCall:
    return (instruction.kind == MirInstructionKind::CallBody ||
            instruction.kind == MirInstructionKind::EnsureThreadLocal) &&
           instruction.bodyTarget.has_value();
  case FailurePropagationKind::Destructor:
    return instruction.kind == MirInstructionKind::Drop ||
           ((instruction.kind == MirInstructionKind::CleanupProgramStorage ||
             instruction.kind == MirInstructionKind::DrainThreadLocals) &&
            instruction.hostedStartupOperation != 0) ||
           (instruction.kind == MirInstructionKind::CleanupBeforeAssign &&
            instruction.replacementCleanup) ||
           (instruction.kind == MirInstructionKind::Call &&
            instruction.elementCleanup &&
            (instruction.intrinsic == IntrinsicKind::ObjectDestroy ||
             instruction.intrinsic == IntrinsicKind::OptionalStorageReset));
  case FailurePropagationKind::Count:
    return false;
  }
  return false;
}

[[nodiscard]] bool validSafetyDischarges(const MirInstruction &instruction) {
  const auto less = [](const MirSafetyDischarge &left,
                       const MirSafetyDischarge &right) {
    return std::tuple{static_cast<std::size_t>(left.family), left.origin,
                      static_cast<std::size_t>(left.outcome.code),
                      static_cast<std::size_t>(left.outcome.detail)} <
           std::tuple{static_cast<std::size_t>(right.family), right.origin,
                      static_cast<std::size_t>(right.outcome.code),
                      static_cast<std::size_t>(right.outcome.detail)};
  };
  if (!std::is_sorted(instruction.safetyDischarges.begin(),
                      instruction.safetyDischarges.end(), less) ||
      std::adjacent_find(instruction.safetyDischarges.begin(),
                         instruction.safetyDischarges.end()) !=
          instruction.safetyDischarges.end()) {
    return false;
  }
  for (const MirSafetyDischarge &discharge : instruction.safetyDischarges) {
    if (discharge.family >= MirSafetyCheckFamily::Count ||
        discharge.origin >= instruction.definedFailure.localOrigins.size()) {
      return false;
    }
    const auto &outcomes =
        instruction.definedFailure.localOrigins[discharge.origin].outcomes;
    if (std::find(outcomes.begin(), outcomes.end(), discharge.outcome) ==
        outcomes.end()) {
      return false;
    }
    const bool familyMatches =
        (discharge.family == MirSafetyCheckFamily::Bounds &&
         discharge.outcome.code == DefinedFailureCode::IndexOutOfBounds) ||
        (discharge.family == MirSafetyCheckFamily::ArithmeticOverflow &&
         discharge.outcome.code == DefinedFailureCode::IntegerOverflow) ||
        (discharge.family == MirSafetyCheckFamily::ArithmeticDomain &&
         discharge.outcome.code == DefinedFailureCode::ModuloByZero);
    if (!familyMatches) {
      return false;
    }
    const bool admittedShape = [&]() {
      switch (discharge.family) {
      case MirSafetyCheckFamily::Bounds:
        if (discharge.outcome.detail == DefinedFailureDetail::FixedArray) {
          return instruction.kind == MirInstructionKind::Load ||
                 instruction.kind == MirInstructionKind::Assign;
        }
        if (instruction.kind == MirInstructionKind::Call &&
            instruction.intrinsic == IntrinsicKind::StorageBoundsCheck) {
          return discharge.outcome.detail == DefinedFailureDetail::Vector ||
                 discharge.outcome.detail == DefinedFailureDetail::String ||
                 discharge.outcome.detail ==
                     DefinedFailureDetail::PrivateStorage;
        }
        return false;
      case MirSafetyCheckFamily::ArithmeticOverflow:
        if (instruction.kind == MirInstructionKind::Compute) {
          return (instruction.operation == MirOperation::Add &&
                  discharge.outcome.detail == DefinedFailureDetail::Addition) ||
                 (instruction.operation == MirOperation::Subtract &&
                  discharge.outcome.detail ==
                      DefinedFailureDetail::Subtraction) ||
                 (instruction.operation == MirOperation::Multiply &&
                  discharge.outcome.detail ==
                      DefinedFailureDetail::Multiplication) ||
                 (instruction.operation == MirOperation::Negate &&
                  discharge.outcome.detail == DefinedFailureDetail::Negation);
        }
        return instruction.kind == MirInstructionKind::Assign &&
               ((instruction.operation == MirOperation::AddAssign &&
                 discharge.outcome.detail == DefinedFailureDetail::Addition) ||
                (instruction.operation == MirOperation::SubtractAssign &&
                 discharge.outcome.detail ==
                     DefinedFailureDetail::Subtraction) ||
                (instruction.operation == MirOperation::MultiplyAssign &&
                 discharge.outcome.detail ==
                     DefinedFailureDetail::Multiplication));
      case MirSafetyCheckFamily::ArithmeticDomain:
        return instruction.kind == MirInstructionKind::Compute &&
               instruction.operation == MirOperation::Remainder &&
               discharge.outcome.detail == DefinedFailureDetail::IntegerModulo;
      case MirSafetyCheckFamily::Count:
        return false;
      }
      return false;
    }();
    if (!admittedShape) {
      return false;
    }
  }
  return true;
}

} // namespace

bool supportsMirFailureControlFlow(MirBodyKind kind) {
  // Constructor bodies are admitted now that partial-construction rollback
  // is represented: each completed subobject transferred into `this` arms a
  // ConstructionRollback obligation, every defined-failure edge drains the
  // armed set in reverse stage order, and normal completion retires it by
  // transfer to the caller. Field/static initializer bodies remain excluded
  // until their construction schedules are staged the same way.
  return kind == MirBodyKind::Module || kind == MirBodyKind::Function ||
         kind == MirBodyKind::Constructor ||
         kind == MirBodyKind::FieldInitializers ||
         kind == MirBodyKind::Destructor || kind == MirBodyKind::Lambda ||
         kind == MirBodyKind::HostedStartup ||
         kind == MirBodyKind::ThreadLocalInitializer;
}

bool mirBodyRoutesFailureEdges(const MirBody &body) {
  if (!supportsMirFailureControlFlow(body.kind)) {
    return false;
  }
  if (body.kind != MirBodyKind::Constructor &&
      body.kind != MirBodyKind::FieldInitializers) {
    return true;
  }
  // A constructor that silently transfers any subobject into `this` without
  // arming rollback routes no defined-failure edges at all: an edge anywhere
  // in the body could not drain that subobject, so the whole body stays on
  // the compatibility failure authority instead of leaking through verified
  // MIR. Rollback retirement transfers are exempt; they end obligations the
  // failure edges already drained or the caller now owns.
  // A TransferOut is unarmed when its source is not a rollback obligation
  // and its instruction carries no ownership continuation: the rollback
  // retirement (rollback-kind source) and the typed-transfer form (a paired
  // event that targets a live local obligation) are exempt.
  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &instruction : block.instructions) {
      bool continuesOwnership = false;
      for (const MirLifecycleEvent &event : instruction.lifecycle) {
        continuesOwnership = continuesOwnership || event.target != 0;
      }
      if (continuesOwnership) {
        continue;
      }
      for (const MirLifecycleEvent &event : instruction.lifecycle) {
        if (event.kind != MirLifecycleEventKind::TransferOut) {
          continue;
        }
        // An ordered owned call argument retires its local staging obligation
        // because the callee owns that parameter before the invocation can
        // fail. It is not a transfer into `this`; the surrounding Construct
        // still has to arm the completed field subobject below. The ordinary
        // call-input/value-use verifiers prove the corresponding unique call.
        if (instruction.kind == MirInstructionKind::CallInput &&
            instruction.callInputRole == MirCallInputRole::Argument &&
            instruction.callInputKind == HirCallInputKind::MoveValue) {
          continue;
        }
        // The exact optional-storage construct consumes a prepared payload
        // into an already-live private storage subobject. The surrounding
        // field obligation was armed by its declaration initializer; this
        // transfer retires only the payload's call staging obligation and is
        // not an untracked transfer of a subobject into `this`.
        if (instruction.kind == MirInstructionKind::Call &&
            instruction.intrinsic == IntrinsicKind::OptionalStorageConstruct) {
          continue;
        }
        const MirDropObligation *source = body.findDropObligation(event.source);
        // Calls and selected constructors stage owning inputs until invocation,
        // then hand their prepared obligations to the callee. This is not
        // publication of a constructor subobject. Ordered-call verification
        // independently requires each transfer to belong to this exact
        // invocation and occur once, with caller cleanup retained until the
        // callee begins.
        if (source != nullptr &&
            source->kind == MirDropObligationKind::PreparedParameter &&
            (((instruction.kind == MirInstructionKind::Call ||
               (instruction.kind == MirInstructionKind::Construct &&
                instruction.constructorTarget &&
                instruction.constructorKind == ConstructorKind::Ordinary)) &&
              instruction.callSite != 0) ||
             // A base initializer hands its prepared parameters to the
             // selected base constructor as a construction does.
             (instruction.kind == MirInstructionKind::InitializeBase &&
              instruction.constructorTarget &&
              instruction.constructorInitializer != 0))) {
          continue;
        }
        // A completed owning result supplied directly as a by-value argument
        // hands its own value obligation to the same callee, without a
        // prepared-parameter shell or ordered call site. The dropped place is
        // exactly one of this invocation's value operands, so the callee owns
        // it before it can fail; this is not publication into `this` either.
        if (source != nullptr && source->kind == MirDropObligationKind::Value &&
            (instruction.kind == MirInstructionKind::Call ||
             (instruction.kind == MirInstructionKind::Construct &&
              instruction.constructorTarget &&
              instruction.constructorKind == ConstructorKind::Ordinary))) {
          const MirPlace *argument = body.findPlace(source->place);
          if (argument != nullptr &&
              argument->root == MirPlaceRootKind::Value &&
              argument->projections.empty() &&
              std::any_of(instruction.operands.begin(),
                          instruction.operands.end(),
                          [&](const MirOperand &operand) {
                            return operand.kind == MirOperandKind::Value &&
                                   operand.value == argument->value;
                          }))
            continue;
        }
        // This retirement publishes the allocation into its ordinary owner,
        // not into `this`. The independent allocation protocol and lifecycle
        // dataflow prove its unique construction-success continuation.
        if (source != nullptr &&
            source->kind == MirDropObligationKind::ObjectAllocation &&
            instruction.kind == MirInstructionKind::Lifecycle &&
            instruction.objectAllocation == source->id) {
          continue;
        }
        if (source != nullptr &&
            source->kind != MirDropObligationKind::ConstructionRollback) {
          return false;
        }
      }
    }
  }
  return true;
}

bool isStatePreservingOwnership(const OptionalPayload<OwnershipEvent> &event) {
  return !event ||
         (event->kind == OwnershipEventKind::Read &&
          event->before == OwnershipStateSet::Available &&
          event->after == OwnershipStateSet::Available && event->reachable);
}

bool requiresMirFailureControlFlow(const MirInstruction &instruction) {
  // A terminal allocation detector either completes this instruction or
  // aborts the process. It has no record handoff, cleanup successor or Invoke.
  if (!instruction.definedFailure.mayUnwind())
    return false;
  if (instruction.kind == MirInstructionKind::EnsureThreadLocal)
    return instruction.threadLocalStorage != 0 &&
           instruction.bodyTarget ==
               std::optional<MirBodyAddress>{
                   {.kind = MirBodyKind::ThreadLocalInitializer,
                    .owner = instruction.threadLocalStorage}} &&
           instruction.definedFailure.propagation ==
               FailurePropagationKind::BodyCall;
  // Forming a checked reference evaluates its indexed place without loading
  // the referent. Failure must propagate before any reference is published;
  // it is not a terminal containment boundary merely because it is a Borrow.
  if (instruction.kind == MirInstructionKind::Borrow && instruction.loan &&
      instruction.operands.size() == 1 && instruction.lifecycle.empty() &&
      !instruction.result && !instruction.destination &&
      (instruction.operands.front().kind == MirOperandKind::BorrowRead ||
       instruction.operands.front().kind == MirOperandKind::BorrowWrite) &&
      instruction.info.category == ValueCategory::Place &&
      instruction.definedFailure.propagation == FailurePropagationKind::None &&
      !instruction.definedFailure.localOrigins.empty() &&
      std::all_of(instruction.definedFailure.localOrigins.begin(),
                  instruction.definedFailure.localOrigins.end(),
                  [](const DefinedFailureOrigin &origin) {
                    return origin.outcomes ==
                           std::vector<DefinedFailureOutcome>{
                               {DefinedFailureCode::IndexOutOfBounds,
                                DefinedFailureDetail::FixedArray}};
                  }))
    return true;
  if (instruction.kind == MirInstructionKind::CleanupBeforeAssign)
    return !instruction.definedFailure.empty();
  if (instruction.kind == MirInstructionKind::InitializeBase) {
    return instruction.definedFailure.propagation ==
           FailurePropagationKind::Constructor;
  }
  if (instruction.kind == MirInstructionKind::AllocateObject) {
    return instruction.objectAllocation != 0 &&
           instruction.successResultDrop == instruction.objectAllocation &&
           !instruction.definedFailure.localOrigins.empty();
  }
  if (instruction.kind == MirInstructionKind::Drop &&
      instruction.definedFailure.localOrigins.empty() &&
      instruction.definedFailure.propagation ==
          FailurePropagationKind::Destructor &&
      instruction.destination && instruction.lifecycle.size() == 1 &&
      instruction.lifecycle.front().kind == MirLifecycleEventKind::Drop &&
      instruction.lifecycle.front().source != 0 &&
      instruction.lifecycle.front().target == 0) {
    return true;
  }
  // Most eligible instruction shapes are position-independent: a checked
  // scalar computation, load, or eligible ordinary call carries the same
  // Invoke/record/cleanup contract whether it is a full-expression root, a
  // nested call argument after prepared owners, or any other nested value
  // position. Failure routing reads the live temporary/scope state at the
  // instruction. Position also identifies the prepared-constructor and typed
  // thread-join contracts below; other construction destinations retain their
  // own publication rules.
  // A state-preserving read leaves nothing for a failure edge to unwind, so it
  // does not disqualify an otherwise eligible operation. Any event that moves,
  // reinitializes, or otherwise transitions ownership still does, because the
  // failure edge would have to restore the prior state.
  const bool statePreservingOwnership =
      isStatePreservingOwnership(instruction.ownership);
  // A checked assignment to a trivially destroyed place writes nothing when it
  // fails and runs no lifecycle event, so its failure edge needs only the
  // ordinary temporary and scope cleanup. This covers the narrowing compound
  // forms that keep a closed instruction because semantics folds their
  // arithmetic and conversion into one origin. An assignment that replaces an
  // owning value still needs the destination's own unwinding rule.
  // Ordinary source classes retain lexical-drop traits even when their
  // generated representation has no active cleanup. A bounds-only assignment
  // with no lifecycle transition still fails before committing anything. Its
  // failure edge is required independently of backend transfer eligibility;
  // owning replacements instead attach this origin to CleanupBeforeAssign.
  const bool checkedClassCommit =
      instruction.info.type.kind == SemanticType::Class &&
      instruction.operation == MirOperation::Assign &&
      instruction.definedFailure.propagation == FailurePropagationKind::None &&
      instruction.definedFailure.localOrigins.size() == 1 &&
      instruction.definedFailure.localOrigins.front().outcomes ==
          std::vector<DefinedFailureOutcome>{
              {DefinedFailureCode::IndexOutOfBounds,
               DefinedFailureDetail::FixedArray}};
  const bool trivialCommitDestination =
      instruction.kind == MirInstructionKind::Assign &&
      instruction.lifecycle.empty() &&
      (instruction.info.traits.drop == DropKind::Trivial ||
       checkedClassCommit) &&
      !instruction.info.traits.containsBorrowedState;
  const bool locallyFailingBorrowIntrinsic =
      (instruction.intrinsic == IntrinsicKind::OptionalStorageRead ||
       instruction.intrinsic == IntrinsicKind::OptionalStorageReadMut ||
       instruction.intrinsic == IntrinsicKind::UniqueOwnerBorrow ||
       instruction.intrinsic == IntrinsicKind::UniqueOwnerBorrowMut ||
       instruction.intrinsic == IntrinsicKind::SharedOwnerBorrow) &&
      !instruction.localFailureSites.empty() &&
      !instruction.definedFailure.localOrigins.empty();
  // A checked element write reinitializing an always-available trivially
  // destroyed place is equally state-preserving: the write helper leaves the
  // destination untouched when it fails, and the ownership state does not
  // transition (Available before and after), so the failure edge has nothing
  // to restore. Without this admission a dynamic fixed-array element write
  // keeps its failure sites but never receives the Invoke edge that consumes
  // the checked helper's status, silently dropping the defined
  // index_out_of_bounds failure that the matching read raises.
  const bool statePreservingReinitialize =
      trivialCommitDestination && instruction.ownership &&
      instruction.ownership->kind == OwnershipEventKind::Reinitialize &&
      instruction.ownership->before == OwnershipStateSet::Available &&
      instruction.ownership->after == OwnershipStateSet::Available &&
      instruction.ownership->reachable;
  const bool borrowedInvocation =
      instruction.kind == MirInstructionKind::Call ||
      (instruction.kind == MirInstructionKind::Construct &&
       instruction.constructorTarget &&
       instruction.constructorKind == ConstructorKind::Ordinary);
  const bool borrowedCallResult =
      borrowedInvocation && instruction.loan &&
      instruction.borrowOrigin != BorrowOriginKind::None &&
      !instruction.successResultDrop &&
      (instruction.definedFailure.propagation != FailurePropagationKind::None ||
       locallyFailingBorrowIntrinsic);
  const bool publishedBorrowedValueResult =
      borrowedInvocation && instruction.loan &&
      instruction.borrowOrigin != BorrowOriginKind::None &&
      instruction.successResultDrop && instruction.result &&
      instruction.info.category == ValueCategory::Value &&
      (instruction.info.traits.containsBorrowedState ||
       instruction.info.traits.drop == DropKind::Trivial) &&
      (instruction.definedFailure.propagation != FailurePropagationKind::None ||
       locallyFailingBorrowIntrinsic);
  const bool directInitializationResult =
      (instruction.kind == MirInstructionKind::Call ||
       instruction.kind == MirInstructionKind::Construct) &&
      instruction.successResultDestination && instruction.result &&
      !instruction.destination && !instruction.loan &&
      !instruction.successResultDrop &&
      instruction.info.traits.drop == DropKind::Lexical;
  if (instruction.definedFailure.empty() ||
      (instruction.destination && !trivialCommitDestination) ||
      (instruction.loan && !borrowedCallResult &&
       !publishedBorrowedValueResult) ||
      (!statePreservingOwnership && !statePreservingReinitialize) ||
      instruction.info.type.kind == SemanticType::Reference) {
    return false;
  }
  if (trivialCommitDestination) {
    return true;
  }
  if (instruction.kind == MirInstructionKind::Compute ||
      instruction.kind == MirInstructionKind::Load) {
    return instruction.info.traits.drop == DropKind::Trivial &&
           instruction.lifecycle.empty() &&
           (!instruction.successResultDrop ||
            (instruction.kind == MirInstructionKind::Compute &&
             instruction.result &&
             isPassiveScalarValueType(instruction.info.type)));
  }
  // A construction is an ordered invocation with the same failure shape as an
  // ordinary call: it may raise before producing anything, and its
  // cleanup-owning result must be initialized only on the success edge.
  if ((instruction.kind != MirInstructionKind::Call &&
       instruction.kind != MirInstructionKind::Construct) ||
      std::any_of(instruction.lifecycle.begin(), instruction.lifecycle.end(),
                  [](const MirLifecycleEvent &event) {
                    return event.kind != MirLifecycleEventKind::TransferOut;
                  })) {
    return false;
  }
  if (borrowedCallResult) {
    return true;
  }
  if (publishedBorrowedValueResult) {
    // A passive value's dynamic dependency is established by its exact loan,
    // not necessarily by type-level borrowed-state traits. Its materialized
    // lifetime, like an owning carrier's cleanup, starts only on success.
    return true;
  }
  if (directInitializationResult) {
    return true;
  }
  // A result that arms an obligation on the success edge is published only
  // there, whether it owns cleanup or is a passive value materialized in a
  // temporary slot for a borrow, such as a cleanup-free payload enum.
  if (instruction.successResultDrop) {
    return true;
  }
  // A class-valued call can lack a result-drop identity when it returns
  // directly or produces a cleanup-free value for a later consumer. Failure
  // still needs an Invoke in either position: no result exists until success,
  // and existing parameters/scopes must unwind before propagation. Storage
  // publication is independently owned by the result's consumer/obligation;
  // the failure edge must not depend on whether that consumer is a Return,
  // argument checkpoint, assignment, or discard.
  // Construction needs the same failure-before-publication rule even when
  // its class has no active cleanup. In particular, a constructor initializer
  // can publish such a result into a field without a drop obligation; that
  // does not make a failing constructor safe to invoke without an edge.
  // The consumer still owns publication, exactly as for a class-valued call.
  // A fixed array of such classes, like any other lexical call result, is
  // produced as one value and follows the same rule.
  if (instruction.result &&
      (instruction.kind == MirInstructionKind::Call ||
       instruction.info.type.kind == SemanticType::Class) &&
      instruction.info.traits.drop == DropKind::Lexical) {
    return true;
  }
  return instruction.info.traits.drop == DropKind::Trivial;
}

namespace {

[[nodiscard]] MirVerificationResult
verifyMirHostedStartupBodyStructure(const MirBody &body, std::size_t owner) {
  if (owner == 0 || body.entry == 0 || body.entry > body.blocks.size() ||
      body.returnType != SemanticType::Int32 ||
      body.placeDomain.snapshot == 0 || body.placeDomain.body == 0) {
    return failure(
        body, owner,
        "hosted-startup body identity or return contract is invalid");
  }
  if (!body.loans.empty() || !body.fullExpressions.empty() ||
      !body.programConstantSubstitutions.empty() ||
      !body.rangeIterations.empty()) {
    return failure(body, owner,
                   "hosted-startup body retains source-only tables");
  }

  const auto validValue = [&](MirValueId id) {
    return id != 0 && id <= body.values.size();
  };
  const auto validPlace = [&](MirPlaceId id) {
    return id != 0 && id <= body.places.size();
  };
  const auto validDrop = [&](MirDropObligationId id) {
    return id != 0 && id <= body.dropObligations.size();
  };
  const auto validFailureRecord = [&](MirFailureRecordId id) {
    return id != 0 && id <= body.failureRecords.size();
  };
  const auto validOperand = [&](const MirOperand &operand) {
    switch (operand.kind) {
    case MirOperandKind::Value:
      return validValue(operand.value) && operand.place == 0 &&
             operand.loan == 0 && !operand.literal &&
             body.values[operand.value - 1].info.type == operand.type;
    case MirOperandKind::Constant:
      return operand.value == 0 && operand.place == 0 && operand.loan == 0 &&
             operand.literal &&
             literalMatchesType(*operand.literal, operand.type);
    case MirOperandKind::Address:
    case MirOperandKind::Copy:
    case MirOperandKind::Move:
    case MirOperandKind::BorrowRead:
    case MirOperandKind::BorrowWrite:
      return operand.value == 0 && validPlace(operand.place) &&
             operand.loan == 0 && !operand.literal &&
             body.places[operand.place - 1].type == operand.type;
    case MirOperandKind::Loan:
      return false;
    }
    return false;
  };

  for (std::size_t index = 0; index < body.values.size(); ++index) {
    const MirValue &value = body.values[index];
    if (value.id != index + 1 || value.hostedStartupOperation == 0 ||
        value.sourceValue != 0 || value.info.type == SemanticType::Unknown ||
        value.info.traits != semanticTraits(value.info.type) ||
        value.definitionBlock == 0 ||
        value.definitionBlock > body.blocks.size() || value.definition == 0) {
      return failure(body, owner,
                     "hosted-startup value has invalid generated provenance");
    }
  }

  std::unordered_set<MirTemporaryId> temporaries;
  for (std::size_t index = 0; index < body.places.size(); ++index) {
    const MirPlace &place = body.places[index];
    const bool temporary = place.root == MirPlaceRootKind::Temporary;
    const bool value = place.root == MirPlaceRootKind::Value;
    if (place.id != index + 1 || place.hostedStartupOperation == 0 ||
        (!temporary && !value) || place.binding != 0 || place.symbol != 0 ||
        place.capture != 0 || place.loan != 0 ||
        (temporary != (place.temporary != 0)) ||
        (value != (place.value != 0)) ||
        (temporary && !temporaries.insert(place.temporary).second) ||
        (value && !validValue(place.value)) || !place.projections.empty() ||
        place.type == SemanticType::Unknown ||
        place.traits != semanticTraits(place.type) || place.sourceValue != 0 ||
        place.key || place.initiallyAvailable) {
      return failure(body, owner,
                     "hosted-startup place has invalid generated provenance");
    }
    if (value && body.values[place.value - 1].info.type != place.type) {
      return failure(body, owner,
                     "hosted-startup value place has a mismatched type");
    }
  }

  for (std::size_t index = 0; index < body.dropObligations.size(); ++index) {
    const MirDropObligation &drop = body.dropObligations[index];
    const MirPlace *place =
        validPlace(drop.place) ? &body.places[drop.place - 1] : nullptr;
    const MirValue *value = validValue(drop.generatedValue)
                                ? &body.values[drop.generatedValue - 1]
                                : nullptr;
    const bool valueKind = drop.kind == MirDropObligationKind::Value;
    const bool preparedKind =
        drop.kind == MirDropObligationKind::PreparedParameter;
    if (drop.id != index + 1 || drop.hostedStartupOperation == 0 ||
        drop.hirObligation != 0 || drop.constructionOrder != index + 1 ||
        (!valueKind && !preparedKind) || place == nullptr || value == nullptr ||
        drop.binding != 0 || drop.value != 0 || drop.hirFullExpression != 0 ||
        drop.fullExpression != 0 || drop.initiallyActive ||
        drop.dropType.type.kind != SemanticType::Class ||
        !drop.dropType.classInstance || drop.dropType.lambdaInstance ||
        !drop.dropType.requiresActiveCleanup ||
        place->type != drop.dropType.type || value->info.type != place->type ||
        (valueKind && (place->root != MirPlaceRootKind::Value ||
                       place->value != drop.generatedValue)) ||
        (preparedKind && place->root != MirPlaceRootKind::Temporary)) {
      return failure(
          body, owner,
          "hosted-startup drop has invalid generated ownership provenance");
    }
  }

  for (std::size_t index = 0; index < body.cleanupBoundaries.size(); ++index) {
    const MirCleanupBoundary &boundary = body.cleanupBoundaries[index];
    if (boundary.id != index + 1 || boundary.hostedStartupOperation == 0 ||
        boundary.kind != MirCleanupBoundaryKind::Failure ||
        boundary.obligations.empty() ||
        std::any_of(boundary.obligations.begin(), boundary.obligations.end(),
                    [&](MirDropObligationId obligation) {
                      return !validDrop(obligation);
                    })) {
      return failure(body, owner,
                     "hosted-startup failure boundary has invalid generated "
                     "provenance");
    }
  }
  for (std::size_t index = 0; index < body.failureRecords.size(); ++index) {
    const MirFailureRecord &record = body.failureRecords[index];
    if (record.id != index + 1 || record.hostedStartupOperation == 0 ||
        record.producerBlock == 0 ||
        record.producerBlock > body.blocks.size() ||
        record.producerInstruction == 0 || record.parameterBlock == 0 ||
        record.parameterBlock > body.blocks.size() ||
        record.producerBlock == record.parameterBlock) {
      return failure(body, owner,
                     "hosted-startup failure record has invalid generated "
                     "provenance");
    }
  }

  std::unordered_set<MirInstructionId> instructionIds;
  std::vector<std::size_t> definitions(body.values.size(), 0);
  std::vector<std::size_t> cleanupBoundaryMarkers(body.cleanupBoundaries.size(),
                                                  0);
  std::vector<std::size_t> failureParameters(body.failureRecords.size(), 0);
  std::vector<std::size_t> failureInvokes(body.failureRecords.size(), 0);
  std::vector<std::size_t> failureEndpoints(body.failureRecords.size(), 0);
  std::unordered_map<MirInstructionId, const MirInstruction *> instructions;
  std::unordered_map<MirInstructionId, MirBlockId> instructionBlocks;
  for (std::size_t blockIndex = 0; blockIndex < body.blocks.size();
       ++blockIndex) {
    const MirBlock &block = body.blocks[blockIndex];
    if (block.id != blockIndex + 1 || block.programInitializationStep != 0 ||
        !block.parameters.empty() ||
        (block.failureParameter != 0 &&
         !validFailureRecord(block.failureParameter)) ||
        (block.activeFailure != 0 &&
         !validFailureRecord(block.activeFailure)) ||
        (block.failureParameter != 0 && block.activeFailure == 0)) {
      return failure(body, owner,
                     "hosted-startup block has source or failure provenance",
                     block.id);
    }
    if (block.failureParameter != 0) {
      const MirFailureRecord &parameter =
          body.failureRecords[block.failureParameter - 1];
      if (parameter.parameterBlock != block.id) {
        return failure(body, owner,
                       "hosted-startup failure parameter names another block",
                       block.id);
      }
      ++failureParameters[block.failureParameter - 1];
    }
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.id == 0 ||
          !instructionIds.insert(instruction.id).second ||
          instruction.hostedStartupOperation == 0 ||
          instruction.hirValue != 0 || instruction.hirStatement != 0 ||
          instruction.callSite != 0 ||
          instruction.constructorInitializer != 0 ||
          instruction.unsafeOperation != UnsafeOperationKind::None ||
          instruction.rawMemoryAccess || instruction.loan ||
          instruction.borrowOrigin != BorrowOriginKind::None ||
          instruction.borrowArgument != 0 ||
          instruction.borrowAccess != AccessMode::ReadOnly ||
          !instruction.borrowArguments.empty() ||
          !instruction.borrowFields.empty() || instruction.borrowPlace ||
          instruction.literal ||
          instruction.literalProvenance != MirLiteralProvenance{} ||
          instruction.programConstantSubstitution || instruction.enumOwner ||
          instruction.enumValue || instruction.enumVariant ||
          instruction.payloadIndex ||
          instruction.intrinsic != IntrinsicKind::None ||
          instruction.synchronization != SynchronizationOperation{} ||
          !instruction.safetyDischarges.empty() ||
          instruction.dispatch != CallDispatch::Static ||
          instruction.dispatchOwner != SemanticType::Unknown ||
          instruction.lambdaTarget || !instruction.callableArguments.empty() ||
          instruction.callableBoundary || instruction.callableInvocation ||
          instruction.ownership || instruction.fullExpressionEnd != 0 ||
          (instruction.cleanupBoundaryEnd != 0 &&
           instruction.cleanupBoundaryEnd > body.cleanupBoundaries.size()) ||
          (instruction.kind != MirInstructionKind::CallBody &&
           instruction.bodyTarget) ||
          (instruction.kind == MirInstructionKind::CallBody &&
           !instruction.bodyTarget) ||
          (instruction.destination && !validPlace(*instruction.destination)) ||
          (instruction.result && !validValue(*instruction.result)) ||
          (instruction.receiver && !validOperand(*instruction.receiver)) ||
          std::any_of(instruction.operands.begin(), instruction.operands.end(),
                      [&](const MirOperand &operand) {
                        return !validOperand(operand);
                      }) ||
          (instruction.preparedParameterDrop &&
           !validDrop(*instruction.preparedParameterDrop)) ||
          (instruction.successResultDrop &&
           !validDrop(*instruction.successResultDrop)) ||
          instruction.successResultDestination ||
          instruction.objectAllocation != 0 ||
          instruction.localFailureSites.size() !=
              instruction.definedFailure.localOrigins.size() ||
          !validFailureInstructionShape(instruction)) {
        return failure(body, owner,
                       "hosted-startup instruction has invalid generated "
                       "shape or provenance",
                       block.id, instruction.id);
      }
      instructions.emplace(instruction.id, &instruction);
      instructionBlocks.emplace(instruction.id, block.id);
      if (instruction.cleanupBoundaryEnd != 0) {
        const MirCleanupBoundary &boundary =
            body.cleanupBoundaries[instruction.cleanupBoundaryEnd - 1];
        if (instruction.kind != MirInstructionKind::Lifecycle ||
            block.activeFailure == 0 ||
            boundary.kind != MirCleanupBoundaryKind::Failure) {
          return failure(body, owner,
                         "hosted-startup cleanup marker is attached to the "
                         "wrong generated control flow",
                         block.id, instruction.id);
        }
        ++cleanupBoundaryMarkers[instruction.cleanupBoundaryEnd - 1];
      }
      if (block.activeFailure != 0) {
        const bool failureDrop =
            instruction.kind == MirInstructionKind::Drop &&
            instruction.lifecycle.size() == 1 &&
            instruction.lifecycle.front().kind == MirLifecycleEventKind::Drop &&
            instruction.lifecycle.front().failureCleanup;
        const bool failureBoundary =
            instruction.kind == MirInstructionKind::Lifecycle &&
            instruction.cleanupBoundaryEnd != 0;
        // Native lifetime shutdown is a closed suffix, not arbitrary work in
        // a failure block. Program verification seals the C-thread target and
        // native-only recipes in addition to this body-local ordering proof.
        bool nativeShutdown = false;
        if (block.terminator.kind == MirTerminatorKind::ContainFailure &&
            !block.instructions.empty() &&
            block.instructions.back().kind ==
                MirInstructionKind::RetireProgramStorage) {
          auto suffix = block.instructions.rbegin();
          nativeShutdown = suffix->id == instruction.id;
          ++suffix;
          if (suffix != block.instructions.rend() &&
              suffix->kind == MirInstructionKind::Call &&
              suffix->functionTarget && suffix->definedFailure.empty() &&
              suffix->info.type == SemanticType::Void && !suffix->result &&
              suffix->operands.empty()) {
            nativeShutdown = nativeShutdown || suffix->id == instruction.id;
            ++suffix;
          }
          if (suffix != block.instructions.rend() &&
              suffix->kind == MirInstructionKind::DrainThreadLocals)
            nativeShutdown = nativeShutdown || suffix->id == instruction.id;
        }
        const bool hasSourceShutdown =
            std::any_of(block.instructions.begin(), block.instructions.end(),
                        [](const auto &candidate) {
                          return candidate.kind ==
                                 MirInstructionKind::CleanupProgramStorage;
                        });
        const bool sourceShutdown =
            hasSourceShutdown && instruction.hostedStartupOperation != 0 &&
            instruction.definedFailure.empty() &&
            (instruction.kind == MirInstructionKind::CleanupProgramStorage ||
             instruction.kind == MirInstructionKind::DrainThreadLocals ||
             (instruction.kind == MirInstructionKind::Call &&
              instruction.functionTarget &&
              instruction.info.type == SemanticType::Void &&
              !instruction.result && instruction.operands.empty()));
        if (!failureDrop && !failureBoundary && !nativeShutdown &&
            !sourceShutdown) {
          return failure(body, owner,
                         "hosted-startup active-failure block contains a "
                         "non-cleanup instruction",
                         block.id, instruction.id);
        }
      }
      for (const MirLifecycleEvent &event : instruction.lifecycle) {
        const bool source = event.source != 0;
        const bool target = event.target != 0;
        bool valid = !event.conditional;
        switch (event.kind) {
        case MirLifecycleEventKind::Initialize:
          valid = valid && !event.failureCleanup && !source && target;
          break;
        case MirLifecycleEventKind::Reparent:
          valid = valid && !event.failureCleanup && source && target &&
                  event.source != event.target;
          break;
        case MirLifecycleEventKind::TransferOut:
          valid = valid && !event.failureCleanup && source && !target;
          break;
        case MirLifecycleEventKind::Drop:
          valid = valid && source && !target &&
                  event.failureCleanup == (block.activeFailure != 0) &&
                  instruction.kind == MirInstructionKind::Drop &&
                  instruction.destination && validDrop(event.source) &&
                  body.dropObligations[event.source - 1].place ==
                      *instruction.destination;
          break;
        case MirLifecycleEventKind::Move:
        case MirLifecycleEventKind::Replace:
          valid = false;
          break;
        }
        if (!valid || (source && !validDrop(event.source)) ||
            (target && !validDrop(event.target))) {
          return failure(body, owner,
                         "hosted-startup lifecycle event is invalid", block.id,
                         instruction.id);
        }
      }
      if (instruction.result) {
        const MirValue &value = body.values[*instruction.result - 1];
        if (value.definitionBlock != block.id ||
            value.definition != instruction.id ||
            value.info != instruction.info) {
          return failure(body, owner,
                         "hosted-startup result does not match its value",
                         block.id, instruction.id);
        }
        ++definitions[*instruction.result - 1];
      }
    }

    const MirTerminator &terminator = block.terminator;
    const auto validTarget = [&](MirBlockId target) {
      return target != 0 && target <= body.blocks.size();
    };
    const bool validKind =
        (terminator.kind == MirTerminatorKind::Goto &&
         validTarget(terminator.target)) ||
        (terminator.kind == MirTerminatorKind::Branch &&
         validTarget(terminator.target) && validTarget(terminator.elseTarget) &&
         terminator.value && validOperand(*terminator.value) &&
         terminator.value->type == SemanticType::Bool) ||
        (terminator.kind == MirTerminatorKind::Return && terminator.value &&
         validOperand(*terminator.value) &&
         terminator.value->type == SemanticType::Int32) ||
        (terminator.kind == MirTerminatorKind::Invoke &&
         validTarget(terminator.target) && validTarget(terminator.elseTarget) &&
         terminator.target != terminator.elseTarget &&
         terminator.invokeInstruction != 0 &&
         validFailureRecord(terminator.failureRecord)) ||
        (terminator.kind == MirTerminatorKind::ContainFailure &&
         validFailureRecord(terminator.failureRecord)) ||
        (terminator.kind == MirTerminatorKind::TerminateCleanupFailure &&
         validFailureRecord(terminator.failureRecord));
    if (terminator.hostedStartupOperation == 0 || terminator.hirValue != 0 ||
        terminator.hirStatement != 0 || !validKind || terminator.returnLoan ||
        !terminator.targetArguments.empty() ||
        !terminator.elseArguments.empty() ||
        !terminator.switchTargets.empty() ||
        ((terminator.kind != MirTerminatorKind::Invoke) &&
         (!terminator.successLifecycle.empty() ||
          terminator.invokeInstruction != 0)) ||
        ((terminator.kind != MirTerminatorKind::Invoke &&
          terminator.kind != MirTerminatorKind::ContainFailure &&
          terminator.kind != MirTerminatorKind::TerminateCleanupFailure) &&
         terminator.failureRecord != 0)) {
      return failure(body, owner,
                     "hosted-startup terminator has invalid generated shape "
                     "or provenance",
                     block.id);
    }
    if (terminator.kind == MirTerminatorKind::Invoke) {
      const auto invocation = instructions.find(terminator.invokeInstruction);
      const MirFailureRecord &record =
          body.failureRecords[terminator.failureRecord - 1];
      const MirBlock &normal = body.blocks[terminator.target - 1];
      const MirBlock &failed = body.blocks[terminator.elseTarget - 1];
      const MirFailureRecordId expectedFailureActive =
          block.activeFailure == 0 ? terminator.failureRecord
                                   : block.activeFailure;
      const MirInstruction *producer =
          invocation == instructions.end() ? nullptr : invocation->second;
      const bool exactHostedFailureProducer =
          producer != nullptr && !producer->definedFailure.empty() &&
          ((producer->kind == MirInstructionKind::Load &&
            producer->definedFailure.propagation ==
                FailurePropagationKind::None) ||
           (producer->kind == MirInstructionKind::Compute &&
            producer->definedFailure.propagation ==
                FailurePropagationKind::None) ||
           (producer->kind == MirInstructionKind::Call &&
            producer->definedFailure.propagation ==
                FailurePropagationKind::DirectCall) ||
           (producer->kind == MirInstructionKind::Construct &&
            producer->definedFailure.propagation ==
                FailurePropagationKind::Constructor) ||
           (producer->kind == MirInstructionKind::CallBody &&
            producer->definedFailure.propagation ==
                FailurePropagationKind::BodyCall) ||
           ((producer->kind == MirInstructionKind::CleanupProgramStorage ||
             producer->kind == MirInstructionKind::DrainThreadLocals) &&
            producer->definedFailure.propagation ==
                FailurePropagationKind::Destructor) ||
           (block.activeFailure != 0 &&
            producer->kind == MirInstructionKind::Drop &&
            producer->definedFailure.propagation ==
                FailurePropagationKind::Destructor));
      const bool exactSuccessLifecycle =
          producer != nullptr && producer->successResultDrop
              ? terminator.successLifecycle.size() == 1 &&
                    terminator.successLifecycle.front().kind ==
                        MirLifecycleEventKind::Initialize &&
                    terminator.successLifecycle.front().source == 0 &&
                    terminator.successLifecycle.front().target ==
                        *producer->successResultDrop &&
                    !terminator.successLifecycle.front().conditional &&
                    !terminator.successLifecycle.front().failureCleanup
              : terminator.successLifecycle.empty();
      if (producer == nullptr ||
          instructionBlocks[terminator.invokeInstruction] != block.id ||
          block.instructions.empty() ||
          block.instructions.back().id != terminator.invokeInstruction ||
          !exactHostedFailureProducer || record.producerBlock != block.id ||
          record.producerInstruction != terminator.invokeInstruction ||
          record.parameterBlock != terminator.elseTarget ||
          normal.failureParameter != 0 ||
          normal.activeFailure != block.activeFailure ||
          failed.failureParameter != terminator.failureRecord ||
          failed.activeFailure != expectedFailureActive ||
          terminator.failureRecord == block.activeFailure || terminator.value ||
          !exactSuccessLifecycle) {
        return failure(body, owner,
                       "hosted-startup invoke does not match its exact "
                       "generated record or successors",
                       block.id, terminator.invokeInstruction);
      }
      ++failureInvokes[terminator.failureRecord - 1];
    }
    const bool emptyFailureEndpoint =
        terminator.invokeInstruction == 0 && !terminator.value &&
        terminator.target == 0 && terminator.elseTarget == 0 &&
        terminator.switchTargets.empty() && terminator.successLifecycle.empty();
    if (terminator.kind == MirTerminatorKind::ContainFailure) {
      if (block.activeFailure == 0 ||
          block.activeFailure != terminator.failureRecord ||
          !emptyFailureEndpoint) {
        return failure(body, owner,
                       "hosted-startup containment does not consume its "
                       "exact primary record",
                       block.id);
      }
      ++failureEndpoints[terminator.failureRecord - 1];
    }
    if (terminator.kind == MirTerminatorKind::TerminateCleanupFailure) {
      if (block.activeFailure == 0 || block.failureParameter == 0 ||
          block.failureParameter != terminator.failureRecord ||
          block.activeFailure == terminator.failureRecord ||
          !block.instructions.empty() || !emptyFailureEndpoint) {
        return failure(body, owner,
                       "hosted-startup cleanup secondary does not terminate "
                       "immediately",
                       block.id);
      }
      ++failureEndpoints[terminator.failureRecord - 1];
    }
  }

  if (instructionIds.size() != body.instructionCount()) {
    return failure(body, owner,
                   "hosted-startup instruction identities are not unique");
  }
  for (MirInstructionId id = 1; id <= body.instructionCount(); ++id) {
    if (!instructionIds.contains(id)) {
      return failure(body, owner,
                     "hosted-startup instruction identities are not dense");
    }
  }

  std::vector<std::size_t> failurePredecessors(body.failureRecords.size(), 0);
  for (const MirBlock &block : body.blocks) {
    if (block.activeFailure != 0 &&
        block.terminator.kind != MirTerminatorKind::Goto &&
        block.terminator.kind != MirTerminatorKind::Invoke &&
        block.terminator.kind != MirTerminatorKind::ContainFailure &&
        block.terminator.kind != MirTerminatorKind::TerminateCleanupFailure) {
      return failure(body, owner,
                     "hosted-startup active-failure path bypasses its exact "
                     "terminal endpoint",
                     block.id);
    }
    for (const MirBlockId successor : successors(block.terminator)) {
      const MirBlock &target = body.blocks[successor - 1];
      const bool invokeFailure =
          block.terminator.kind == MirTerminatorKind::Invoke &&
          block.terminator.elseTarget == successor;
      const MirFailureRecordId expectedActive =
          invokeFailure
              ? (block.activeFailure == 0 ? block.terminator.failureRecord
                                          : block.activeFailure)
              : block.activeFailure;
      if (target.activeFailure != expectedActive ||
          (!invokeFailure && target.failureParameter != 0)) {
        return failure(body, owner,
                       "hosted-startup edge does not preserve exact active "
                       "failure state",
                       successor);
      }
      if (target.failureParameter != 0) {
        if (!invokeFailure ||
            block.terminator.failureRecord != target.failureParameter) {
          return failure(body, owner,
                         "hosted-startup failure parameter has a non-failure "
                         "predecessor",
                         successor);
        }
        ++failurePredecessors[target.failureParameter - 1];
      }
    }
  }

  for (const MirFailureRecord &record : body.failureRecords) {
    // The generated hosted boundary keeps one unshared cleanup schedule per
    // contained failure; it never shares a cleanup continuation.
    if (record.kind != MirFailureRecordKind::Producer) {
      return failure(body, owner,
                     "hosted-startup failure record is not an exact producer",
                     record.parameterBlock);
    }
    const MirBlock *parameter = body.findBlock(record.parameterBlock);
    if (parameter == nullptr) {
      continue;
    }
    const bool primary = parameter->activeFailure == record.id;
    if (!primary) {
      const MirBlock *producer = body.findBlock(record.producerBlock);
      if (parameter->failureParameter != record.id ||
          parameter->activeFailure == 0 ||
          parameter->activeFailure == record.id || producer == nullptr ||
          producer->activeFailure != parameter->activeFailure ||
          !parameter->instructions.empty() ||
          parameter->terminator.kind !=
              MirTerminatorKind::TerminateCleanupFailure ||
          parameter->terminator.failureRecord != record.id) {
        return failure(body, owner,
                       "hosted-startup secondary failure is not the first "
                       "cleanup failure or does not terminate immediately",
                       parameter->id);
      }
      continue;
    }

    const MirBlock *cursor = parameter;
    std::unordered_set<MirBlockId> chain;
    std::size_t previousOrder = std::numeric_limits<std::size_t>::max();
    while (true) {
      if (cursor == nullptr || cursor->activeFailure != record.id ||
          !chain.insert(cursor->id).second ||
          (cursor->failureParameter != 0 &&
           cursor->failureParameter != record.id)) {
        return failure(body, owner,
                       "hosted-startup primary cleanup is cyclic or changes "
                       "its active record",
                       cursor == nullptr ? 0 : cursor->id);
      }
      for (const MirInstruction &instruction : cursor->instructions) {
        if (instruction.kind != MirInstructionKind::Drop ||
            instruction.lifecycle.size() != 1 ||
            !instruction.lifecycle.front().failureCleanup) {
          continue;
        }
        const MirDropObligation *drop =
            body.findDropObligation(instruction.lifecycle.front().source);
        if (drop == nullptr || drop->constructionOrder >= previousOrder) {
          return failure(body, owner,
                         "hosted-startup failure cleanup is not globally in "
                         "reverse construction order",
                         cursor->id, instruction.id);
        }
        previousOrder = drop->constructionOrder;
      }
      if (cursor->terminator.kind == MirTerminatorKind::ContainFailure) {
        if (cursor->terminator.failureRecord != record.id) {
          return failure(body, owner,
                         "hosted-startup primary cleanup contains another "
                         "record",
                         cursor->id);
        }
        break;
      }
      if (cursor->terminator.kind == MirTerminatorKind::Goto) {
        cursor = body.findBlock(cursor->terminator.target);
        continue;
      }
      if (cursor->terminator.kind == MirTerminatorKind::Invoke) {
        const MirBlock *secondary =
            body.findBlock(cursor->terminator.elseTarget);
        if (secondary == nullptr || secondary->activeFailure != record.id ||
            secondary->failureParameter != cursor->terminator.failureRecord ||
            secondary->failureParameter == record.id ||
            !secondary->instructions.empty() ||
            secondary->terminator.kind !=
                MirTerminatorKind::TerminateCleanupFailure ||
            secondary->terminator.failureRecord !=
                secondary->failureParameter) {
          return failure(body, owner,
                         "hosted-startup fallible cleanup does not route its "
                         "secondary directly to emergency termination",
                         cursor->id, cursor->terminator.invokeInstruction);
        }
        cursor = body.findBlock(cursor->terminator.target);
        continue;
      }
      return failure(body, owner,
                     "hosted-startup primary cleanup bypasses containment",
                     cursor->id);
    }
    for (const MirBlock &candidate : body.blocks) {
      const bool primaryState = candidate.activeFailure == record.id &&
                                (candidate.failureParameter == 0 ||
                                 candidate.failureParameter == record.id);
      if (primaryState && !chain.contains(candidate.id)) {
        return failure(body, owner,
                       "hosted-startup primary cleanup block is disconnected",
                       candidate.id);
      }
    }
  }

  for (std::size_t index = 0; index < body.failureRecords.size(); ++index) {
    if (failureParameters[index] != 1 || failureInvokes[index] != 1 ||
        failurePredecessors[index] != 1 || failureEndpoints[index] != 1) {
      return failure(body, owner,
                     "hosted-startup failure record lacks one exact invoke, "
                     "parameter, predecessor, or endpoint");
    }
  }

  const MirBlockPredecessors predecessors = blockPredecessors(body);
  std::unordered_map<MirInstructionId, std::size_t> failureDropCoverage;
  for (const MirBlock &block : body.blocks) {
    for (std::size_t markerIndex = 0; markerIndex < block.instructions.size();
         ++markerIndex) {
      const MirInstruction &marker = block.instructions[markerIndex];
      if (marker.cleanupBoundaryEnd == 0) {
        continue;
      }
      const MirCleanupBoundary &boundary =
          body.cleanupBoundaries[marker.cleanupBoundaryEnd - 1];
      std::vector<const MirInstruction *> reversed;
      const MirBlock *cursor = &block;
      std::size_t cursorIndex = markerIndex;
      std::unordered_set<MirBlockId> visited;
      while (reversed.size() < boundary.obligations.size()) {
        if (!visited.insert(cursor->id).second) {
          break;
        }
        while (cursorIndex != 0 &&
               reversed.size() < boundary.obligations.size()) {
          const MirInstruction &candidate =
              cursor->instructions[cursorIndex - 1];
          if (candidate.kind != MirInstructionKind::Drop) {
            break;
          }
          reversed.push_back(&candidate);
          --cursorIndex;
        }
        if (reversed.size() == boundary.obligations.size()) {
          break;
        }
        if (cursorIndex != 0) {
          break;
        }
        const MirBlock *predecessor =
            soleInvokePredecessor(predecessors, *cursor);
        if (predecessor == nullptr) {
          break;
        }
        cursor = predecessor;
        cursorIndex = cursor->instructions.size();
      }
      std::reverse(reversed.begin(), reversed.end());
      if (reversed.size() != boundary.obligations.size()) {
        return failure(body, owner,
                       "hosted-startup failure cleanup is not connected to "
                       "its boundary marker",
                       block.id, marker.id);
      }
      for (std::size_t index = 0; index < reversed.size(); ++index) {
        const MirInstruction &drop = *reversed[index];
        if (drop.lifecycle.size() != 1 ||
            drop.lifecycle.front().kind != MirLifecycleEventKind::Drop ||
            !drop.lifecycle.front().failureCleanup ||
            drop.lifecycle.front().source != boundary.obligations[index]) {
          return failure(body, owner,
                         "hosted-startup failure boundary does not name its "
                         "exact drop sequence",
                         block.id, drop.id);
        }
        ++failureDropCoverage[drop.id];
      }
    }
  }
  if (std::any_of(cleanupBoundaryMarkers.begin(), cleanupBoundaryMarkers.end(),
                  [](std::size_t count) { return count != 1; })) {
    return failure(body, owner,
                   "hosted-startup cleanup boundary lacks one exact marker");
  }
  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.kind == MirInstructionKind::Drop &&
          instruction.lifecycle.size() == 1 &&
          instruction.lifecycle.front().failureCleanup &&
          failureDropCoverage[instruction.id] != 1) {
        return failure(body, owner,
                       "hosted-startup failure drop is not covered exactly "
                       "once",
                       block.id, instruction.id);
      }
    }
  }

  if (std::any_of(definitions.begin(), definitions.end(),
                  [](std::size_t count) { return count != 1; })) {
    return failure(body, owner,
                   "hosted-startup value lacks one exact definition");
  }
  const std::vector<bool> reachable = reachableBlocks(body);
  for (std::size_t index = 0; index < body.blocks.size(); ++index) {
    if (!reachable[index] || body.blocks[index].reachable != reachable[index]) {
      return failure(body, owner,
                     "hosted-startup reachability inventory is invalid",
                     body.blocks[index].id);
    }
  }
  MirBody indexed = body;
  if (!rebuildMirValueUses(indexed) || indexed.valueUses != body.valueUses) {
    return failure(body, owner,
                   "hosted-startup value-use inventory is invalid");
  }
  if (MirVerificationResult lifecycle = verifyMirLifecycleFlow(body, owner);
      !lifecycle.valid()) {
    return lifecycle;
  }
  return {};
}

[[nodiscard]] bool bodyHasHostedStartupProvenance(const MirBody &body) {
  return std::any_of(body.cleanupBoundaries.begin(),
                     body.cleanupBoundaries.end(),
                     [](const MirCleanupBoundary &boundary) {
                       return boundary.hostedStartupOperation != 0;
                     }) ||
         std::any_of(body.failureRecords.begin(), body.failureRecords.end(),
                     [](const MirFailureRecord &record) {
                       return record.hostedStartupOperation != 0;
                     }) ||
         std::any_of(body.places.begin(), body.places.end(),
                     [](const MirPlace &place) {
                       return place.hostedStartupOperation != 0;
                     }) ||
         std::any_of(body.dropObligations.begin(), body.dropObligations.end(),
                     [](const MirDropObligation &drop) {
                       return drop.hostedStartupOperation != 0 ||
                              drop.generatedValue != 0;
                     }) ||
         std::any_of(body.values.begin(), body.values.end(),
                     [](const MirValue &value) {
                       return value.hostedStartupOperation != 0;
                     }) ||
         std::any_of(
             body.blocks.begin(), body.blocks.end(), [](const MirBlock &block) {
               return block.terminator.hostedStartupOperation != 0 ||
                      std::any_of(
                          block.instructions.begin(), block.instructions.end(),
                          [](const MirInstruction &instruction) {
                            return instruction.hostedStartupOperation != 0 ||
                                   instruction.kind ==
                                       MirInstructionKind::CallBody ||
                                   (instruction.bodyTarget.has_value() &&
                                    instruction.kind !=
                                        MirInstructionKind::EnsureThreadLocal);
                          });
             });
}

[[nodiscard]] MirVerificationResult
verifyMirRangeIterations(const MirBody &body, std::size_t owner) {
  const std::optional<MirDominanceInfo> dominance = computeMirDominance(body);
  if (!dominance) {
    return failure(body, owner,
                   "range iteration inventory has an invalid body CFG");
  }
  std::unordered_set<HirStatementId> sourceRanges;
  // A readonly element plan may share the mutable result loan of a call that
  // selected mutable access (`mut T&`); that call, not the loan's own access
  // field, is the witness. A widened local or readonly result loan is not.
  const auto mutableCallResult = [&](const MirLoan *loan) {
    if (loan == nullptr || loan->kind != MirLoanKind::CallResult ||
        loan->access != AccessMode::Mutable)
      return false;
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions)
        if (instruction.kind == MirInstructionKind::Call && instruction.loan &&
            *instruction.loan == loan->id)
          return instruction.borrowAccess == AccessMode::Mutable;
    return false;
  };
  for (std::size_t index = 0; index < body.rangeIterations.size(); ++index) {
    const MirRangeIteration &range = body.rangeIterations[index];
    const MirPlace *ownerPlace = body.findPlace(range.owner);
    const MirPlace *rangePlace = body.findPlace(range.rangeCarrier);
    const MirPlace *iteratorPlace = body.findPlace(range.iterator);
    const MirPlace *sentinelPlace = body.findPlace(range.sentinel);
    const MirPlace *elementPlace = body.findPlace(range.element);
    const MirPlace *elementOwner = body.findPlace(range.elementOwner);
    const MirLoan *rangeLoan = body.findLoan(range.rangeLoan);
    const MirLoan *elementLoan = body.findLoan(range.elementLoan);
    const MirLoan *elementOwnerLoan = body.findLoan(range.elementOwnerLoan);
    const MirBlock *conditionEntry = body.findBlock(range.conditionEntryBlock);
    const MirBlock *condition = body.findBlock(range.conditionBlock);
    const MirBlock *bodyBlock = body.findBlock(range.bodyBlock);
    const MirBlock *increment = body.findBlock(range.incrementBlock);
    const MirBlock *cleanup = body.findBlock(range.cleanupBlock);
    const MirBlock *exit = body.findBlock(range.exitBlock);
    if (range.strategy == RangeIterationStrategy::Consuming) {
      const auto *take = linearValueDefinition(body, range.elementAccessValue);
      const auto *test =
          condition && condition->terminator.value &&
                  condition->terminator.value->kind == MirOperandKind::Value
              ? linearValueDefinition(body, condition->terminator.value->value)
              : nullptr;
      const auto receiverIsCursor = [&](const MirInstruction *call,
                                        bool write) {
        if (!call || call->kind != MirInstructionKind::Call ||
            !call->receiver || !call->parameterTypes.empty() ||
            !call->operands.empty())
          return false;
        MirOperand receiver = *call->receiver;
        if (receiver.kind == MirOperandKind::Value) {
          const auto *stage = linearValueDefinition(body, receiver.value);
          if (!stage || stage->kind != MirInstructionKind::CallInput ||
              stage->callSite != call->callSite ||
              stage->callInputRole != MirCallInputRole::Receiver ||
              stage->callInputKind != (write ? HirCallInputKind::MutableBorrow
                                             : HirCallInputKind::ReadBorrow) ||
              stage->operands.size() != 1)
            return false;
          receiver = stage->operands.front();
        }
        const auto *place = body.findPlace(receiver.place);
        return receiver.kind == (write ? MirOperandKind::BorrowWrite
                                       : MirOperandKind::BorrowRead) &&
               iteratorPlace && place &&
               place->root == MirPlaceRootKind::Binding &&
               place->binding == iteratorPlace->binding &&
               place->projections.empty();
      };
      const auto initializer =
          [&](MirPlaceId destination) -> const MirInstruction * {
        const MirInstruction *found = nullptr;
        for (const auto &block : body.blocks)
          for (const auto &instruction : block.instructions)
            if (instruction.kind == MirInstructionKind::Initialize &&
                instruction.destination == destination) {
              if (found)
                return nullptr;
              found = &instruction;
            }
        return found;
      };
      const auto *cursorInit = initializer(range.iterator);
      const auto *move =
          cursorInit && cursorInit->operands.size() == 1 &&
                  cursorInit->operands.front().kind == MirOperandKind::Value
              ? linearValueDefinition(body, cursorInit->operands.front().value)
              : nullptr;
      const auto *movedPlace =
          move && move->operands.size() == 1
              ? body.findPlace(move->operands.front().place)
              : nullptr;
      const auto *elementInit = initializer(range.element);
      const auto originatesAtTake = [&](MirOperand value) {
        // Ordinary scalar conversion is permitted by the written value binding.
        for (std::size_t depth = 0; depth < body.values.size(); ++depth) {
          if (value.kind == MirOperandKind::Value) {
            if (value.value == range.elementAccessValue)
              return true;
            const auto *conversion = linearValueDefinition(body, value.value);
            if (!conversion ||
                conversion->kind != MirInstructionKind::Compute ||
                conversion->operation != MirOperation::Convert ||
                conversion->operands.size() != 1)
              return false;
            value = conversion->operands.front();
          } else {
            const auto *place = body.findPlace(value.place);
            return value.kind == MirOperandKind::Move && place &&
                   place->sourceValue == range.elementAccessSource &&
                   place->projections.empty();
          }
        }
        return false;
      };
      if (range.id != index + 1 || range.hirStatement == 0 ||
          !sourceRanges.insert(range.hirStatement).second ||
          range.coreLoop == 0 || !ownerPlace || !iteratorPlace ||
          !elementPlace || !conditionEntry || !condition || !bodyBlock ||
          !increment || !cleanup || !exit ||
          ownerPlace->type != range.rangeType ||
          iteratorPlace->type != range.iteratorType ||
          ownerPlace->type != iteratorPlace->type ||
          iteratorPlace->access != AccessMode::Mutable ||
          elementPlace->type != range.elementType ||
          elementPlace->type.kind == SemanticType::Reference ||
          ownerPlace->type.kind == SemanticType::Reference ||
          ownerPlace->traits.containsBorrowedState ||
          elementPlace->traits.containsBorrowedState ||
          range.owner == range.iterator || range.owner == range.element ||
          range.iterator == range.element || !cursorInit || !move ||
          move->kind != MirInstructionKind::Move || !movedPlace ||
          move->operands.front().kind != MirOperandKind::Move ||
          movedPlace->root != MirPlaceRootKind::Binding ||
          movedPlace->binding != ownerPlace->binding ||
          !movedPlace->projections.empty() || !receiverIsCursor(test, false) ||
          !receiverIsCursor(take, true) ||
          test->info.type != SemanticType::Bool ||
          take->hirValue != range.elementAccessSource ||
          take->info.category != ValueCategory::Value ||
          take->info.type.kind == SemanticType::Reference ||
          take->info.traits.containsBorrowedState || !elementInit ||
          elementInit->operands.size() != 1 ||
          !originatesAtTake(elementInit->operands.front()) ||
          !range.ownsRangeTemporary || range.rangeCarrier != 0 ||
          range.sentinel != 0 || range.rangeLoan != 0 ||
          range.elementLoan != 0 || range.elementOwner != 0 ||
          range.elementOwnerLoan != 0 || range.materializesElementValue ||
          range.endpointParking || range.dereferenceFunction == 0 ||
          condition->terminator.kind != MirTerminatorKind::Branch ||
          condition->terminator.target != range.bodyBlock ||
          condition->terminator.elseTarget != range.cleanupBlock ||
          increment->terminator.kind != MirTerminatorKind::Goto ||
          increment->terminator.target != range.conditionEntryBlock ||
          cleanup->terminator.kind != MirTerminatorKind::Goto ||
          cleanup->terminator.target != range.exitBlock) {
        return failure(
            body, owner,
            "consuming range lost its owned cursor/value control flow");
      }
      continue;
    }
    if (range.id != index + 1 || range.hirStatement == 0 ||
        !sourceRanges.insert(range.hirStatement).second ||
        range.coreLoop == 0 || ownerPlace == nullptr || rangePlace == nullptr ||
        iteratorPlace == nullptr || sentinelPlace == nullptr ||
        elementPlace == nullptr || rangeLoan == nullptr ||
        conditionEntry == nullptr || condition == nullptr ||
        bodyBlock == nullptr || increment == nullptr || cleanup == nullptr ||
        exit == nullptr) {
      return failure(body, owner,
                     "range iteration inventory contains an invalid identity");
    }
    const auto carries = [](const MirLoan &loan, HirBindingId binding) {
      return binding != 0 &&
             std::find(loan.carriers.begin(), loan.carriers.end(), binding) !=
                 loan.carriers.end();
    };
    // A read-only value yield whose borrowed state lies in the cursor's
    // stored regions retains its own Stored loan on an external owner the
    // cursor already protects, never the cursor or the range shell, so
    // advancing the cursor cannot invalidate it.
    const auto cursorProtects = [&](MirPlaceId source) {
      return source != 0 &&
             std::any_of(body.loans.begin(), body.loans.end(),
                         [&](const MirLoan &loan) {
                           return loan.id != range.rangeLoan &&
                                  loan.kind == MirLoanKind::Stored &&
                                  carries(loan, iteratorPlace->binding) &&
                                  loan.protectsSource(source);
                         });
    };
    const auto cursorRegionLoan = [&](const MirLoan *loan) {
      return range.elementBorrowsCursorRegions &&
             range.strategy == RangeIterationStrategy::Structural &&
             range.elementAccess == AccessMode::ReadOnly && loan != nullptr &&
             loan->id != range.rangeLoan && loan->kind == MirLoanKind::Stored &&
             loan->parent == 0 && !loan->entry && !loan->escapes &&
             loan->access == AccessMode::ReadOnly &&
             loan->producedBy == range.elementAccessSource &&
             !mirCanonicalPlaceContains(body, range.iterator, loan->source) &&
             cursorProtects(loan->source) &&
             std::all_of(loan->additionalDependencies.begin(),
                         loan->additionalDependencies.end(),
                         [&](const MirLoanDependency &dependency) {
                           return dependency.source == 0 ||
                                  cursorProtects(dependency.source);
                         });
    };
    if (range.elementBorrowsCursorRegions &&
        (range.strategy != RangeIterationStrategy::Structural ||
         range.elementAccess != AccessMode::ReadOnly))
      return failure(body, owner,
                     "cursor-region range element must be a read-only "
                     "structural yield");
    if (range.disjointElements &&
        (range.strategy == RangeIterationStrategy::Consuming ||
         range.elementAccess != AccessMode::Mutable))
      return failure(body, owner,
                     "disjoint range elements must be mutable loans");
    if (range.elementOwner == 0) {
      if (range.elementOwnerStatement != 0 || range.elementOwnerLoan != 0 ||
          range.elementAccessValue != 0 || range.materializesElementValue ||
          range.elementOwnerDrop != 0 || range.elementSourceDrop != 0)
        return failure(body, owner,
                       "unstaged range element carries materialization facts");
    } else {
      if (!elementOwner || range.elementOwnerStatement == 0 ||
          elementOwner->root != MirPlaceRootKind::Binding ||
          elementOwner->binding == 0 || !elementOwner->projections.empty() ||
          elementOwner->initiallyAvailable ||
          elementOwner->access != AccessMode::ReadOnly ||
          elementOwner->id == range.owner ||
          elementOwner->id == range.rangeCarrier ||
          elementOwner->id == range.iterator ||
          elementOwner->id == range.sentinel ||
          elementOwner->id == range.element)
        return failure(body, owner,
                       "range element staging has no distinct readonly "
                       "iteration-local binding");
      if (!range.materializesElementValue) {
        if (range.elementAccessValue != 0 || range.elementOwnerDrop != 0 ||
            range.elementSourceDrop != 0 ||
            elementOwner->type !=
                SemanticType::referenceTo(range.elementType,
                                          AccessMode::ReadOnly) ||
            !elementOwnerLoan || elementOwnerLoan->entry ||
            elementOwnerLoan->escapes ||
            // The readonly alias may share the range family's mutable call
            // result loan; its own place and type are readonly above.
            (elementOwnerLoan->access != AccessMode::ReadOnly &&
             !(elementOwnerLoan->id == range.rangeLoan &&
               mutableCallResult(elementOwnerLoan))) ||
            !carries(*elementOwnerLoan, elementOwner->binding) ||
            !elementLoan || elementLoan->id != elementOwnerLoan->id)
          return failure(body, owner,
                         "reference-yield range staging changed its exact "
                         "alias, producer or checked dependency");
      } else {
        const auto *access = body.findValue(range.elementAccessValue);
        const MirInstruction *producer = nullptr;
        const MirInstruction *initialize = nullptr;
        const MirInstruction *receiverStage = nullptr;
        const MirBlock *initializationBlock = nullptr;
        bool ambiguousInitialization = false;
        for (const auto &block : body.blocks)
          for (const auto &instruction : block.instructions) {
            if (access && instruction.id == access->definition)
              producer = &instruction;
            if (instruction.destination == elementOwner->id &&
                instruction.kind == MirInstructionKind::Initialize) {
              ambiguousInitialization |= initialize != nullptr;
              initialize = &instruction;
              initializationBlock = &block;
            }
          }
        const auto *receiverValue =
            producer && producer->receiver &&
                    producer->receiver->kind == MirOperandKind::Value
                ? body.findValue(producer->receiver->value)
                : nullptr;
        if (receiverValue)
          for (const auto &block : body.blocks)
            for (const auto &instruction : block.instructions)
              if (instruction.id == receiverValue->definition)
                receiverStage = &instruction;
        const auto *receiverPlace =
            receiverStage && receiverStage->operands.size() == 1
                ? body.findPlace(receiverStage->operands.front().place)
            : producer && producer->receiver &&
                    producer->receiver->kind == MirOperandKind::BorrowRead
                ? body.findPlace(producer->receiver->place)
                : nullptr;
        const bool exactReceiver =
            receiverPlace && receiverPlace->root == MirPlaceRootKind::Binding &&
            receiverPlace->binding == iteratorPlace->binding &&
            receiverPlace->projections.empty() &&
            ((!receiverStage && producer && producer->callSite == 0 &&
              producer->receiver->kind == MirOperandKind::BorrowRead) ||
             (receiverStage &&
              receiverStage->kind == MirInstructionKind::CallInput &&
              receiverStage->callSite == producer->callSite &&
              receiverStage->callInputRole == MirCallInputRole::Receiver &&
              receiverStage->callInputKind == HirCallInputKind::ReadBorrow &&
              receiverStage->operands.size() == 1 &&
              receiverStage->operands.front().kind ==
                  MirOperandKind::BorrowRead));
        const auto *ownedDrop = body.findDropObligation(range.elementOwnerDrop);
        const auto *sourceDrop =
            body.findDropObligation(range.elementSourceDrop);
        const auto *sourcePlace =
            initialize && initialize->operands.size() == 1
                ? body.findPlace(initialize->operands.front().place)
                : nullptr;
        const bool exactOperand =
            initialize && initialize->operands.size() == 1 &&
            ((initialize->operands.front().kind == MirOperandKind::Value &&
              initialize->operands.front().value == range.elementAccessValue) ||
             ((initialize->operands.front().kind == MirOperandKind::Copy ||
               initialize->operands.front().kind == MirOperandKind::Move) &&
              sourcePlace &&
              sourcePlace->sourceValue == range.elementAccessSource &&
              sourcePlace->type == range.elementType));
        const bool exactDropTransfer =
            elementOwner->traits.drop == DropKind::Trivial
                ? range.elementOwnerDrop == 0 && range.elementSourceDrop == 0 &&
                      initialize && initialize->lifecycle.empty()
                : ownedDrop && initialize &&
                      ownedDrop->kind == MirDropObligationKind::Binding &&
                      ownedDrop->binding == elementOwner->binding &&
                      ownedDrop->place == elementOwner->id &&
                      ownedDrop->dropType.type == range.elementType &&
                      !ownedDrop->initiallyActive &&
                      ((sourceDrop &&
                        sourceDrop->kind == MirDropObligationKind::Value &&
                        sourceDrop->value == range.elementAccessSource &&
                        sourceDrop->dropType == ownedDrop->dropType &&
                        initialize->lifecycle ==
                            std::vector<MirLifecycleEvent>{
                                {.kind = MirLifecycleEventKind::Reparent,
                                 .source = sourceDrop->id,
                                 .target = ownedDrop->id}}) ||
                       // Ordinary direct result publication can establish
                       // the binding lifetime without a temporary obligation.
                       // Preserve that exact family, rather than inventing a
                       // second resource owner for passive record values.
                       (!sourceDrop && range.elementSourceDrop == 0 &&
                        producer && !producer->successResultDrop &&
                        producer->successResultDestination ==
                            elementOwner->id &&
                        std::none_of(
                            body.dropObligations.begin(),
                            body.dropObligations.end(),
                            [&](const MirDropObligation &drop) {
                              return drop.kind ==
                                         MirDropObligationKind::Value &&
                                     drop.value == range.elementAccessSource;
                            }) &&
                        initialize->lifecycle ==
                            std::vector<MirLifecycleEvent>{
                                {.kind = MirLifecycleEventKind::Initialize,
                                 .target = ownedDrop->id}}) ||
                       // A cursor-region carrier's lexical drop only retires
                       // the loans it carries; its nonfailing producer's
                       // value initializes the binding directly.
                       (range.elementBorrowsCursorRegions && !sourceDrop &&
                        range.elementSourceDrop == 0 && producer &&
                        !producer->successResultDrop &&
                        !producer->successResultDestination &&
                        initialize->operands.size() == 1 &&
                        initialize->operands.front().kind ==
                            MirOperandKind::Value &&
                        initialize->operands.front().value ==
                            range.elementAccessValue &&
                        std::none_of(
                            body.dropObligations.begin(),
                            body.dropObligations.end(),
                            [&](const MirDropObligation &drop) {
                              return drop.kind ==
                                         MirDropObligationKind::Value &&
                                     drop.value == range.elementAccessSource;
                            }) &&
                        initialize->lifecycle ==
                            std::vector<MirLifecycleEvent>{
                                {.kind = MirLifecycleEventKind::Initialize,
                                 .target = ownedDrop->id}}));
        // The producer of a cursor-region yield publishes exactly one Stored
        // loan, carried by the hidden owner, on what the cursor stores.
        const MirLoan *yieldLoan = producer && producer->loan
                                       ? body.findLoan(*producer->loan)
                                       : nullptr;
        const bool exactYieldBorrows =
            range.elementBorrowsCursorRegions
                ? producer && yieldLoan &&
                      producer->borrowOrigin == BorrowOriginKind::Receiver &&
                      !producer->borrowFields.empty() &&
                      cursorRegionLoan(yieldLoan) &&
                      carries(*yieldLoan, elementOwner->binding) &&
                      range.elementOwnerLoan == yieldLoan->id && elementLoan &&
                      elementLoan->storedDependency == yieldLoan->id
                : producer && producer->borrowFields.empty() &&
                      producer->borrowOrigin == BorrowOriginKind::None &&
                      !producer->loan && range.elementOwnerLoan == 0 &&
                      elementLoan && elementLoan->storedDependency == 0;
        if (!access || !producer || !initialize || ambiguousInitialization ||
            !initializationBlock || elementOwner->type != range.elementType ||
            elementOwner->type.kind == SemanticType::Reference ||
            elementOwner->type.kind == SemanticType::StringView ||
            elementOwner->type.kind == SemanticType::CString ||
            !elementOwner->traits.copyable ||
            elementOwner->traits.containsBorrowedState !=
                range.elementBorrowsCursorRegions ||
            !exactYieldBorrows || range.elementAccess != AccessMode::ReadOnly ||
            access->info.type != elementOwner->type ||
            access->info.category != ValueCategory::Value ||
            !access->info.traits.copyable ||
            access->info.traits.containsBorrowedState !=
                range.elementBorrowsCursorRegions ||
            access->sourceValue != range.elementAccessSource ||
            producer->hirValue != range.elementAccessSource ||
            range.dereferenceFunction == 0 ||
            producer->kind != MirInstructionKind::Call ||
            producer->intrinsic != IntrinsicKind::None ||
            !producer->functionTarget || !producer->operands.empty() ||
            !producer->parameterTypes.empty() ||
            !producer->borrowArguments.empty() || !exactReceiver ||
            producer->result != range.elementAccessValue ||
            initialize->hirStatement != range.elementOwnerStatement ||
            !exactOperand || !exactDropTransfer ||
            !dominance->dominates(range.bodyBlock, access->definitionBlock) ||
            !dominance->dominates(range.bodyBlock, initializationBlock->id) ||
            !elementLoan || elementLoan->kind != MirLoanKind::Local ||
            elementLoan->source != elementOwner->id || elementLoan->parent ||
            elementLoan->entry || elementLoan->escapes ||
            elementLoan->lifecycleBound ||
            elementLoan->access != AccessMode::ReadOnly)
          return failure(
              body, owner,
              "value-yield range staging lost its exact independent "
              "producer, owned initialization or local readonly loan");
        // Only the iteration body and its failure continuations may access the
        // hidden value. The loop's own boundaries retire every dependent loan;
        // no source temporary-reference exception or persistent cached proxy
        // is introduced by this storage.
        std::unordered_set<MirBlockId> bodyRegion;
        std::queue<MirBlockId> pendingBody;
        pendingBody.push(range.bodyBlock);
        while (!pendingBody.empty()) {
          const auto block = pendingBody.front();
          pendingBody.pop();
          if (block == range.incrementBlock ||
              block == range.conditionEntryBlock ||
              block == range.conditionBlock || block == range.cleanupBlock ||
              block == range.exitBlock || !bodyRegion.insert(block).second)
            continue;
          for (const auto successor :
               successors(body.blocks[block - 1].terminator))
            pendingBody.push(successor);
        }
        const auto iterationPlace = [&](MirPlaceId id) {
          return id != 0 &&
                 mirCanonicalPlaceContains(body, elementOwner->id, id);
        };
        for (const auto &block : body.blocks) {
          if (bodyRegion.contains(block.id))
            continue;
          for (const auto &instruction : block.instructions) {
            if ((instruction.destination &&
                 iterationPlace(*instruction.destination)) ||
                (instruction.receiver &&
                 iterationPlace(instruction.receiver->place)) ||
                std::any_of(instruction.operands.begin(),
                            instruction.operands.end(),
                            [&](const auto &operand) {
                              return iterationPlace(operand.place);
                            }))
              return failure(body, owner,
                             "materialized iteration value is accessed outside "
                             "its body and failure cleanup",
                             block.id, instruction.id);
          }
          if ((block.terminator.value &&
               iterationPlace(block.terminator.value->place)) ||
              std::any_of(block.terminator.targetArguments.begin(),
                          block.terminator.targetArguments.end(),
                          [&](const auto &operand) {
                            return iterationPlace(operand.place);
                          }) ||
              std::any_of(block.terminator.elseArguments.begin(),
                          block.terminator.elseArguments.end(),
                          [&](const auto &operand) {
                            return iterationPlace(operand.place);
                          }))
            return failure(body, owner,
                           "materialized iteration place escapes through an "
                           "out-of-body control-flow operand",
                           block.id);
        }
      }
    }
    const MirLoan *physicalCursor = nullptr;
    bool ambiguousCursor = false;
    if (range.strategy == RangeIterationStrategy::Structural)
      for (const auto &loan : body.loans)
        if (loan.id != range.rangeLoan && loan.kind == MirLoanKind::Stored &&
            carries(loan, iteratorPlace->binding)) {
          ambiguousCursor |= physicalCursor != nullptr;
          physicalCursor = &loan;
        }
    const bool physicalProxy =
        !ambiguousCursor && physicalCursor != nullptr &&
        !physicalCursor->entry && !physicalCursor->escapes &&
        physicalCursor->parent == range.rangeLoan &&
        physicalCursor->access == range.elementAccess &&
        physicalCursor->storedDependency == rangeLoan->storedDependency &&
        elementLoan != nullptr &&
        elementLoan->kind == MirLoanKind::CallResult &&
        elementLoan->parent == 0 && elementLoan->producedBy != 0 &&
        elementLoan->source == range.iterator &&
        elementLoan->storedDependency == physicalCursor->id;
    const bool externalStoredYield =
        !range.materializesElementValue && cursorRegionLoan(elementLoan);
    // A read-only reference yield in the cursor's stored region designates
    // what the cursor's stored reference holds: its element borrows the
    // cursor's own Stored loan below the range loan, which advancing the
    // cursor's shell does not disturb, through the selected dereference's
    // call result on the cursor.
    const auto cursorStoredReferenceYield = [&] {
      if (range.strategy != RangeIterationStrategy::Structural ||
          range.elementAccess != AccessMode::ReadOnly ||
          range.materializesElementValue || ambiguousCursor ||
          physicalCursor == nullptr || elementLoan != physicalCursor ||
          physicalCursor->entry || physicalCursor->escapes ||
          physicalCursor->parent != range.rangeLoan ||
          physicalCursor->access != AccessMode::ReadOnly)
        return false;
      const MirInstruction *producer = nullptr;
      for (const auto &block : body.blocks)
        for (const auto &instruction : block.instructions)
          if (instruction.kind == MirInstructionKind::Call &&
              instruction.hirValue == range.elementAccessSource) {
            if (producer != nullptr)
              return false;
            producer = &instruction;
          }
      const MirLoan *result = producer != nullptr && producer->loan
                                  ? body.findLoan(*producer->loan)
                                  : nullptr;
      return result != nullptr && result->kind == MirLoanKind::CallResult &&
             result->parent == physicalCursor->id && !result->escapes &&
             result->access == AccessMode::ReadOnly &&
             producer->borrowOrigin == BorrowOriginKind::Receiver &&
             producer->receiver && producer->receiver->place == range.iterator;
    }();
    if (range.elementBorrowsCursorRegions && !range.materializesElementValue &&
        !externalStoredYield)
      return failure(body, owner,
                     "cursor-region range element lost its external Stored "
                     "loan on what the cursor stores");
    const MirInstruction *elementProducer = nullptr;
    bool ambiguousElementProducer = false;
    if (elementLoan)
      for (const auto &block : body.blocks)
        for (const auto &instruction : block.instructions)
          if (instruction.kind == MirInstructionKind::Call &&
              instruction.loan == elementLoan->id) {
            ambiguousElementProducer |= elementProducer != nullptr;
            elementProducer = &instruction;
          }
    const bool receiverClassElement =
        range.strategy == RangeIterationStrategy::Structural && elementLoan &&
        elementLoan->kind == MirLoanKind::CallResult &&
        elementLoan->source == range.iterator &&
        range.elementType.kind == SemanticType::Class;
    // The hidden element binding is a reference and therefore always carries
    // borrowed state. Only the selected producer's resolved nominal result
    // traits distinguish an inline borrowed proxy from an ordinary owning
    // element reached through an abstract Stored-parent cursor.
    const bool physicalElement =
        receiverClassElement && elementProducer &&
        elementProducer->info.traits.containsBorrowedState &&
        elementProducer->borrowOrigin == BorrowOriginKind::Receiver &&
        elementProducer->borrowFields.empty();
    if (receiverClassElement || physicalProxy) {
      if (ambiguousElementProducer || !elementProducer ||
          elementProducer->hirValue != elementLoan->producedBy ||
          elementProducer->hirValue != range.elementAccessSource ||
          elementProducer->borrowAccess != elementLoan->access ||
          elementProducer->borrowOrigin != BorrowOriginKind::Receiver ||
          !elementProducer->receiver ||
          elementProducer->receiver->place != range.iterator ||
          elementProducer->info.type != range.elementType ||
          elementProducer->info.category != ValueCategory::Place)
        return failure(body, owner,
                       "range element lacks its exact selected dereference "
                       "producer");
      if (physicalElement && !physicalProxy)
        return failure(body, owner,
                       "physical range element lacks its exact cursor and "
                       "selected dereference producer");
      if (!physicalProxy && rangeLoan->kind == MirLoanKind::Stored &&
          elementProducer->borrowFields.empty() &&
          (physicalCursor || range.elementAccess != AccessMode::ReadOnly ||
           rangeLoan->entry || elementLoan->entry || elementLoan->parent ||
           elementLoan->storedDependency != rangeLoan->id ||
           !carries(*rangeLoan, iteratorPlace->binding)))
        return failure(body, owner,
                       "abstract shared range element lost its exact stored "
                       "cursor authority");
    }
    if (range.endpointParking) {
      const auto &parking = *range.endpointParking;
      const auto locate = [&](MirInstructionId id) {
        std::pair<const MirBlock *, std::size_t> result{nullptr, 0};
        for (const auto &block : body.blocks)
          for (std::size_t position = 0; position < block.instructions.size();
               ++position)
            if (block.instructions[position].id == id)
              result = {&block, position};
        return result;
      };
      const auto [beginBlock, beginIndex] = locate(parking.beginCall);
      const auto [endBlock, endIndex] = locate(parking.endCall);
      const auto [parkBlock, parkIndex] = locate(parking.park);
      const auto [receiverBlock, receiverIndex] = locate(parking.endReceiver);
      const auto [restoreBlock, restoreIndex] = locate(parking.restore);
      const auto *beginCall =
          beginBlock ? &beginBlock->instructions[beginIndex] : nullptr;
      const auto *endCall =
          endBlock ? &endBlock->instructions[endIndex] : nullptr;
      const auto *receiver =
          receiverBlock ? &receiverBlock->instructions[receiverIndex] : nullptr;
      const auto *endpointPlace =
          receiver && receiver->operands.size() == 1
              ? body.findPlace(receiver->operands.front().place)
              : nullptr;
      const bool exactEndpointPlace =
          endpointPlace && endpointPlace->type == range.rangeType &&
          ((endpointPlace->root == MirPlaceRootKind::Binding &&
            endpointPlace->binding == rangePlace->binding &&
            endpointPlace->projections.size() == 1 &&
            endpointPlace->projections.front().kind ==
                MirProjectionKind::Dereference) ||
           (endpointPlace->root == MirPlaceRootKind::Loan &&
            endpointPlace->loan == range.rangeLoan &&
            endpointPlace->projections.empty()));
      const auto exactControl = [&](const MirInstruction &instruction,
                                    MirInstructionKind kind) {
        return instruction == MirInstruction{.id = instruction.id,
                                             .kind = kind,
                                             .hirValue = parking.endValue,
                                             .hirStatement = range.hirStatement,
                                             .loan = parking.cursor};
      };
      if (!physicalProxy ||
          range.strategy != RangeIterationStrategy::Structural ||
          range.elementAccess != AccessMode::Mutable || parking.endValue == 0 ||
          physicalCursor->id != parking.cursor ||
          physicalCursor->carriers !=
              std::vector<HirBindingId>{iteratorPlace->binding} ||
          !beginCall || beginCall->kind != MirInstructionKind::Call ||
          beginCall->loan != parking.cursor ||
          beginCall->hirValue != physicalCursor->producedBy ||
          !beginCall->result || !endCall ||
          endCall->kind != MirInstructionKind::Call ||
          endCall->hirValue != parking.endValue ||
          endCall->callSite != parking.endValue || !endCall->functionTarget ||
          endCall->dispatch != CallDispatch::Static ||
          endCall->intrinsic != IntrinsicKind::None || endCall->neverReturns ||
          endCall->borrowOrigin != BorrowOriginKind::None || endCall->loan ||
          !endCall->borrowFields.empty() || endCall->borrowPlace ||
          !endCall->borrowArguments.empty() || !endCall->result ||
          endCall->info.type != range.sentinelType ||
          endCall->info.type.kind == SemanticType::Reference ||
          endCall->info.traits.containsBorrowedState ||
          !endCall->operands.empty() || !endCall->parameterTypes.empty() ||
          !receiver || receiver->kind != MirInstructionKind::CallInput ||
          receiver->callSite != parking.endValue ||
          receiver->callInputRole != MirCallInputRole::Receiver ||
          receiver->callInputKind != HirCallInputKind::ReadBorrow ||
          receiver->loan || receiver->operands.size() != 1 ||
          receiver->operands.front().kind != MirOperandKind::BorrowRead ||
          !exactEndpointPlace || !receiver->result || !endCall->receiver ||
          endCall->receiver->kind != MirOperandKind::Value ||
          endCall->receiver->value != *receiver->result || !parkBlock ||
          parkBlock != receiverBlock || parkBlock != endBlock ||
          receiverIndex != parkIndex + 1 || endIndex != receiverIndex + 1 ||
          !exactControl(parkBlock->instructions[parkIndex],
                        MirInstructionKind::ParkRangeCursor) ||
          !restoreBlock ||
          !exactControl(restoreBlock->instructions[restoreIndex],
                        MirInstructionKind::RestoreRangeCursor) ||
          !dominance->dominates(beginBlock->id, parkBlock->id) ||
          (beginBlock == parkBlock && beginIndex >= parkIndex))
        return failure(body, owner,
                       "range endpoint parking lost its exact readonly call, "
                       "fresh cursor or source order");
      const auto &terminator = endBlock->terminator;
      if (terminator.kind == MirTerminatorKind::Invoke &&
          terminator.invokeInstruction == endCall->id) {
        const auto *normal = body.findBlock(terminator.target);
        const auto *failed = body.findBlock(terminator.elseTarget);
        if (!normal || !failed || restoreBlock != normal || restoreIndex != 0 ||
            parking.failureRestores.size() != 1 ||
            failed->instructions.empty() ||
            failed->instructions.front().id !=
                parking.failureRestores.front() ||
            !exactControl(failed->instructions.front(),
                          MirInstructionKind::RestoreRangeCursor))
          return failure(body, owner,
                         "range endpoint must restore its cursor before "
                         "success publication or failure cleanup");
      } else if (restoreBlock != endBlock || restoreIndex != endIndex + 1 ||
                 !parking.failureRestores.empty()) {
        return failure(body, owner,
                       "nonfailing range endpoint must restore its cursor "
                       "immediately after its call");
      }
    }
    // A loan grants exactly the access its element uses, except that a
    // readonly element may iterate a call's mutable result, never the reverse.
    if ((rangeLoan->access != range.elementAccess &&
         !(range.elementAccess == AccessMode::ReadOnly &&
           mutableCallResult(rangeLoan))) ||
        rangeLoan->escapes ||
        (range.elementLoan != 0 &&
         (elementLoan == nullptr ||
          (elementLoan->access != range.elementAccess &&
           !(range.elementAccess == AccessMode::ReadOnly &&
             elementLoan->id == range.rangeLoan &&
             mutableCallResult(elementLoan))) ||
          elementLoan->escapes ||
          (range.elementAccess == AccessMode::Mutable &&
           (range.elementLoan == range.rangeLoan ||
            (elementLoan->parent != range.rangeLoan && !physicalProxy))) ||
          (physicalCursor != nullptr && !physicalProxy &&
           !range.materializesElementValue && !externalStoredYield &&
           !cursorStoredReferenceYield)))) {
      return failure(body, owner,
                     "range iteration contains an incoherent or escaping "
                     "range/element loan");
    }
    if (!carries(*rangeLoan, rangePlace->binding) ||
        (range.elementLoan != 0 &&
         !carries(*elementLoan, elementPlace->binding)) ||
        (range.elementAccess == AccessMode::Mutable &&
         range.strategy == RangeIterationStrategy::Structural &&
         !carries(*rangeLoan, iteratorPlace->binding) && !physicalProxy)) {
      return failure(body, owner,
                     "range iteration loan does not retain its exact carrier");
    }
    if (condition->terminator.kind != MirTerminatorKind::Branch ||
        condition->terminator.target != range.bodyBlock ||
        increment->terminator.kind != MirTerminatorKind::Goto ||
        increment->terminator.target != range.conditionEntryBlock ||
        cleanup->terminator.kind != MirTerminatorKind::Goto ||
        cleanup->terminator.target != range.exitBlock) {
      return failure(
          body, owner,
          "range iteration has no exact compare/body/increment "
          "control-flow cycle (condition-kind=" +
              std::to_string(static_cast<int>(condition->terminator.kind)) +
              ", condition-target=" +
              std::to_string(condition->terminator.target) + ", body=" +
              std::to_string(range.bodyBlock) + ", increment-kind=" +
              std::to_string(static_cast<int>(increment->terminator.kind)) +
              ", increment-target=" +
              std::to_string(increment->terminator.target) +
              ", condition=" + std::to_string(range.conditionEntryBlock) + ")",
          range.conditionBlock);
    }
    if (range.strategy == RangeIterationStrategy::FixedArray &&
        (range.rangeType.kind != SemanticType::Array ||
         range.rangeType.arrayLengthParameterId != 0 ||
         range.rangeType.arrayLength != range.arrayLength ||
         range.arrayLength == 0 || range.iteratorType != SemanticType::UInt64 ||
         range.sentinelType != SemanticType::UInt64)) {
      return failure(body, owner,
                     "fixed-array range iteration lost its indexed strategy");
    }
    if (range.ownsRangeTemporary !=
        (ownerPlace->type.kind != SemanticType::Reference)) {
      return failure(body, owner,
                     "range owner temporary classification is inconsistent");
    }
    if (range.ownsRangeTemporary &&
        ownerPlace->traits.drop == DropKind::Lexical) {
      // A lexical owner with passive cleanup (no source destructor and no
      // field needing cleanup) still carries its exact obligation.
      const MirDropObligation *drop = body.findDropObligation(range.ownerDrop);
      if (drop == nullptr || drop->place != range.owner ||
          drop->dropType.type != ownerPlace->type) {
        return failure(body, owner,
                       "owned range temporary lacks its exact cleanup "
                       "obligation");
      }
    } else if (range.ownerDrop != 0) {
      const MirDropObligation *drop = body.findDropObligation(range.ownerDrop);
      if (drop == nullptr || drop->place != range.owner) {
        return failure(body, owner,
                       "range owner cleanup targets a different place");
      }
    }
  }
  return {};
}

} // namespace

bool MirProgram::immutableStaticData(SymbolId symbol) const {
  if (findThreadLocalStorage(symbol))
    return false;
  if (std::binary_search(pendingImmutableData_.begin(),
                         pendingImmutableData_.end(), symbol))
    return true;
  const auto *step = programInitializationPlan().findStepForSymbol(symbol);
  if (!step || step->role != ProgramInitializationStepRole::DataOnly)
    return false;
  const auto *storage = module().findPlace(step->storagePlace);
  return storage && storage->symbol == symbol &&
         storage->root == MirPlaceRootKind::Binding &&
         storage->projections.empty() && !storage->foreignStorage &&
         storage->access == AccessMode::ReadOnly &&
         !storage->traits.containsBorrowedState;
}

const MirPlace *findMirConstantStorage(const MirProgram &program,
                                       SymbolId symbol) {
  const auto *step =
      program.programInitializationPlan().findStepForSymbol(symbol);
  if (!step || step->role != ProgramInitializationStepRole::DataOnly ||
      step->dataInitialization != MirProgramDataInitializationKind::Constant ||
      !step->dataConstant || step->requiresActiveCleanup)
    return nullptr;
  const auto *place = program.module().findPlace(step->storagePlace);
  return place && place->symbol == symbol &&
                 place->root == MirPlaceRootKind::Binding &&
                 place->access == AccessMode::ReadOnly &&
                 !place->foreignStorage && place->projections.empty()
             ? place
             : nullptr;
}

std::optional<MirConstantAddress>
resolveMirConstantAddress(const MirProgram &program,
                          const ConstantStorageAddress &address,
                          const SemanticType &type) {
  const auto *storage = findMirConstantStorage(program, address.symbol);
  if (!storage || !isReadOnlyConstantAddressType(type))
    return std::nullopt;

  const auto findRecord =
      [&](const SemanticType &selected) -> const MirClassInstance * {
    if (selected.kind != SemanticType::Class)
      return nullptr;
    const auto &instances = program.classInstances();
    const auto found = std::find_if(
        instances.begin(), instances.end(),
        [&](const auto &instance) { return instance.type == selected; });
    return found == instances.end() ? nullptr : &*found;
  };
  const auto element = [](const SemanticType &array) -> const SemanticType * {
    return array.kind == SemanticType::Array && array.arguments.size() == 1 &&
                   array.arrayLengthParameterId == 0
               ? &array.arguments.front()
               : nullptr;
  };

  const auto *current = &storage->type;
  MirConstantAddress result{.storage = storage, .types = {current}};
  for (const auto &part : address.path) {
    if (part.field) {
      const auto *record = findRecord(*current);
      if (!record || record->unionLayout || part.index != 0)
        return std::nullopt;
      const auto &fields = record->declaredFields;
      const auto field =
          std::find_if(fields.begin(), fields.end(), [&](const auto &entry) {
            return entry.symbol == part.field;
          });
      if (field == fields.end())
        return std::nullopt;
      current = &field->type;
    } else {
      if (part.index >= current->arrayLength || !element(*current))
        return std::nullopt;
      current = element(*current);
    }
    result.types.push_back(current);
  }
  if (address.arrayOffset) {
    if (type.kind != SemanticType::RawPointer ||
        *address.arrayOffset > current->arrayLength || !element(*current))
      return std::nullopt;
    current = element(*current);
  }
  if (type.kind == SemanticType::Reference) {
    const auto *referent = findRecord(type.arguments.front());
    result.erased = referent && referent->compilerCapability ==
                                    CompilerCapabilityTypeKind::ErasedObject;
  }
  if (!result.erased && *current != type.arguments.front())
    return std::nullopt;
  result.referent = current;
  return result;
}

namespace mir_detail {

MirVerificationResult verificationFailure(const MirBody &body,
                                          std::size_t owner,
                                          std::string message, MirBlockId block,
                                          MirInstructionId instruction) {
  return failure(body, owner, std::move(message), block, instruction);
}

void appendVerification(MirVerificationResult &destination,
                        MirVerificationResult source) {
  append(destination, std::move(source));
}

std::vector<MirBlockId> terminatorSuccessors(const MirTerminator &terminator) {
  return successors(terminator);
}

bool constantMatchesType(const ConstantValue &constant,
                         const SemanticType &type, const MirProgram *program) {
  return programConstantMatchesType(constant, type, program);
}

bool validCallInputType(const SemanticType &source,
                        const SemanticType &parameter, HirCallInputKind kind) {
  if (source == parameter) {
    return true;
  }
  if (kind != HirCallInputKind::Value) {
    return false;
  }
  if (parameter == SemanticType::CString) {
    return source == SemanticType::StringView ||
           source == SemanticType::NullPtr;
  }
  if (parameter.kind == SemanticType::NativeFunction) {
    return parameter.hasNativeFunctionShape() &&
           source == SemanticType::NullPtr;
  }
  if (parameter.kind != SemanticType::RawPointer) {
    return false;
  }
  if (source == SemanticType::NullPtr) {
    return true;
  }
  return source.kind == SemanticType::RawPointer &&
         parameter.arguments.size() == 1 && source.arguments.size() == 1 &&
         parameter.arguments.front() == source.arguments.front() &&
         parameter.pointerAccess == AccessMode::ReadOnly &&
         source.pointerAccess == AccessMode::Mutable;
}

const MirInstruction *linearDefinition(const MirBody &body, MirValueId value) {
  return linearValueDefinition(body, value);
}

bool receiverIsConsumed(const MirBody &body, const MirOperand &operand,
                        MirValueUseKind expectedUseKind,
                        MirInstructionId expectedUseInstruction,
                        std::size_t expectedOperandIndex) {
  return consumedCallableReceiver(body, operand, expectedUseKind,
                                  expectedUseInstruction, expectedOperandIndex);
}

bool movedValueInto(const MirBody &body, const MirOperand &operand,
                    MirInstructionId expectedInstruction,
                    std::size_t expectedOperandIndex) {
  return movedValueIntoInstruction(body, operand, expectedInstruction,
                                   expectedOperandIndex);
}

bool freshOwnedValueInto(const MirProgram &program, const MirBody &body,
                         const MirOperand &operand,
                         MirInstructionId expectedInstruction,
                         std::size_t expectedOperandIndex) {
  return freshOwnedValueIntoInstruction(
      program, body, operand, expectedInstruction, expectedOperandIndex);
}

CanonicalPlace canonicalBorrowOrigin(
    const MirBody &body, MirPlaceId place,
    const std::unordered_map<HirBindingId, std::vector<MirLoanId>>
        &bindingLoans,
    bool physicalCarrier) {
  MirCanonicalPlace canonical =
      canonicalBorrowOriginPlace(body, place, bindingLoans, physicalCarrier);
  return {.root = canonical.root,
          .binding = canonical.binding,
          .symbol = canonical.symbol,
          .capture = canonical.capture,
          .temporary = canonical.temporary,
          .value = canonical.value,
          .projections = std::move(canonical.projections),
          .throughLoan = canonical.throughLoan,
          .ambiguous = canonical.ambiguous};
}

bool sameCanonicalPlace(const CanonicalPlace &left,
                        const CanonicalPlace &right) {
  const MirCanonicalPlace lhs{.root = left.root,
                              .binding = left.binding,
                              .symbol = left.symbol,
                              .capture = left.capture,
                              .temporary = left.temporary,
                              .value = left.value,
                              .projections = left.projections,
                              .throughLoan = left.throughLoan,
                              .ambiguous = left.ambiguous};
  const MirCanonicalPlace rhs{.root = right.root,
                              .binding = right.binding,
                              .symbol = right.symbol,
                              .capture = right.capture,
                              .temporary = right.temporary,
                              .value = right.value,
                              .projections = right.projections,
                              .throughLoan = right.throughLoan,
                              .ambiguous = right.ambiguous};
  return ::lang::sameCanonicalPlace(lhs, rhs);
}

bool sameGlobalBorrowPlace(const BorrowOriginPlace &expected,
                           const CanonicalPlace &actual) {
  const MirCanonicalPlace canonical{.root = actual.root,
                                    .binding = actual.binding,
                                    .symbol = actual.symbol,
                                    .capture = actual.capture,
                                    .temporary = actual.temporary,
                                    .value = actual.value,
                                    .projections = actual.projections,
                                    .throughLoan = actual.throughLoan,
                                    .ambiguous = actual.ambiguous};
  return ::lang::sameGlobalBorrowPlace(expected, canonical);
}

} // namespace mir_detail

// Base projections are constructor-lifetime identities, not general lvalues.
// Keep the first base protocol closed: only its InitializeBase, failure Drop,
// and completion TransferOut may mention the subobject or its obligation.
static MirVerificationResult verifyBaseInitializations(const MirBody &body,
                                                       std::size_t owner) {
  const MirPlace *base = nullptr;
  for (const MirPlace &place : body.places) {
    if (std::none_of(place.projections.begin(), place.projections.end(),
                     [](const MirPlaceProjection &projection) {
                       return projection.kind == MirProjectionKind::Base;
                     }))
      continue;
    if (base != nullptr || place.binding || place.symbol || place.capture ||
        place.temporary || place.value || place.loan || place.sourceValue ||
        place.key || place.initiallyAvailable)
      return failure(body, owner,
                     "base initialization place is aliased or invalid");
    base = &place;
  }
  if (base == nullptr)
    return {};
  const MirDropObligation *rollback = nullptr;
  for (const auto &drop : body.dropObligations) {
    if (drop.place != base->id)
      continue;
    if (rollback || drop.kind != MirDropObligationKind::ConstructionRollback ||
        drop.initiallyActive || drop.hirObligation || drop.binding ||
        drop.value || drop.generatedValue || drop.hirFullExpression ||
        drop.fullExpression)
      return failure(body, owner,
                     "base initialization needs one rollback obligation");
    rollback = &drop;
  }
  if (rollback == nullptr)
    return failure(body, owner, "base initialization rollback is missing");
  const auto baseOperand = [&](const MirOperand &operand) {
    return operand.place == base->id;
  };
  for (const auto &loan : body.loans) {
    if (loan.protectsSource(base->id))
      return failure(body, owner,
                     "base initialization place cannot be borrowed");
  }
  std::size_t stages = 0;
  for (const auto &block : body.blocks) {
    for (const auto &instruction : block.instructions) {
      const bool stage =
          instruction.kind == MirInstructionKind::InitializeBase &&
          instruction.destination == base->id &&
          instruction.successResultDrop == rollback->id;
      const bool drop =
          instruction.kind == MirInstructionKind::Drop &&
          instruction.destination == base->id &&
          instruction.lifecycle.size() == 1 &&
          instruction.lifecycle.front().kind == MirLifecycleEventKind::Drop &&
          instruction.lifecycle.front().source == rollback->id &&
          instruction.lifecycle.front().failureCleanup;
      if (stage)
        ++stages;
      if ((instruction.receiver && baseOperand(*instruction.receiver)) ||
          std::any_of(instruction.operands.begin(), instruction.operands.end(),
                      baseOperand) ||
          instruction.successResultDestination == base->id ||
          (instruction.destination == base->id && !stage && !drop) ||
          (instruction.successResultDrop == rollback->id && !stage))
        return failure(body, owner,
                       "base initialization has a foreign place use", block.id,
                       instruction.id);
      for (const auto &event : instruction.lifecycle) {
        if (event.source != rollback->id && event.target != rollback->id)
          continue;
        const bool retirement =
            instruction.kind == MirInstructionKind::Lifecycle &&
            event.kind == MirLifecycleEventKind::TransferOut &&
            event.source == rollback->id && event.target == 0 &&
            !event.conditional && !event.failureCleanup;
        // Prepared-argument transfers may precede the single final
        // activation. The InitializeBase shape verifies that prefix.
        const bool activation =
            stage && instruction.definedFailure.empty() &&
            &event == &instruction.lifecycle.back() &&
            event.kind == MirLifecycleEventKind::Initialize &&
            event.source == 0 && event.target == rollback->id &&
            !event.conditional && !event.failureCleanup;
        if (!drop && !retirement && !activation)
          return failure(body, owner,
                         "base initialization has a foreign lifecycle use",
                         block.id, instruction.id);
      }
    }
    const auto &term = block.terminator;
    if ((term.value && baseOperand(*term.value)) ||
        std::any_of(term.targetArguments.begin(), term.targetArguments.end(),
                    baseOperand) ||
        std::any_of(term.elseArguments.begin(), term.elseArguments.end(),
                    baseOperand))
      return failure(body, owner, "base initialization place cannot escape",
                     block.id);
    for (const auto &target : term.switchTargets) {
      if (std::any_of(target.arguments.begin(), target.arguments.end(),
                      baseOperand))
        return failure(body, owner, "base initialization place cannot escape",
                       block.id);
    }
  }
  if (stages != 1)
    return failure(body, owner, "base initialization needs exactly one stage");
  return {};
}

// Raw object storage is not an owning T value. Freeze its complete, closed
// protocol independently of the general lifecycle dataflow verifier: allocate,
// construct on the allocation-success edge, then retire storage only on the
// construction-success edge. The dataflow verifier additionally proves that
// every failure path drains the still-armed resource exactly once.
static MirVerificationResult verifyObjectAllocations(const MirBody &body,
                                                     std::size_t owner) {
  struct Protocol {
    const MirInstruction *allocate = nullptr;
    const MirBlock *allocationBlock = nullptr;
    const MirInstruction *construct = nullptr;
    const MirBlock *constructionBlock = nullptr;
    const MirInstruction *retire = nullptr;
  };
  std::vector<Protocol> protocols(body.dropObligations.size());
  std::unordered_map<MirPlaceId, MirDropObligationId> rawPlaces;
  for (const auto &drop : body.dropObligations) {
    if (drop.kind != MirDropObligationKind::ObjectAllocation) {
      continue;
    }
    const MirPlace *place = body.findPlace(drop.place);
    if (place == nullptr || !place->projections.empty() || place->binding ||
        place->symbol || place->value || place->loan || place->capture ||
        place->key || place->initiallyAvailable || drop.generatedValue ||
        drop.initiallyActive ||
        !rawPlaces.emplace(drop.place, drop.id).second) {
      return failure(body, owner, "object allocation has an invalid raw place");
    }
    for (const auto &candidate : body.places) {
      if (candidate.id != place->id &&
          candidate.root == MirPlaceRootKind::Temporary &&
          candidate.temporary == place->temporary) {
        return failure(body, owner, "object allocation raw place is aliased");
      }
    }
  }
  const auto rawOperand = [&](const MirOperand &operand) {
    return rawPlaces.contains(operand.place);
  };
  const auto rawEvent = [&](const MirLifecycleEvent &event) {
    const auto *source = body.findDropObligation(event.source);
    const auto *target = body.findDropObligation(event.target);
    return (source &&
            source->kind == MirDropObligationKind::ObjectAllocation) ||
           (target && target->kind == MirDropObligationKind::ObjectAllocation);
  };
  for (const auto &loan : body.loans) {
    if (rawPlaces.contains(loan.source) ||
        std::any_of(loan.additionalDependencies.begin(),
                    loan.additionalDependencies.end(),
                    [&](const auto &dependency) {
                      return rawPlaces.contains(dependency.source);
                    })) {
      return failure(body, owner, "object allocation cannot be borrowed");
    }
  }
  for (const auto &block : body.blocks) {
    for (const auto &instruction : block.instructions) {
      const bool construction =
          instruction.kind == MirInstructionKind::Call &&
          instruction.intrinsic == IntrinsicKind::AllocateUniqueOwner &&
          ((instruction.constructorKind == ConstructorKind::Ordinary &&
            instruction.constructorTarget) ||
           mir_detail::generatedUniqueConstruction(instruction)) &&
          instruction.info.type.kind == SemanticType::UniqueOwner &&
          instruction.info.type.arguments.size() == 1 &&
          instruction.info.type.arguments.front().kind == SemanticType::Class;
      if ((construction ||
           instruction.kind == MirInstructionKind::AllocateObject) &&
          instruction.objectAllocation == 0) {
        return failure(body, owner, "object allocation protocol is missing",
                       block.id, instruction.id);
      }
      if (instruction.objectAllocation != 0) {
        const auto *drop =
            body.findDropObligation(instruction.objectAllocation);
        if (!drop || drop->kind != MirDropObligationKind::ObjectAllocation ||
            instruction.hirValue != body.findPlace(drop->place)->sourceValue) {
          return failure(body, owner, "object allocation identity is invalid",
                         block.id, instruction.id);
        }
        auto &protocol = protocols[drop->id - 1];
        bool valid = false;
        if (instruction.kind == MirInstructionKind::AllocateObject) {
          const std::vector<DefinedFailureOutcome> outcomes{
              {DefinedFailureCode::AllocationFailure,
               DefinedFailureDetail::UniqueOwner}};
          valid = !protocol.allocate &&
                  instruction.definedFailure.propagation ==
                      FailurePropagationKind::None &&
                  instruction.definedFailure.localOrigins.size() == 1 &&
                  instruction.definedFailure.localOrigins.front().outcomes ==
                      outcomes &&
                  instruction.safetyDischarges.empty();
          protocol.allocate = &instruction;
          protocol.allocationBlock = &block;
        } else if (construction) {
          valid = !protocol.construct && !instruction.receiver &&
                  !instruction.destination && !instruction.loan &&
                  !instruction.functionTarget && !instruction.lambdaTarget &&
                  instruction.info.type == drop->dropType.type &&
                  instruction.definedFailure.localOrigins.empty() &&
                  instruction.safetyDischarges.empty();
          protocol.construct = &instruction;
          protocol.constructionBlock = &block;
        } else if (instruction.kind == MirInstructionKind::Lifecycle) {
          valid = !protocol.retire &&
                  instruction.lifecycle ==
                      std::vector<MirLifecycleEvent>{
                          {.kind = MirLifecycleEventKind::TransferOut,
                           .source = drop->id}};
          protocol.retire = &instruction;
        }
        if (!valid) {
          return failure(body, owner,
                         "object allocation protocol instruction is invalid",
                         block.id, instruction.id);
        }
      }
      if ((instruction.receiver && rawOperand(*instruction.receiver)) ||
          std::any_of(instruction.operands.begin(), instruction.operands.end(),
                      rawOperand)) {
        return failure(body, owner,
                       "object allocation cannot be used as a live object",
                       block.id, instruction.id);
      }
      if (instruction.destination &&
          rawPlaces.contains(*instruction.destination)) {
        const auto id = rawPlaces.at(*instruction.destination);
        const bool allocation =
            instruction.kind == MirInstructionKind::AllocateObject &&
            instruction.objectAllocation == id;
        const bool cleanup =
            instruction.kind == MirInstructionKind::Drop &&
            instruction.definedFailure.empty() &&
            !instruction.constructorTarget && !instruction.functionTarget &&
            instruction.lifecycle == std::vector<MirLifecycleEvent>{
                                         {.kind = MirLifecycleEventKind::Drop,
                                          .source = id,
                                          .failureCleanup = true}};
        if (!allocation && !cleanup) {
          return failure(body, owner,
                         "object allocation has an invalid storage use",
                         block.id, instruction.id);
        }
      }
      for (const auto &event : instruction.lifecycle) {
        if (rawEvent(event) &&
            !((instruction.kind == MirInstructionKind::AllocateObject &&
               instruction.objectAllocation == event.target &&
               event ==
                   MirLifecycleEvent{.kind = MirLifecycleEventKind::Initialize,
                                     .target = instruction.objectAllocation}) ||
              (instruction.kind == MirInstructionKind::Lifecycle &&
               instruction.objectAllocation == event.source &&
               event.kind == MirLifecycleEventKind::TransferOut) ||
              (instruction.kind == MirInstructionKind::Drop &&
               instruction.destination &&
               rawPlaces.contains(*instruction.destination) &&
               rawPlaces.at(*instruction.destination) == event.source))) {
          return failure(body, owner,
                         "object allocation has a foreign lifecycle event",
                         block.id, instruction.id);
        }
      }
    }
    const auto &edge = block.terminator;
    if ((edge.value && rawOperand(*edge.value)) ||
        std::any_of(edge.targetArguments.begin(), edge.targetArguments.end(),
                    rawOperand) ||
        std::any_of(edge.elseArguments.begin(), edge.elseArguments.end(),
                    rawOperand)) {
      return failure(body, owner,
                     "object allocation cannot escape its protocol", block.id);
    }
    for (const auto &target : edge.switchTargets) {
      if (std::any_of(target.arguments.begin(), target.arguments.end(),
                      rawOperand)) {
        return failure(body, owner,
                       "object allocation cannot escape through a switch",
                       block.id);
      }
    }
    for (const auto &event : edge.successLifecycle) {
      if (rawEvent(event)) {
        const auto *drop = body.findDropObligation(event.target);
        const auto &protocol = drop ? protocols[drop->id - 1] : Protocol{};
        if (!drop || protocol.allocationBlock != &block ||
            event !=
                MirLifecycleEvent{.kind = MirLifecycleEventKind::Initialize,
                                  .target = drop->id}) {
          return failure(body, owner,
                         "object allocation has a foreign success event",
                         block.id);
        }
      }
    }
  }
  const auto firstLive = [](const MirBlock *block) -> const MirInstruction * {
    if (block) {
      for (const auto &instruction : block->instructions) {
        if (!instruction.tombstone)
          return &instruction;
      }
    }
    return nullptr;
  };
  for (const auto &drop : body.dropObligations) {
    if (drop.kind != MirDropObligationKind::ObjectAllocation)
      continue;
    const auto &protocol = protocols[drop.id - 1];
    const MirInstruction *afterAllocation = nullptr;
    if (protocol.allocate && protocol.allocationBlock) {
      bool found = false;
      for (const auto &instruction : protocol.allocationBlock->instructions) {
        if (instruction.tombstone)
          continue;
        if (found) {
          afterAllocation = &instruction;
          break;
        }
        found = &instruction == protocol.allocate;
      }
    }
    if (!protocol.allocate || !protocol.construct || !protocol.retire ||
        protocol.allocationBlock != protocol.constructionBlock ||
        afterAllocation != protocol.construct ||
        protocol.allocate->successResultDrop ||
        protocol.allocate->definedFailure.mayUnwind()) {
      return failure(
          body, owner,
          "object allocation must construct only on allocation success");
    }
    const auto ownerResult =
        std::find_if(body.dropObligations.begin(), body.dropObligations.end(),
                     [&](const MirDropObligation &candidate) {
                       return candidate.kind == MirDropObligationKind::Value &&
                              candidate.value == protocol.construct->hirValue &&
                              candidate.dropType.type == drop.dropType.type;
                     });
    if (ownerResult == body.dropObligations.end() ||
        ownerResult->fullExpression != drop.fullExpression) {
      return failure(
          body, owner,
          "object allocation and owner must share one full expression");
    }
    const MirInstruction *success = nullptr;
    if (protocol.construct->definedFailure.empty()) {
      bool found = false;
      for (const auto &instruction : protocol.constructionBlock->instructions) {
        if (instruction.tombstone)
          continue;
        if (found) {
          success = &instruction;
          break;
        }
        found = &instruction == protocol.construct;
      }
    } else if (protocol.constructionBlock->terminator.kind ==
                   MirTerminatorKind::Invoke &&
               protocol.constructionBlock->terminator.invokeInstruction ==
                   protocol.construct->id) {
      success = firstLive(
          body.findBlock(protocol.constructionBlock->terminator.target));
    }
    if (success != protocol.retire) {
      return failure(
          body, owner,
          "object allocation must transfer only on construction success");
    }
  }
  return {};
}

const SemanticType *mirConcretePackElementType(const MirBody &body,
                                               const MirPlace &place) {
  if (place.root != MirPlaceRootKind::Binding || place.projections.empty() ||
      !place.initiallyAvailable)
    return nullptr;
  const auto &projection = place.projections.front();
  if (projection.kind != MirProjectionKind::PackElement ||
      !projection.constantIndex || projection.field != 0 ||
      projection.index != 0 || projection.selection != 0)
    return nullptr;
  const auto root = std::find_if(
      body.places.begin(), body.places.end(), [&](const MirPlace &candidate) {
        return candidate.id != place.id &&
               candidate.root == MirPlaceRootKind::Binding &&
               candidate.binding == place.binding &&
               candidate.projections.empty();
      });
  if (root == body.places.end() || root->type.kind != SemanticType::TypePack ||
      !root->type.concretePack ||
      *projection.constantIndex >= root->type.arguments.size())
    return nullptr;
  const auto &element =
      root->type.arguments[static_cast<std::size_t>(*projection.constantIndex)];
  if (place.projections.size() == 1 &&
      (element != place.type || place.access != AccessMode::ReadOnly ||
       (place.type.kind != SemanticType::Class &&
        place.type.kind != SemanticType::Lambda &&
        place.type.kind != SemanticType::Enum &&
        place.traits != semanticTraits(place.type))))
    return nullptr;
  return &element;
}

static bool validMirDebugPoint(const MirBody &body, MirDebugPoint point,
                               bool allowTombstone = false) {
  const auto *block = body.findBlock(point.block);
  if (!block || block->id != point.block)
    return false;
  if (point.blockEntry)
    return point.instruction == 0 && !point.after;
  if (point.instruction == 0)
    return !point.after;
  return std::any_of(block->instructions.begin(), block->instructions.end(),
                     [&](const auto &instruction) {
                       return instruction.id == point.instruction &&
                              (allowTombstone || !instruction.tombstone);
                     });
}

static MirVerificationResult verifyMirSourceDebugStructure(const MirBody &body,
                                                           std::size_t owner) {
  const auto &record = body.sourceDebug;
  if (!isValidSourceDebugRecord(record))
    return failure(body, owner,
                   "MIR source-debug collection/table state is invalid");
  if (!record.tables)
    return {};
  const auto &tables = *record.tables;
  if (tables.domain != body.placeDomain)
    return failure(body, owner,
                   "MIR source-debug facts have a foreign place domain");
  for (std::size_t i = 0; i < tables.scopes.size(); ++i)
    if (tables.scopes[i].id != i + 1 || tables.scopes[i].parent >= i + 1)
      return failure(body, owner,
                     "MIR source scope has an invalid parent identity");
  for (std::size_t i = 0; i < tables.locals.size(); ++i) {
    const auto &local = tables.locals[i];
    const auto &declaration = local.declaration;
    if (declaration.id != i + 1 || declaration.scope == 0 ||
        declaration.scope > tables.scopes.size())
      return failure(
          body, owner,
          "MIR source local has a foreign declaration/scope identity");
    switch (local.policy) {
    case MirSourceLocalPolicy::ExistingPlace: {
      const auto *place = body.findPlace(local.place);
      const bool origin =
          place &&
          (declaration.receiver
               ? !declaration.binding && !declaration.symbol &&
                     !declaration.parameter &&
                     place->root == MirPlaceRootKind::This && place->key &&
                     place->key->receiver && !place->key->root &&
                     place->key->projections.empty()
               : declaration.binding &&
                     place->root == MirPlaceRootKind::Binding);
      if (!place || place->id != local.place || !origin ||
          !place->projections.empty() ||
          place->binding != declaration.binding ||
          place->symbol != declaration.symbol ||
          place->type != declaration.type || !place->key ||
          !place->key->valid() || place->key->domain != body.placeDomain)
        return failure(body, owner,
                       "MIR source local has a foreign binding, place or type");
      break;
    }
    case MirSourceLocalPolicy::Unproven:
    case MirSourceLocalPolicy::OptimizedOut:
      if (local.place != 0)
        return failure(body, owner,
                       "unavailable MIR source local retains a place claim");
      break;
    default:
      return failure(body, owner,
                     "MIR source local has an invalid location policy");
    }
  }
  const auto validMembership = [&](const auto &rows) {
    std::unordered_set<std::size_t> seen;
    for (const auto &anchor : rows)
      if (!anchor.id || !anchor.scope || anchor.scope > tables.scopes.size() ||
          !seen.insert(anchor.id).second)
        return false;
    return true;
  };
  if (!validMembership(tables.statements) || !validMembership(tables.values))
    return failure(body, owner,
                   "MIR source membership has invalid or duplicate identities");
  for (const auto &end : tables.localEnds)
    if (!end.local || end.local > tables.locals.size() ||
        !validMirDebugPoint(body, end.point))
      return failure(body, owner,
                     "MIR source-local end has a foreign local or point");
  std::set<std::tuple<SourceLocalId, MirBlockId, MirInstructionId>> valuePoints;
  for (const auto &event : tables.valueEvents) {
    const auto *value = body.findValue(event.value);
    if (!event.local || event.local > tables.locals.size() || !value ||
        value->info.type != tables.locals[event.local - 1].declaration.type ||
        !event.point.instruction || !event.point.after ||
        event.point.blockEntry ||
        !validMirDebugPoint(body, event.point, true) ||
        !valuePoints
             .emplace(event.local, event.point.block, event.point.instruction)
             .second)
      return failure(
          body, owner,
          "MIR source value event has a foreign identity, type or point");
  }
  return {};
}

// Two boundary markers for the same dynamic evaluation would destroy its
// temporaries twice. Reduce the query to the CFG and the points at which an
// evaluation restarts. Instruction identities are retained only for
// diagnostics.
std::optional<std::pair<MirBlockId, MirInstructionId>>
mir_detail::conflictingExpressionBoundaries(
    const MirBody &body, const std::vector<std::size_t> &markerCounts,
    const MirDominanceInfo &dominance, mir_detail::VerificationSession *reuse) {
  struct Marker {
    MirBlockId block;
    MirInstructionId instruction;
    bool beforeRestart;
  };
  struct Expression {
    std::vector<Marker> markers;
    std::vector<MirBlockId> restarts;
  };
  std::vector<Expression> groups;
  std::unordered_map<std::size_t, std::size_t> byExpression;
  std::unordered_map<HirValueId, std::vector<std::size_t>> byRoot;
  for (const auto &expr : body.fullExpressions) {
    if (markerCounts[expr.id - 1] < 2)
      continue;
    const auto group = groups.size();
    byExpression.emplace(expr.id, group);
    groups.emplace_back();
    for (auto root : expr.roots)
      if (root != 0)
        byRoot[root].push_back(group);
  }
  if (groups.empty())
    return std::nullopt;

  std::vector<std::vector<MirBlockId>> edges;
  edges.reserve(body.blocks.size());
  for (const auto &block : body.blocks) {
    edges.push_back(successors(block.terminator));
    const auto restart = [&](HirValueId value) {
      auto found = byRoot.find(value);
      if (found == byRoot.end())
        return;
      for (auto group : found->second) {
        auto &stops = groups[group].restarts;
        if (stops.empty() || stops.back() != block.id)
          stops.push_back(block.id);
      }
    };
    for (const auto &insn : block.instructions) {
      if (insn.fullExpressionEnd == 0) {
        restart(insn.hirValue);
      } else if (auto found = byExpression.find(insn.fullExpressionEnd);
                 !insn.tombstone && found != byExpression.end()) {
        auto &group = groups[found->second];
        group.markers.push_back(
            {block.id, insn.id,
             group.restarts.empty() || group.restarts.back() != block.id});
      }
    }
    restart(block.terminator.hirValue);
  }

  // Exact query arguments. The entry and ordered edges determine dominance,
  // including unreachable blocks. Source spans, owners and the numeric HIR
  // ids used to discover restarts have no part in this proof.
  std::vector<std::size_t> key;
  if (reuse) {
    key = {body.entry, edges.size()};
    for (const auto &targets : edges) {
      key.push_back(targets.size());
      key.insert(key.end(), targets.begin(), targets.end());
    }
    for (const auto &group : groups) {
      key.push_back(group.restarts.size());
      key.insert(key.end(), group.restarts.begin(), group.restarts.end());
      key.push_back(group.markers.size());
      for (const auto &marker : group.markers) {
        key.push_back(marker.block);
        key.push_back(marker.beforeRestart);
      }
    }
    if (reuse->knowsExclusiveBoundaries(key))
      return std::nullopt;
  }

  // Walk once per source marker, looking for every other marker before a
  // restart. A backedge into a loop enclosing the source begins a new
  // iteration even if an argument fails before the outer root executes.
  std::vector<std::size_t> visited(edges.size() + 1);
  std::vector<bool> stops(edges.size() + 1);
  std::vector<MirBlockId> pending;
  std::size_t walk = 0;
  for (const auto &group : groups) {
    std::unordered_map<MirBlockId, std::vector<std::size_t>> targets;
    for (std::size_t index = 0; index < group.markers.size(); ++index)
      targets[group.markers[index].block].push_back(index);
    for (auto block : group.restarts)
      stops[block] = true;
    using Pair = std::pair<std::size_t, std::size_t>;
    std::optional<Pair> firstConflict;
    for (std::size_t index = 0; index < group.markers.size(); ++index) {
      const auto origin = group.markers[index].block;
      const auto conflict = [&](std::size_t other) {
        const Pair pair = std::minmax(index, other);
        if (!firstConflict || pair < *firstConflict)
          firstConflict = pair;
      };
      // In one block the earlier marker always reaches the later one.
      for (auto other : targets.at(origin))
        if (other > index)
          conflict(other);
      ++walk;
      const auto enqueue = [&](MirBlockId predecessor) {
        for (auto next : edges[predecessor - 1]) {
          if (visited[next] == walk ||
              (dominance.dominates(next, predecessor) &&
               dominance.dominates(next, origin)))
            continue;
          visited[next] = walk;
          pending.push_back(next);
        }
      };
      enqueue(origin);
      while (!pending.empty()) {
        const auto block = pending.back();
        pending.pop_back();
        if (const auto found = targets.find(block); found != targets.end())
          for (auto other : found->second)
            if (group.markers[other].block != origin &&
                group.markers[other].beforeRestart)
              conflict(other);
        if (!stops[block])
          enqueue(block);
      }
    }
    if (firstConflict) {
      const auto &later = group.markers[firstConflict->second];
      return std::pair{later.block, later.instruction};
    }
    for (auto block : group.restarts)
      stops[block] = false;
  }
  if (reuse)
    reuse->rememberExclusiveBoundaries(std::move(key));
  return std::nullopt;
}

static MirVerificationResult
verifyMirBodyImpl(const MirBody &body, std::size_t owner,
                  MirPlaceObservationSink *observations,
                  const MirProgram *program = nullptr,
                  MirCarrierAnalysis *analysis = nullptr,
                  mir_detail::VerificationSession *reuse = nullptr) {
  countWork(WorkKind::MirBodyVerification);
  const prep::Scope censusUnit("mir-body-verify",
                               prep::mirBodyIdentity(program, body.kind, owner));
  const mir_detail::MirBodyReadScope readScope(body);
  std::string functionKey;
  if (!observations && body.kind == MirBodyKind::Function && reuse &&
      reuse->functionReceiptsEnabled()) {
    functionKey = mir_detail::functionBodyVerificationKey(
        body, program, reuse->identitiesFor(body));
    if (!functionKey.empty() && reuse->reuseVerifiedFunction(functionKey))
      return verifyMirLoanFlow(body, owner, {}, nullptr, nullptr, {},
                               observations, program, analysis, reuse,
                               functionKey);
  }
  if (auto sourceDebug = verifyMirSourceDebugStructure(body, owner);
      !sourceDebug.valid())
    return sourceDebug;
  if (body.hasCallerLocation && body.kind != MirBodyKind::Function) {
    return failure(body, owner,
                   "only a source function body can receive caller location");
  }
  if (auto vocabulary = verifyMirOptimizationVocabulary(body, owner);
      !vocabulary.valid()) {
    return vocabulary;
  }
  if (body.entry == 0 || body.entry > body.blocks.size()) {
    return failure(body, owner, "entry block is outside the body");
  }
  if (std::any_of(body.values.begin(), body.values.end(),
                  [](const MirValue &value) {
                    return value.info.type.kind ==
                           SemanticType::FunctionSignature;
                  }) ||
      std::any_of(body.places.begin(), body.places.end(),
                  [](const MirPlace &place) {
                    return place.type.kind == SemanticType::FunctionSignature;
                  })) {
    return failure(
        body, owner,
        "function signature metadata cannot be a runtime value or place");
  }
  if (body.kind == MirBodyKind::HostedStartup) {
    return verifyMirHostedStartupBodyStructure(body, owner);
  }
  // Only a function or a lambda has an async body. Frame residency exists
  // only in a lowered one, whose frame table
  // the program verifier binds it to.
  if ((body.asyncResume && !body.async) ||
      (!body.async && !body.awaitLocations.empty()) ||
      (body.async && body.kind != MirBodyKind::Function &&
       body.kind != MirBodyKind::Lambda) ||
      (!body.asyncResume && std::any_of(body.places.begin(), body.places.end(),
                                        [](const MirPlace &place) {
                                          return place.frameSlot.has_value();
                                        })))
    return failure(body, owner,
                   "frame residency outside a lowered async resume body");
  if (bodyHasHostedStartupProvenance(body)) {
    return failure(body, owner,
                   "source MIR body retains generated hosted-startup "
                   "provenance");
  }

  std::unordered_map<HirValueId, const ConstantValue *>
      expectedProgramConstants;
  for (const MirProgramConstantSubstitution &substitution :
       body.programConstantSubstitutions) {
    if (substitution.hirValue == 0 ||
        !expectedProgramConstants
             .emplace(substitution.hirValue, &substitution.constant)
             .second) {
      return failure(body, owner,
                     "program-constant substitution inventory is invalid");
    }
  }

  // Call-input validation needs every matching obligation, including
  // duplicates. Group once; selecting one arbitrary owner would weaken the
  // independent uniqueness checks below.
  std::unordered_map<HirValueId, std::vector<const MirDropObligation *>>
      valueDropObligations;
  for (const auto &drop : body.dropObligations)
    if (drop.kind == MirDropObligationKind::Value)
      valueDropObligations[drop.value].push_back(&drop);
  const auto dropsForValue =
      [&](HirValueId value) -> std::span<const MirDropObligation *const> {
    const auto found = valueDropObligations.find(value);
    return found == valueDropObligations.end()
               ? std::span<const MirDropObligation *const>{}
               : std::span<const MirDropObligation *const>{found->second};
  };

  const auto validPlace = [&](MirPlaceId id) {
    return body.findPlace(id) != nullptr;
  };
  const auto validLoan = [&](MirLoanId id) {
    return body.findLoan(id) != nullptr;
  };
  const auto validValue = [&](MirValueId id) {
    return body.findValue(id) != nullptr;
  };
  std::unordered_set<HirFullExpressionId> hirFullExpressions;
  for (std::size_t index = 0; index < body.fullExpressions.size(); ++index) {
    const MirFullExpression &expression = body.fullExpressions[index];
    if (expression.id != index + 1 || expression.hirExpression == 0 ||
        (index != 0 && expression.hirExpression <=
                           body.fullExpressions[index - 1].hirExpression) ||
        !hirFullExpressions.insert(expression.hirExpression).second ||
        expression.roots.empty() ||
        ((expression.statement == 0) ==
         (expression.constructorInitializer == 0)) ||
        std::any_of(expression.roots.begin(), expression.roots.end(),
                    [&](HirValueId root) { return root == 0; })) {
      return failure(body, owner,
                     "full-expression table has an invalid identity or root");
    }
  }
  for (std::size_t index = 0; index < body.cleanupBoundaries.size(); ++index) {
    const MirCleanupBoundary &boundary = body.cleanupBoundaries[index];
    std::size_t previous = std::numeric_limits<std::size_t>::max();
    if (boundary.id != index + 1 || boundary.obligations.empty() ||
        boundary.kind >= MirCleanupBoundaryKind::Count) {
      return failure(body, owner,
                     "cleanup-boundary table has an invalid identity");
    }
    for (const MirDropObligationId obligationId : boundary.obligations) {
      const MirDropObligation *obligation =
          body.findDropObligation(obligationId);
      if (obligation == nullptr ||
          (boundary.kind == MirCleanupBoundaryKind::Normal &&
           obligation->kind != MirDropObligationKind::Binding) ||
          obligation->constructionOrder >= previous) {
        return failure(body, owner,
                       "cleanup-boundary obligations are not an exact "
                       "reverse construction sequence");
      }
      previous = obligation->constructionOrder;
    }
  }
  for (std::size_t index = 0; index < body.failureRecords.size(); ++index) {
    const MirFailureRecord &record = body.failureRecords[index];
    // A shared cleanup continuation has a parameter block and no producer.
    const bool validProducer = record.kind == MirFailureRecordKind::Producer &&
                               record.producerBlock != 0 &&
                               record.producerBlock <= body.blocks.size() &&
                               record.producerInstruction != 0 &&
                               record.producerBlock != record.parameterBlock;
    const bool validContinuation =
        record.kind == MirFailureRecordKind::Continuation &&
        record.producerBlock == 0 && record.producerInstruction == 0 &&
        record.hostedStartupOperation == 0;
    if (record.id != index + 1 || (!validProducer && !validContinuation) ||
        record.parameterBlock == 0 ||
        record.parameterBlock > body.blocks.size()) {
      return failure(body, owner,
                     "failure-record table has an invalid identity or edge");
    }
  }
  // Construction routing examines transfers across the entire immutable
  // body. Reuse that decision for every instruction's invoke check.
  const bool routesFailureEdges = mirBodyRoutesFailureEdges(body);
  if ((body.kind == MirBodyKind::Constructor ||
       body.kind == MirBodyKind::FieldInitializers) &&
      !routesFailureEdges && !body.failureRecords.empty()) {
    return failure(body, owner,
                   "construction body with an unarmed subobject transfer "
                   "must not carry defined-failure edges");
  }
  const auto validOperand = [&](const MirOperand &operand) {
    switch (operand.kind) {
    case MirOperandKind::Value: {
      const MirValue *value = body.findValue(operand.value);
      return value != nullptr && operand.place == 0 && operand.loan == 0 &&
             !operand.literal && operand.type == value->info.type;
    }
    case MirOperandKind::Constant:
      return operand.value == 0 && operand.place == 0 && operand.loan == 0 &&
             operand.literal &&
             literalMatchesType(*operand.literal, operand.type);
    case MirOperandKind::Address:
    case MirOperandKind::Copy:
    case MirOperandKind::Move:
    case MirOperandKind::BorrowRead:
    case MirOperandKind::BorrowWrite:
      return operand.value == 0 && operand.loan == 0 && !operand.literal &&
             validPlace(operand.place);
    case MirOperandKind::Loan:
      if (operand.literal || !validLoan(operand.loan)) {
        return false;
      }
      if (operand.value != 0) {
        const MirValue *value = body.findValue(operand.value);
        return operand.place == 0 && value != nullptr &&
               value->info.type == operand.type;
      }
      return operand.place == 0 ||
             (validPlace(operand.place) &&
              ((operand.type.kind == SemanticType::Reference &&
                operand.type.arguments.size() == 1 &&
                body.places[operand.place - 1].type ==
                    operand.type.arguments.front()) ||
               body.places[operand.place - 1].type == operand.type));
    }
    return false;
  };
  const auto isBinaryOperation = [](MirOperation operation) {
    switch (operation) {
    case MirOperation::Comma:
    case MirOperation::Add:
    case MirOperation::Subtract:
    case MirOperation::Multiply:
    case MirOperation::Divide:
    case MirOperation::Remainder:
    case MirOperation::BitwiseAnd:
    case MirOperation::BitwiseOr:
    case MirOperation::BitwiseXor:
    case MirOperation::ShiftLeft:
    case MirOperation::ShiftRight:
    case MirOperation::Equal:
    case MirOperation::NotEqual:
    case MirOperation::Less:
    case MirOperation::LessEqual:
    case MirOperation::Greater:
    case MirOperation::GreaterEqual:
    case MirOperation::Index:
    case MirOperation::PointerAdd:
    case MirOperation::PointerSubtract:
    case MirOperation::PointerDifference:
      return true;
    case MirOperation::None:
    case MirOperation::Literal:
    case MirOperation::EnumConstant:
    case MirOperation::Aggregate:
    case MirOperation::Identity:
    case MirOperation::Convert:
    case MirOperation::Closure:
    case MirOperation::NativeCallback:
    case MirOperation::FunctionItem:
    case MirOperation::PayloadConstruct:
    case MirOperation::PayloadExtract:
    case MirOperation::AddressOf:
    case MirOperation::Positive:
    case MirOperation::Negate:
    case MirOperation::LogicalNot:
    case MirOperation::BitwiseNot:
    case MirOperation::Assign:
    case MirOperation::AddAssign:
    case MirOperation::SubtractAssign:
    case MirOperation::MultiplyAssign:
    case MirOperation::DivideAssign:
    case MirOperation::RemainderAssign:
    case MirOperation::BitwiseAndAssign:
    case MirOperation::BitwiseOrAssign:
    case MirOperation::BitwiseXorAssign:
    case MirOperation::ShiftLeftAssign:
    case MirOperation::ShiftRightAssign:
    case MirOperation::PreIncrement:
    case MirOperation::PreDecrement:
    case MirOperation::PostIncrement:
    case MirOperation::PostDecrement:
    case MirOperation::Count:
      return false;
    }
    return false;
  };
  const auto isUnaryOperation = [](MirOperation operation) {
    switch (operation) {
    case MirOperation::Identity:
    case MirOperation::Convert:
    case MirOperation::Positive:
    case MirOperation::Negate:
    case MirOperation::LogicalNot:
    case MirOperation::BitwiseNot:
    case MirOperation::AddressOf:
      return true;
    default:
      return false;
    }
  };
  const auto isIntegerType = [](const SemanticType &type) {
    switch (type.kind) {
    case SemanticType::Int8:
    case SemanticType::Int16:
    case SemanticType::Int32:
    case SemanticType::Int64:
    case SemanticType::UInt8:
    case SemanticType::UInt16:
    case SemanticType::UInt32:
    case SemanticType::UInt64:
      return true;
    default:
      return false;
    }
  };
  const auto validRawPointer = [](const SemanticType &type) {
    return type.kind == SemanticType::RawPointer &&
           type.arguments.size() == 1 &&
           type.arguments.front() != SemanticType::Void;
  };
  const auto validRawMemberCallReceiver =
      [&](const MirInstruction &instruction) {
        if (instruction.kind != MirInstructionKind::Call) {
          return true;
        }
        const bool rawCall =
            instruction.unsafeOperation == UnsafeOperationKind::RawMember;
        if (!instruction.receiver)
          return !rawCall;
        const MirOperand *receiver = &*instruction.receiver;
        const MirInstruction *stage = nullptr;
        if (receiver->kind == MirOperandKind::Value) {
          const MirValue *value = body.findValue(receiver->value);
          const MirBlock *block = value == nullptr
                                      ? nullptr
                                      : body.findBlock(value->definitionBlock);
          if (block == nullptr)
            return !rawCall;
          for (const auto &candidate : block->instructions)
            if (candidate.id == value->definition)
              stage = &candidate;
          if (stage == nullptr ||
              stage->kind != MirInstructionKind::CallInput ||
              stage->callSite != instruction.callSite ||
              stage->callInputRole != MirCallInputRole::Receiver ||
              stage->operands.size() != 1)
            return !rawCall;
          receiver = &stage->operands.front();
        }
        const MirPlace *place = body.findPlace(receiver->place);
        const bool rawPointee = place != nullptr &&
                                place->root == MirPlaceRootKind::Value &&
                                place->projections.size() == 1 &&
                                place->projections.front().kind ==
                                    MirProjectionKind::RawDereference;
        const bool rawStage =
            rawPointee && stage != nullptr &&
            stage->unsafeOperation == UnsafeOperationKind::RawMember;
        if (!rawCall && !rawStage)
          return true;
        // A declared-unsafe method retains its independently verified caller
        // contract on the call; the stage still owns raw-pointee selection.
        if (!rawCall && instruction.unsafeOperation !=
                            UnsafeOperationKind::DeclaredUnsafeCall)
          return false;
        if (!instruction.rawMemoryAccess || !rawPointee ||
            instruction.receiver->type.kind != SemanticType::Class ||
            (stage != nullptr &&
             (!stage->rawMemoryAccess ||
              stage->unsafeOperation != UnsafeOperationKind::RawMember)))
          return false;
        if (receiver->kind != MirOperandKind::BorrowRead &&
            receiver->kind != MirOperandKind::BorrowWrite)
          return false;
        if (place->type != instruction.receiver->type) {
          return false;
        }
        const MirValue *pointer = body.findValue(place->value);
        return pointer != nullptr && validRawPointer(pointer->info.type) &&
               pointer->info.type.arguments.front() == place->type &&
               pointer->info.type.pointerAccess == place->access &&
               (receiver->kind != MirOperandKind::BorrowWrite ||
                place->access == AccessMode::Mutable);
      };
  const auto validCompute = [&](const MirInstruction &instruction) {
    if (!instruction.result || instruction.operation == MirOperation::None ||
        instruction.operation == MirOperation::Count) {
      return false;
    }
    const MirValue *result = body.findValue(*instruction.result);
    if (result == nullptr) {
      return false;
    }
    const SemanticType &resultType = result->info.type;
    if (instruction.operation == MirOperation::Convert &&
        (resultType.kind == SemanticType::RawPointer ||
         (!instruction.operands.empty() &&
          instruction.operands.front().type.kind == SemanticType::RawPointer)))
      return resultType == instruction.info.type &&
             mir_detail::rawPointerConversion(instruction);
    if (instruction.operation == MirOperation::AddressOf) {
      if (instruction.operands.size() != 1 ||
          instruction.operands.front().kind != MirOperandKind::Address ||
          resultType != instruction.info.type ||
          resultType.kind != SemanticType::RawPointer ||
          resultType.arguments.size() != 1 ||
          resultType.arguments.front() != instruction.operands.front().type) {
        return false;
      }
      const MirPlace *place =
          body.findPlace(instruction.operands.front().place);
      if (place == nullptr || resultType.pointerAccess != place->access)
        return false;
      const bool fixedArraySelection = std::any_of(
          body.places.begin(), body.places.end(), [&](const MirPlace &array) {
            const std::size_t prefix = array.projections.size();
            return array.type.kind == SemanticType::Array &&
                   array.root == place->root &&
                   array.binding == place->binding &&
                   array.symbol == place->symbol &&
                   array.capture == place->capture &&
                   array.temporary == place->temporary &&
                   array.value == place->value && array.loan == place->loan &&
                   prefix < place->projections.size() &&
                   place->projections[prefix].kind ==
                       MirProjectionKind::Index &&
                   std::equal(array.projections.begin(),
                              array.projections.end(),
                              place->projections.begin());
          });
      const bool boundsOrigin =
          instruction.definedFailure.propagation ==
              FailurePropagationKind::None &&
          instruction.definedFailure.localOrigins.size() == 1 &&
          instruction.definedFailure.localOrigins.front().outcomes ==
              std::vector<DefinedFailureOutcome>{
                  {DefinedFailureCode::IndexOutOfBounds,
                   DefinedFailureDetail::FixedArray}};
      return fixedArraySelection ? boundsOrigin
                                 : instruction.definedFailure.empty();
    }
    if (instruction.operation == MirOperation::PointerAdd) {
      if (instruction.operands.size() != 2 || !validRawPointer(resultType)) {
        return false;
      }
      const SemanticType &left = instruction.operands[0].type;
      const SemanticType &right = instruction.operands[1].type;
      return (left == resultType && isIntegerType(right)) ||
             (isIntegerType(left) && right == resultType);
    }
    if (instruction.operation == MirOperation::PointerSubtract) {
      return instruction.operands.size() == 2 && validRawPointer(resultType) &&
             instruction.operands[0].type == resultType &&
             isIntegerType(instruction.operands[1].type);
    }
    if (instruction.operation == MirOperation::PointerDifference) {
      return instruction.operands.size() == 2 &&
             resultType == SemanticType::Int64 &&
             validRawPointer(instruction.operands[0].type) &&
             instruction.operands[0].type == instruction.operands[1].type;
    }
    if (isBinaryOperation(instruction.operation)) {
      return instruction.operands.size() == 2;
    }
    if (instruction.operation == MirOperation::Identity) {
      return instruction.operands.size() == 1 &&
             instruction.operands.front().type == resultType;
    }
    if (isUnaryOperation(instruction.operation)) {
      return instruction.operands.size() == 1;
    }
    switch (instruction.operation) {
    case MirOperation::FunctionItem:
      return instruction.functionTarget && *instruction.functionTarget != 0 &&
             instruction.operands.empty() && resultType.hasFunctionItemShape();
    case MirOperation::NativeCallback:
      return instruction.nativeCallbackAdapter &&
             *instruction.nativeCallbackAdapter != 0 &&
             instruction.operands.empty() &&
             resultType.kind == SemanticType::NativeFunction;
    case MirOperation::Literal: {
      if (instruction.programConstantSubstitution && !instruction.literal) {
        const auto found = expectedProgramConstants.find(instruction.hirValue);
        return found != expectedProgramConstants.end() &&
               std::holds_alternative<ConstantAggregateValue>(*found->second) &&
               programConstantMatchesType(*found->second, resultType) &&
               instruction.operands.empty() &&
               instruction.literalProvenance.kind ==
                   MirLiteralProvenanceKind::Source;
      }
      const MirLiteralProvenance &provenance = instruction.literalProvenance;
      const MirValue *source = provenance.sourceValue == 0
                                   ? nullptr
                                   : body.findValue(provenance.sourceValue);
      const bool computeFoldShape =
          provenance.kind == MirLiteralProvenanceKind::ComputeFold &&
          provenance.sourceValue == 0 && !provenance.sourceValues.empty() &&
          provenance.sourceValues.size() <= 2 &&
          std::all_of(provenance.sourceValues.begin(),
                      provenance.sourceValues.end(),
                      [&](MirValueId sourceValue) {
                        return sourceValue != 0 &&
                               sourceValue != *instruction.result &&
                               body.findValue(sourceValue) != nullptr;
                      });
      const bool sparseConstantShape =
          provenance.kind == MirLiteralProvenanceKind::SparseConstant &&
          provenance.sourceValue == 0 &&
          provenance.sourceOperation != MirOperation::None &&
          provenance.sourceOperation != MirOperation::Literal &&
          !provenance.sourceValues.empty() &&
          std::all_of(provenance.sourceValues.begin(),
                      provenance.sourceValues.end(),
                      [&](MirValueId sourceValue) {
                        return sourceValue != 0 &&
                               body.findValue(sourceValue) != nullptr;
                      });
      // The signed-minimum magnitude is admitted only as the operand of a
      // same-typed negation, possibly through the same-typed identities that
      // grouping parentheses lower to; any other use would observe the
      // wrapped value.
      const auto onlyNegated = [&](const auto &self, MirValueId value,
                                   std::size_t depth) -> bool {
        const auto &uses = body.usesOf(value);
        return depth < 64 && !uses.empty() &&
               std::all_of(
                   uses.begin(), uses.end(),
                   [&](const MirValueUse &use) {
                     if (use.kind != MirValueUseKind::InstructionOperand)
                       return false;
                     const MirBlock *useBlock = body.findBlock(use.block);
                     if (useBlock == nullptr)
                       return false;
                     const auto user =
                         std::find_if(useBlock->instructions.begin(),
                                      useBlock->instructions.end(),
                                      [&](const MirInstruction &candidate) {
                                        return candidate.id == use.instruction;
                                      });
                     if (user == useBlock->instructions.end() ||
                         user->kind != MirInstructionKind::Compute ||
                         user->operands.size() != 1 ||
                         user->info.type != resultType)
                       return false;
                     if (user->operation == MirOperation::Negate)
                       return true;
                     return user->operation == MirOperation::Identity &&
                            user->result &&
                            self(self, *user->result, depth + 1);
                   });
      };
      const bool negatedMinimum =
          instruction.result &&
          provenance.kind == MirLiteralProvenanceKind::Source &&
          onlyNegated(onlyNegated, *instruction.result, 0);
      return instruction.operands.empty() && instruction.literal &&
             literalMatchesType(*instruction.literal, resultType,
                                negatedMinimum) &&
             ((provenance.kind == MirLiteralProvenanceKind::Source &&
               provenance.sourceValue == 0) ||
              (provenance.kind == MirLiteralProvenanceKind::IdentityFold &&
               provenance.sourceValue != 0 &&
               provenance.sourceValue != *instruction.result &&
               source != nullptr && source->info.type == resultType) ||
              computeFoldShape || sparseConstantShape);
    }
    case MirOperation::EnumConstant:
      return instruction.operands.empty() && instruction.enumOwner &&
             *instruction.enumOwner != 0 && instruction.enumValue;
    case MirOperation::Aggregate:
      return true;
    case MirOperation::Closure:
      return instruction.lambdaTarget && *instruction.lambdaTarget != 0 &&
             instruction.closureCaptureTypes.size() ==
                 instruction.operands.size() &&
             instruction.closureCaptureModes.size() ==
                 instruction.operands.size();
    case MirOperation::PayloadConstruct:
      return instruction.enumOwner && instruction.enumVariant &&
             !instruction.payloadIndex && !instruction.payloadExtractionKind &&
             resultType.kind == SemanticType::Enum &&
             resultType.enumId == *instruction.enumOwner;
    case MirOperation::PayloadExtract:
      return instruction.enumOwner && instruction.enumVariant &&
             instruction.payloadIndex && instruction.payloadExtractionKind &&
             instruction.operands.size() == 1 &&
             instruction.operands.front().type.kind == SemanticType::Enum &&
             instruction.operands.front().type.enumId == *instruction.enumOwner;
    default:
      return false;
    }
  };
  const auto validInstructionShape = [&](const MirInstruction &instruction) {
    if (instruction.tombstone) {
      return instruction == makeMirInstructionTombstone(instruction);
    }
    if (instruction.payloadExtractionKind &&
        (instruction.kind != MirInstructionKind::Compute ||
         instruction.operation != MirOperation::PayloadExtract)) {
      return false;
    }
    if (instruction.destination &&
        (instruction.kind == MirInstructionKind::Assign ||
         instruction.kind == MirInstructionKind::CleanupBeforeAssign)) {
      const auto *destination = body.findPlace(*instruction.destination);
      if (destination && destination->root == MirPlaceRootKind::Value &&
          !destination->projections.empty() &&
          (destination->projections.front().kind ==
               MirProjectionKind::RawDereference ||
           destination->projections.front().kind ==
               MirProjectionKind::RawIndex)) {
        if (!instruction.rawMemoryAccess)
          return false;
        if (instruction.kind == MirInstructionKind::Assign &&
            instruction.unsafeOperation !=
                UnsafeOperationKind::RawDereference &&
            instruction.unsafeOperation != UnsafeOperationKind::RawIndex &&
            instruction.unsafeOperation != UnsafeOperationKind::RawMember &&
            instruction.unsafeOperation != UnsafeOperationKind::UnionMember)
          return false;
      }
    }
    if ((instruction.intrinsic == IntrinsicKind::TextViewFromAddress ||
         instruction.intrinsic == IntrinsicKind::CStringFromAddress) &&
        !mir_detail::textAddressResultLoan(body, instruction))
      return false;
    const bool hasResult = instruction.result.has_value();
    const bool noOperation = instruction.operation == MirOperation::None;
    if (instruction.nativeCalleeType) {
      const auto &signature = *instruction.nativeCalleeType;
      const auto parameters = signature.nativeFunctionParameterTypes();
      if (!signature.hasNativeFunctionShape() ||
          instruction.kind != MirInstructionKind::Call ||
          instruction.unsafeOperation !=
              UnsafeOperationKind::ForeignPointerCall ||
          !instruction.receiver || instruction.receiver->type != signature ||
          instruction.functionTarget || instruction.constructorTarget ||
          instruction.lambdaTarget || instruction.bodyTarget ||
          instruction.intrinsic != IntrinsicKind::None ||
          instruction.callableInvocation !=
              CallableInvocationCapability::Read ||
          instruction.info.type != *signature.nativeFunctionReturnType() ||
          instruction.parameterTypes.size() != parameters.size() ||
          !std::equal(parameters.begin(), parameters.end(),
                      instruction.parameterTypes.begin()))
        return false;
    }
    const bool callable = instruction.kind == MirInstructionKind::Call ||
                          instruction.kind == MirInstructionKind::Construct;
    if (const auto arithmetic =
            integerArithmeticIntrinsic(instruction.intrinsic)) {
      if (instruction.kind != MirInstructionKind::Call || !instruction.result ||
          instruction.receiver || instruction.destination ||
          instruction.functionTarget || instruction.constructorTarget ||
          instruction.lambdaTarget || instruction.bodyTarget ||
          instruction.operands.size() != 2 ||
          instruction.parameterTypes.size() != 2 ||
          !constantIntegerDomain(instruction.operands[0].type) ||
          instruction.operands[0].type != instruction.operands[1].type ||
          instruction.parameterTypes[0] != instruction.operands[0].type ||
          instruction.parameterTypes[1] != instruction.operands[1].type ||
          instruction.info.type !=
              (arithmetic->mode == IntegerArithmeticMode::OverflowPredicate
                   ? SemanticType::Bool
                   : instruction.operands[0].type) ||
          instruction.info.category != ValueCategory::Value ||
          instruction.definedFailure.mayUnwind() ||
          !instruction.localFailureSites.empty() ||
          !instruction.lifecycle.empty())
        return false;
    }
    const bool stagedPayload = stagedPayloadConstruction(instruction);
    if (!instruction.borrowFields.empty() &&
        (!callable || instruction.borrowOrigin == BorrowOriginKind::None ||
         instruction.intrinsic != IntrinsicKind::None ||
         (!instruction.functionTarget && !instruction.constructorTarget)))
      return false;
    const bool callInput = instruction.kind == MirInstructionKind::CallInput;
    const bool baseCallInput =
        callInput && body.kind == MirBodyKind::Constructor &&
        instruction.constructorInitializer != 0 && instruction.callSite == 0 &&
        instruction.callInputRole == MirCallInputRole::Argument;
    const bool targetlessBorrowProbe =
        instruction.kind == MirInstructionKind::Call &&
        instruction.parameterTypes.empty() && instruction.lifecycle.empty() &&
        !instruction.functionTarget && !instruction.constructorTarget &&
        !instruction.lambdaTarget;
    const bool sourceLocationIntrinsic =
        instruction.intrinsic == IntrinsicKind::SourceFileName ||
        instruction.intrinsic == IntrinsicKind::SourceFunctionName ||
        instruction.intrinsic == IntrinsicKind::SourceLine ||
        instruction.intrinsic == IntrinsicKind::SourceColumn;
    const bool sourceLocationText =
        instruction.intrinsic == IntrinsicKind::SourceFileName ||
        instruction.intrinsic == IntrinsicKind::SourceFunctionName;
    const SemanticType sourceLocationResult =
        sourceLocationText ? SemanticType::StringView : SemanticType::UInt32;
    const MirPlace *successResultDestination =
        instruction.successResultDestination
            ? body.findPlace(*instruction.successResultDestination)
            : nullptr;
    if ((instruction.noNormalBorrowResult &&
         (instruction.kind != MirInstructionKind::Call ||
          !instruction.neverReturns || !instruction.functionTarget ||
          instruction.intrinsic != IntrinsicKind::None ||
          instruction.dispatch != CallDispatch::Static || instruction.result ||
          instruction.loan || instruction.successResultDrop ||
          instruction.successResultDestination)) ||
        (instruction.intrinsicCallContract &&
         (instruction.kind != MirInstructionKind::Call ||
          instruction.functionTarget ||
          instruction.intrinsicCallContract->declaration() == 0 ||
          instruction.intrinsicCallContract->snapshot() == 0 ||
          instruction.intrinsicCallContract->intrinsic() ==
              IntrinsicKind::None ||
          instruction.intrinsicCallContract->intrinsic() !=
              instruction.intrinsic ||
          instruction.intrinsicCallContract->neverReturns() !=
              instruction.neverReturns ||
          instruction.intrinsicCallContract->tracksCaller() !=
              instruction.tracksCaller)) ||
        (instruction.kind != MirInstructionKind::Call &&
         (instruction.neverReturns || instruction.tracksCaller)) ||
        (instruction.tracksCaller != instruction.callerLocation.has_value()) ||
        (instruction.tracksCaller != (instruction.callerLocationSite != 0)) ||
        (instruction.forwardsCallerLocation !=
         (instruction.tracksCaller && body.hasCallerLocation)) ||
        (instruction.callerLocation &&
         (instruction.callerLocation->sourceUnit == 0 ||
          instruction.callerLocation->end <=
              instruction.callerLocation->start ||
          instruction.callerLocation->line < 1)) ||
        ((instruction.neverReturns || instruction.tracksCaller) &&
         !instruction.functionTarget && !instruction.intrinsicCallContract &&
         !intrinsicTerminalFailureOutcome(instruction.intrinsic)) ||
        (instruction.ownership &&
         instruction.ownership->kind == OwnershipEventKind::ConsumeReceiver &&
         (!callInput ||
          instruction.callInputKind != HirCallInputKind::RetainedReceiver)) ||
        (instruction.retainedOwnerPlace &&
         (!callInput ||
          instruction.callInputKind != HirCallInputKind::RetainedReceiver)) ||
        !validSynchronizationOperation(instruction.synchronization) ||
        (instruction.replacementCleanup &&
         instruction.kind != MirInstructionKind::CleanupBeforeAssign) ||
        (instruction.replacementPair != 0 &&
         instruction.kind != MirInstructionKind::CleanupBeforeAssign &&
         instruction.kind != MirInstructionKind::Assign) ||
        (instruction.constructorInitializer != 0 &&
         (body.kind != MirBodyKind::Constructor ||
          (instruction.kind != MirInstructionKind::Initialize &&
           instruction.kind != MirInstructionKind::InitializeBase &&
           !baseCallInput))) ||
        (instruction.synchronization.kind !=
             SynchronizationOperationKind::None &&
         instruction.kind != MirInstructionKind::Call) ||
        (callable && !targetlessBorrowProbe &&
         instruction.parameterTypes.size() != instruction.operands.size()) ||
        (!callable && !stagedPayload &&
         instruction.kind != MirInstructionKind::InitializeBase &&
         !instruction.parameterTypes.empty()) ||
        (callInput != instruction.callInputRole.has_value()) ||
        (callInput && instruction.callSite == 0 && !baseCallInput) ||
        (!callInput && instruction.defaultArgument) ||
        (instruction.defaultArgument &&
         instruction.callInputRole != MirCallInputRole::Argument) ||
        (!callInput && instruction.preparedParameterDrop) ||
        (instruction.kind != MirInstructionKind::Call &&
         instruction.kind != MirInstructionKind::Construct &&
         instruction.kind != MirInstructionKind::AllocateObject &&
         instruction.kind != MirInstructionKind::InitializeBase &&
         !(instruction.kind == MirInstructionKind::Compute &&
           isPassiveScalarValueType(instruction.info.type)) &&
         instruction.successResultDrop) ||
        (instruction.kind != MirInstructionKind::Call &&
         instruction.kind != MirInstructionKind::Construct &&
         instruction.successResultDestination) ||
        (instruction.successResultDrop &&
         instruction.successResultDestination) ||
        (instruction.successResultDestination &&
         (successResultDestination == nullptr ||
          successResultDestination->root != MirPlaceRootKind::Binding ||
          !successResultDestination->projections.empty() ||
          successResultDestination->type != instruction.info.type)) ||
        (!callInput && instruction.callInputIndex != 0) ||
        (instruction.designatedOrdinal &&
         (!callInput ||
          instruction.callInputRole != MirCallInputRole::Argument ||
          !instruction.callSite || instruction.defaultArgument)) ||
        (!callInput && instruction.callInputRole) ||
        (instruction.kind != MirInstructionKind::CallInput &&
         instruction.kind != MirInstructionKind::Call &&
         instruction.kind != MirInstructionKind::Construct && !stagedPayload &&
         instruction.callSite != 0) ||
        ((instruction.kind == MirInstructionKind::Call ||
          instruction.kind == MirInstructionKind::Construct) &&
         instruction.callSite != 0 &&
         instruction.callSite != instruction.hirValue) ||
        (instruction.kind != MirInstructionKind::Call &&
         (instruction.callableInvocation || instruction.callableBoundary ||
          !instruction.callableArguments.empty())) ||
        (instruction.operation != MirOperation::Closure &&
         (!instruction.closureCaptureTypes.empty() ||
          !instruction.closureCaptureModes.empty())) ||
        ((instruction.operation == MirOperation::NativeCallback) !=
         instruction.nativeCallbackAdapter.has_value()) ||
        (instruction.earlyExitFullExpressionEnd &&
         (instruction.kind != MirInstructionKind::Lifecycle ||
          instruction.fullExpressionEnd == 0 ||
          instruction.cleanupBoundaryEnd != 0)) ||
        (instruction.operation != MirOperation::Literal &&
         instruction.literal.has_value()) ||
        (instruction.operation != MirOperation::Literal &&
         (instruction.literalProvenance.kind !=
              MirLiteralProvenanceKind::None ||
          instruction.literalProvenance.sourceValue != 0)) ||
        (instruction.programConstantSubstitution &&
         (instruction.kind != MirInstructionKind::Compute ||
          (instruction.operation != MirOperation::Literal &&
           instruction.operation != MirOperation::EnumConstant &&
           instruction.operation != MirOperation::Negate))) ||
        (instruction.kind != MirInstructionKind::EnsureThreadLocal &&
         instruction.threadLocalStorage != 0) ||
        (instruction.kind != MirInstructionKind::CallBody &&
         instruction.kind != MirInstructionKind::EnsureThreadLocal &&
         instruction.bodyTarget.has_value()) ||
        (instruction.sourceLocation.has_value() != sourceLocationIntrinsic) ||
        (sourceLocationIntrinsic &&
         (instruction.kind != MirInstructionKind::Call || !instruction.result ||
          instruction.info.type != sourceLocationResult ||
          instruction.info.category != ValueCategory::Value ||
          instruction.receiver || !instruction.operands.empty() ||
          !instruction.parameterTypes.empty() || instruction.functionTarget ||
          instruction.constructorTarget || instruction.lambdaTarget ||
          instruction.bodyTarget || instruction.callableInvocation ||
          instruction.callableBoundary ||
          !instruction.callableArguments.empty() ||
          instruction.synchronization.kind !=
              SynchronizationOperationKind::None ||
          !instruction.definedFailure.empty() ||
          !instruction.localFailureSites.empty() ||
          !instruction.lifecycle.empty()))) {
      return false;
    }
    if (simdIntrinsic(instruction.intrinsic)) {
      if (instruction.kind != MirInstructionKind::Call || instruction.result ||
          instruction.info.type != SemanticType::Void || instruction.receiver ||
          instruction.functionTarget || instruction.constructorTarget ||
          instruction.lambdaTarget || instruction.bodyTarget ||
          instruction.callableInvocation || instruction.callableBoundary ||
          instruction.loan || instruction.borrowPlace ||
          instruction.borrowOrigin != BorrowOriginKind::None ||
          !instruction.borrowArguments.empty() ||
          instruction.synchronization.kind !=
              SynchronizationOperationKind::None ||
          !instruction.callableArguments.empty() ||
          !instruction.definedFailure.empty() ||
          !instruction.localFailureSites.empty() ||
          !instruction.lifecycle.empty() || instruction.operands.size() != 3 ||
          instruction.parameterTypes.size() != 3)
        return false;
      std::array<SemanticType, 3> arrays;
      for (std::size_t index = 0; index < 3; ++index) {
        const SemanticType &parameter = instruction.parameterTypes[index];
        const MirOperand &operand = instruction.operands[index];
        if (parameter.kind != SemanticType::Reference ||
            parameter.arguments.size() != 1 ||
            parameter.referenceAccess !=
                (index == 2 ? AccessMode::Mutable : AccessMode::ReadOnly) ||
            operand.type != parameter ||
            operand.kind != (index == 2 ? MirOperandKind::BorrowWrite
                                        : MirOperandKind::BorrowRead))
          return false;
        const MirPlace *place = body.findPlace(operand.place);
        arrays[index] = parameter.arguments[0];
        if (place == nullptr || place->type != arrays[index] ||
            (index == 2 && place->access != AccessMode::Mutable) ||
            arrays[index].kind != SemanticType::Array ||
            arrays[index].arguments.size() != 1 ||
            arrays[index].arrayLengthParameterId != 0 ||
            arrays[index].arrayLength < 1 || arrays[index].arrayLength > 64)
          return false;
      }
      if (arrays[0] != arrays[1] ||
          (arrays[0].arguments[0] != SemanticType::Float &&
           arrays[0].arguments[0] != SemanticType::Double) ||
          arrays[0].arrayLength != arrays[2].arrayLength ||
          arrays[2].arguments[0] !=
              (simdComparisonIntrinsic(instruction.intrinsic)
                   ? SemanticType::Bool
                   : arrays[0].arguments[0]))
        return false;
    }
    const auto validCallableInvocation = [&]() {
      if (!instruction.callableInvocation) {
        return !instruction.callableBoundary;
      }
      if (*instruction.callableInvocation ==
          CallableInvocationCapability::Once) {
        return instruction.receiver &&
               consumedCallableReceiver(body, *instruction.receiver,
                                        MirValueUseKind::InstructionReceiver,
                                        instruction.id);
      }
      if (!instruction.receiver) {
        return false;
      }
      if (instruction.receiver->kind == MirOperandKind::Value ||
          instruction.receiver->kind == MirOperandKind::Move ||
          (*instruction.callableInvocation ==
               CallableInvocationCapability::Read &&
           (instruction.receiver->kind == MirOperandKind::BorrowRead ||
            instruction.receiver->kind == MirOperandKind::BorrowWrite))) {
        return true;
      }
      if (*instruction.callableInvocation ==
              CallableInvocationCapability::Mutable &&
          instruction.receiver->kind == MirOperandKind::BorrowWrite) {
        return true;
      }
      if (instruction.receiver->kind != MirOperandKind::Loan) {
        return false;
      }
      const MirLoan *loan = body.findLoan(instruction.receiver->loan);
      return loan != nullptr && (*instruction.callableInvocation ==
                                     CallableInvocationCapability::Read ||
                                 loan->access == AccessMode::Mutable);
    };
    const auto sameCallInputTraits = [](const SemanticTypeTraits &left,
                                        const SemanticTypeTraits &right) {
      return left.ownership == right.ownership && left.drop == right.drop &&
             left.copyable == right.copyable && left.movable == right.movable &&
             left.copyAssignable == right.copyAssignable &&
             left.moveAssignable == right.moveAssignable &&
             left.containsBorrowedState == right.containsBorrowedState &&
             left.transferCapable == right.transferCapable &&
             left.shareCapable == right.shareCapable &&
             left.relocation == right.relocation;
    };
    const auto validOwnedValueInputType = [](const ExpressionInfo &info) {
      return info.type.kind == SemanticType::Class ||
             info.type.kind == SemanticType::Lambda ||
             (info.type.kind == SemanticType::Enum &&
              info.traits.drop == DropKind::Lexical);
    };
    const auto validOwnedCopyInput = [&](const MirInstruction &input,
                                         const MirOperand &operand) {
      const MirPlace *place = body.findPlace(operand.place);
      // Entry-owned pack elements have one canonical lifetime place shared
      // by every expansion. Unlike expression-local projections, that place
      // has no single HIR expression origin; its exact entry obligation is
      // the source identity.
      const bool entryPackElement =
          place != nullptr && place->sourceValue == 0 &&
          place->root == MirPlaceRootKind::Binding &&
          place->initiallyAvailable && place->projections.size() == 1 &&
          place->projections.front().kind == MirProjectionKind::PackElement &&
          std::count_if(body.dropObligations.begin(),
                        body.dropObligations.end(),
                        [&](const MirDropObligation &drop) {
                          return drop.kind == MirDropObligationKind::Binding &&
                                 drop.binding == place->binding &&
                                 drop.place == place->id &&
                                 drop.initiallyActive &&
                                 drop.dropType.type == input.info.type;
                        }) == 1;
      const bool exactSource =
          validOwnedValueInputType(input.info) && input.info.traits.copyable &&
          (!input.info.traits.containsBorrowedState ||
           input.info.type.kind == SemanticType::Class ||
           input.info.type.kind == SemanticType::Enum) &&
          operand.kind == MirOperandKind::Copy && place != nullptr &&
          place->type == input.info.type &&
          (place->sourceValue == input.hirValue || entryPackElement) &&
          place->traits.copyable &&
          sameCallInputTraits(place->traits, input.info.traits);
      if (!exactSource) {
        return false;
      }
      if (!input.preparedParameterDrop) {
        return !input.destination && input.lifecycle.empty();
      }
      const MirDropObligation *prepared =
          body.findDropObligation(*input.preparedParameterDrop);
      return prepared != nullptr &&
             prepared->kind == MirDropObligationKind::PreparedParameter &&
             input.destination == prepared->place &&
             prepared->dropType.type == input.info.type &&
             input.lifecycle.size() == 1 &&
             input.lifecycle.front().kind ==
                 MirLifecycleEventKind::Initialize &&
             input.lifecycle.front().source == 0 &&
             input.lifecycle.front().target == prepared->id;
    };
    const auto validOwnedMoveInput = [&](const MirInstruction &input,
                                         const MirOperand &operand) {
      if (!validOwnedValueInputType(input.info) || !input.info.traits.movable ||
          (input.info.traits.containsBorrowedState &&
           input.info.type.kind != SemanticType::Class &&
           input.info.type.kind != SemanticType::Enum &&
           input.info.type.kind != SemanticType::Lambda) ||
          operand.kind != MirOperandKind::Value) {
        return false;
      }
      const MirValue *source = body.findValue(operand.value);
      const MirInstruction *definition =
          source == nullptr ? nullptr
                            : linearValueDefinition(body, operand.value);
      if (source == nullptr || definition == nullptr ||
          source->sourceValue != input.hirValue ||
          source->info.type != input.info.type ||
          source->info.category != ValueCategory::Value ||
          definition->hirValue != input.hirValue ||
          definition->kind == MirInstructionKind::Load ||
          definition->kind == MirInstructionKind::CallInput ||
          !sameCallInputTraits(source->info.traits, input.info.traits) ||
          !sameCallInputTraits(definition->info.traits, input.info.traits)) {
        return false;
      }
      if (input.info.type.kind == SemanticType::Lambda &&
          input.info.traits.containsBorrowedState) {
        const auto *dependency = body.findLoan(definition->loan.value_or(0));
        // Only the exact fresh closure producer can transfer a captured
        // dependency group through this stage. The program verifier checks
        // each capture identity/origin/access and the confined callee contract;
        // ordinary loan dataflow must keep that group live through invocation.
        if (input.callInputRole != MirCallInputRole::Argument ||
            definition->kind != MirInstructionKind::Compute ||
            definition->operation != MirOperation::Closure ||
            !definition->lambdaTarget || definition->functionTarget ||
            definition->constructorTarget || dependency == nullptr ||
            dependency->kind != MirLoanKind::Stored || dependency->entry ||
            dependency->escapes || !dependency->carriers.empty() ||
            dependency->storedField != 0 ||
            dependency->producedBy != definition->hirValue ||
            definition->closureCaptureTypes.empty() ||
            definition->closureCaptureTypes.size() !=
                definition->operands.size() ||
            definition->closureCaptureModes.size() !=
                definition->operands.size())
          return false;
      }
      std::vector<MirDropObligationId> obligations;
      for (const auto *obligation : dropsForValue(source->sourceValue)) {
        if (obligation->dropType.type == input.info.type) {
          obligations.push_back(obligation->id);
        }
      }
      if (input.preparedParameterDrop) {
        const MirDropObligation *prepared =
            body.findDropObligation(*input.preparedParameterDrop);
        // A concrete pack expansion stages a selected element directly from
        // its owning parameter. The adjacent Move/CallInput pair has no
        // separately materialized HIR temporary; retain the exact binding's
        // lifecycle transfer instead of inventing an unowned value.
        const MirPlace *movedPack =
            definition->kind == MirInstructionKind::Move &&
                    definition->operands.size() == 1 &&
                    definition->operands.front().kind == MirOperandKind::Move
                ? body.findPlace(definition->operands.front().place)
                : nullptr;
        const bool packProjection =
            movedPack != nullptr &&
            movedPack->root == MirPlaceRootKind::Binding &&
            movedPack->projections.size() == 1 &&
            movedPack->projections.front().kind ==
                MirProjectionKind::PackElement;
        bool adjacentPackMove = false;
        if (packProjection) {
          for (const MirBlock &block : body.blocks)
            for (std::size_t index = 1; index < block.instructions.size();
                 ++index)
              if (block.instructions[index].id == input.id &&
                  block.instructions[index - 1].id == definition->id)
                adjacentPackMove = true;
        }
        const MirDropObligation *packDrop = nullptr;
        // A special-member construction may also move a pack element, but
        // first owns its result under a full-expression obligation. Its call
        // stage reparents that result; only a direct pack argument moves the
        // binding straight into the prepared parameter.
        if (adjacentPackMove && obligations.empty() &&
            definition->lifecycle.empty())
          for (const MirDropObligation &drop : body.dropObligations)
            if (drop.kind == MirDropObligationKind::Binding &&
                drop.place == movedPack->id)
              packDrop = &drop;
        const bool exactLifecycle =
            packDrop != nullptr
                ? obligations.empty() && input.lifecycle.size() == 1 &&
                      input.lifecycle.front().kind ==
                          MirLifecycleEventKind::Move &&
                      input.lifecycle.front().source == packDrop->id
            : obligations.empty()
                ? input.lifecycle.size() == 1 &&
                      input.lifecycle.front().kind ==
                          MirLifecycleEventKind::Initialize &&
                      input.lifecycle.front().source == 0
                : obligations.size() == 1 && input.lifecycle.size() == 1 &&
                      input.lifecycle.front().kind ==
                          MirLifecycleEventKind::Reparent &&
                      input.lifecycle.front().source == obligations.front();
        return prepared != nullptr && exactLifecycle &&
               prepared->kind == MirDropObligationKind::PreparedParameter &&
               input.destination == prepared->place &&
               prepared->dropType.type == input.info.type &&
               input.lifecycle.front().target == prepared->id &&
               !input.lifecycle.front().conditional;
      }
      if (obligations.empty()) {
        return !input.destination && input.lifecycle.empty();
      }
      // An explicitly moved receiver remains a caller-owned temporary until
      // full-expression cleanup. Invocation uses that exact value; unlike a
      // by-value argument, it does not transfer the obligation to the callee.
      if (input.callInputRole == MirCallInputRole::Receiver &&
          definition->kind == MirInstructionKind::Move) {
        return !input.destination && obligations.size() == 1 &&
               input.lifecycle.empty();
      }
      return !input.destination && obligations.size() == 1 &&
             input.lifecycle.size() == 1 &&
             input.lifecycle.front().kind ==
                 MirLifecycleEventKind::TransferOut &&
             input.lifecycle.front().source == obligations.front() &&
             input.lifecycle.front().target == 0 &&
             !input.lifecycle.front().conditional;
    };
    const auto validBorrowedTemporaryMoveInput =
        [&](const MirInstruction &input, const MirOperand &operand) {
          if (input.callInputRole != MirCallInputRole::Argument || input.loan ||
              (input.info.type.kind != SemanticType::Class &&
               input.info.type.kind != SemanticType::Enum) ||
              !input.info.traits.movable ||
              !input.info.traits.containsBorrowedState ||
              operand.kind != MirOperandKind::Value) {
            return false;
          }
          const MirValue *source = body.findValue(operand.value);
          const MirInstruction *producer =
              source == nullptr ? nullptr
                                : linearValueDefinition(body, operand.value);
          if (source == nullptr || producer == nullptr ||
              source->sourceValue != input.hirValue ||
              source->info.type != input.info.type ||
              source->info.category != ValueCategory::Value ||
              !source->info.traits.containsBorrowedState ||
              !sameCallInputTraits(source->info.traits, input.info.traits) ||
              producer->kind != MirInstructionKind::Call ||
              !producer->functionTarget || producer->constructorTarget ||
              producer->lambdaTarget || producer->bodyTarget ||
              producer->callableInvocation ==
                  CallableInvocationCapability::Once ||
              producer->intrinsic != IntrinsicKind::None || !producer->result ||
              *producer->result != source->id ||
              producer->hirValue != input.hirValue ||
              producer->borrowOrigin == BorrowOriginKind::None ||
              !sameCallInputTraits(producer->info.traits, input.info.traits)) {
            return false;
          }
          const bool copiedContents =
              mir_detail::copiedReferenceCallResult(*producer, program);
          const MirLoan *retained =
              producer->loan ? body.findLoan(*producer->loan) : nullptr;
          const MirPlace *loanSource =
              retained == nullptr ? nullptr : body.findPlace(retained->source);
          // The call may store the temporary's group in a caller's local,
          // which then carries the group and keeps it active longer.
          if (!copiedContents &&
              (retained == nullptr || loanSource == nullptr ||
               retained->kind != MirLoanKind::Stored || retained->entry ||
               retained->escapes || retained->storedField != 0 ||
               retained->producedBy != input.hirValue)) {
            return false;
          }

          const MirDropObligation *drop = nullptr;
          const MirPlace *slot = nullptr;
          for (const MirDropObligation &candidate : body.dropObligations) {
            if (candidate.kind != MirDropObligationKind::Value ||
                candidate.value != source->sourceValue ||
                candidate.dropType.type != input.info.type) {
              continue;
            }
            if (drop != nullptr) {
              return false;
            }
            drop = &candidate;
            slot = body.findPlace(candidate.place);
          }
          const MirDropObligation *prepared =
              input.preparedParameterDrop
                  ? body.findDropObligation(*input.preparedParameterDrop)
                  : nullptr;
          const bool preparedTransfer =
              prepared != nullptr && drop != nullptr &&
              prepared->kind == MirDropObligationKind::PreparedParameter &&
              !prepared->initiallyActive &&
              input.destination == prepared->place &&
              prepared->dropType == drop->dropType &&
              input.lifecycle.size() == 1 &&
              input.lifecycle.front().kind == MirLifecycleEventKind::Reparent &&
              input.lifecycle.front().target == prepared->id;
          const bool directTransfer = !input.preparedParameterDrop &&
                                      !input.destination &&
                                      input.lifecycle.size() == 1 &&
                                      input.lifecycle.front().kind ==
                                          MirLifecycleEventKind::TransferOut &&
                                      input.lifecycle.front().target == 0;
          // A failure-capable producer arms the temporary's obligation on
          // its Invoke success edge; a failure-free one initializes it with
          // its own lifecycle event.
          const bool activated =
              drop != nullptr &&
              (producer->successResultDrop
                   ? *producer->successResultDrop == drop->id
                   : std::any_of(
                         producer->lifecycle.begin(), producer->lifecycle.end(),
                         [&](const MirLifecycleEvent &event) {
                           return event.kind ==
                                      MirLifecycleEventKind::Initialize &&
                                  event.source == 0 &&
                                  event.target == drop->id &&
                                  !event.conditional && !event.failureCleanup;
                         }));
          return drop != nullptr && slot != nullptr && activated &&
                 slot->root == MirPlaceRootKind::Value &&
                 slot->value == source->id && slot->projections.empty() &&
                 slot->type == input.info.type &&
                 slot->traits.containsBorrowedState &&
                 (preparedTransfer || directTransfer) &&
                 input.lifecycle.front().source == drop->id &&
                 !input.lifecycle.front().conditional &&
                 !input.lifecycle.front().failureCleanup;
        };
    const auto validTemporaryReceiverInput = [&](const MirInstruction &input,
                                                 const MirOperand &operand,
                                                 MirOperandKind
                                                     expectedOperand) {
      if (!input.callInputRole ||
          *input.callInputRole != MirCallInputRole::Receiver ||
          input.preparedParameterDrop || input.destination ||
          !input.lifecycle.empty() ||
          input.info.type.kind != SemanticType::Class ||
          input.info.category != ValueCategory::Value ||
          operand.kind != expectedOperand) {
        return false;
      }
      const MirPlace *place = body.findPlace(operand.place);
      const MirTemporaryMaterialization materialization =
          place == nullptr
              ? MirTemporaryMaterialization{}
              : findMirTemporaryMaterialization(body, *place, input.hirValue);
      const MirValue *source = materialization.value;
      const MirInstruction *producer = materialization.producer;
      if (input.info.traits.containsBorrowedState) {
        const auto carrier =
            place == nullptr ? MirTemporaryCarrierDependency{}
                             : findMirTemporaryCarrierDependency(body, *place);
        const auto *shell = body.findLoan(input.loan.value_or(0));
        if (!carrier || shell == nullptr ||
            shell->kind != MirLoanKind::CallArgument ||
            shell->source != place->id || shell->parent != 0 ||
            shell->storedDependency != carrier.loan->id ||
            shell->producedBy != input.callSite ||
            shell->access != (expectedOperand == MirOperandKind::BorrowWrite
                                  ? AccessMode::Mutable
                                  : AccessMode::ReadOnly) ||
            !producer || producer->dispatch != CallDispatch::Static ||
            (producer->intrinsic != IntrinsicKind::None &&
             !mir_detail::taskTake(*producer)) ||
            // An async lambda's call also publishes a borrowing task.
            (producer->kind == MirInstructionKind::Call
                 ? !mir_detail::taskTake(*producer) &&
                       producer->functionTarget.has_value() ==
                           producer->lambdaTarget.has_value()
                 : producer->lambdaTarget ||
                       producer->kind != MirInstructionKind::Construct ||
                       !producer->constructorTarget ||
                       producer->constructorKind !=
                           ConstructorKind::Ordinary)) {
          return false;
        }
      }
      const bool ordinaryConstruction =
          producer != nullptr &&
          producer->kind == MirInstructionKind::Construct &&
          producer->constructorKind == ConstructorKind::Ordinary &&
          producer->constructorTarget && !producer->functionTarget &&
          !producer->lambdaTarget && producer->intrinsic == IntrinsicKind::None;
      const bool ordinaryCall =
          producer != nullptr && producer->kind == MirInstructionKind::Call &&
          producer->functionTarget && !producer->constructorTarget &&
          !producer->lambdaTarget && producer->intrinsic == IntrinsicKind::None;
      const bool lambdaCall =
          producer != nullptr && producer->kind == MirInstructionKind::Call &&
          producer->lambdaTarget && !producer->functionTarget &&
          !producer->constructorTarget &&
          producer->intrinsic == IntrinsicKind::None;
      const bool specialConstruction =
          producer != nullptr &&
          producer->kind == MirInstructionKind::Construct &&
          producer->constructorKind != ConstructorKind::Ordinary &&
          !producer->constructorTarget && !producer->functionTarget &&
          !producer->lambdaTarget && producer->intrinsic == IntrinsicKind::None;
      const bool joinedTemporary =
          producer != nullptr && place != nullptr &&
          place->root == MirPlaceRootKind::Temporary &&
          (producer->kind == MirInstructionKind::Load ||
           producer->kind == MirInstructionKind::Move);
      // An explicit generated Construct has no source constructor instance.
      // The program verifier additionally requires
      // the exact concrete owner's generated default-constructor status.
      const bool generatedDefault =
          producer != nullptr &&
          mir_detail::generatedDefaultConstruction(*producer);
      if (place == nullptr || source == nullptr || producer == nullptr ||
          place->access != AccessMode::Mutable ||
          place->sourceValue != input.hirValue ||
          place->type != input.info.type ||
          !sameCallInputTraits(place->traits, input.info.traits) ||
          source->sourceValue != input.hirValue ||
          source->info.type != input.info.type ||
          source->info.category != ValueCategory::Value ||
          !sameCallInputTraits(source->info.traits, input.info.traits) ||
          !producer->result || *producer->result != source->id ||
          producer->hirValue != input.hirValue ||
          producer->info.type != input.info.type ||
          producer->info.category != ValueCategory::Value ||
          !sameCallInputTraits(producer->info.traits, input.info.traits) ||
          (!ordinaryConstruction && !ordinaryCall && !lambdaCall &&
           !mir_detail::taskTake(*producer) && !specialConstruction &&
           !generatedDefault && !joinedTemporary)) {
        return false;
      }

      const auto obligations = dropsForValue(input.hirValue);
      if (obligations.size() != 1 ||
          obligations.front()->place != operand.place ||
          obligations.front()->dropType.type != input.info.type ||
          obligations.front()->hirFullExpression == 0 ||
          obligations.front()->fullExpression == 0) {
        return false;
      }
      const MirDropObligationId obligation = obligations.front()->id;
      // The join temporary is initialized on its incoming edges. Ordinary
      // initialization and lifecycle dataflow prove it live at this stage.
      return joinedTemporary || producer->successResultDrop == obligation ||
             std::any_of(
                 producer->lifecycle.begin(), producer->lifecycle.end(),
                 [&](const MirLifecycleEvent &event) {
                   return event.target == obligation &&
                          (event.kind == MirLifecycleEventKind::Initialize ||
                           event.kind == MirLifecycleEventKind::Reparent ||
                           event.kind == MirLifecycleEventKind::Move);
                 });
    };
    const auto validTemporaryArgumentInput = [&](const MirInstruction &input,
                                                 const MirOperand &operand) {
      if (!input.callInputRole ||
          *input.callInputRole != MirCallInputRole::Argument ||
          input.defaultArgument || input.preparedParameterDrop ||
          input.destination || !input.lifecycle.empty() || !input.loan ||
          input.info.type.kind != SemanticType::Reference ||
          input.info.type.referenceAccess != AccessMode::ReadOnly ||
          input.info.type.arguments.size() != 1 ||
          !isTemporaryBorrowReferentType(input.info.type.arguments.front()) ||
          input.info.category != ValueCategory::Value ||
          operand.kind != MirOperandKind::BorrowRead ||
          operand.type != input.info.type) {
        return false;
      }
      const SemanticType &referent = input.info.type.arguments.front();
      const MirPlace *place = body.findPlace(operand.place);
      // The value-rooted place of a linear temporary, or the hidden slot of a
      // branch-only one; the ordinary producer below excludes a join's Move.
      // An explicitly moved local materializes its temporary the same way.
      MirTemporaryMaterialization materialization =
          place == nullptr
              ? MirTemporaryMaterialization{}
              : findMirTemporaryMaterialization(body, *place, input.hirValue);
      if (!materialization && place != nullptr) {
        materialization =
            findMirMovedTemporaryMaterialization(body, *place, input.hirValue);
      }
      const MirValue *source = materialization.value;
      const MirInstruction *producer = materialization.producer;
      const MirLoan *loan = body.findLoan(*input.loan);
      const auto captureDependency =
          place && (referent.kind == SemanticType::Lambda ||
                    referent.kind == SemanticType::Class ||
                    referent.kind == SemanticType::StringView)
              ? findMirTemporaryCarrierDependency(body, *place)
              : MirTemporaryCarrierDependency{};
      const bool borrowed = captureDependency ||
                            (place && mirJoinedView(*place, materialization));
      const bool callableConstruction =
          producer && producer->kind == MirInstructionKind::Compute &&
          ((referent.kind == SemanticType::Lambda &&
            producer->operation == MirOperation::Closure &&
            producer->lambdaTarget && !producer->functionTarget &&
            !producer->constructorTarget) ||
           (referent.kind == SemanticType::FunctionItem &&
            producer->operation == MirOperation::FunctionItem &&
            producer->functionTarget && !producer->lambdaTarget &&
            !producer->constructorTarget));
      // An immediate class result is materialized from its checked aggregate
      // constant. Literal verification independently requires the exact
      // published constant and type; the ordinary loan/drop proof still
      // applies.
      const bool constantConstruction =
          producer && producer->kind == MirInstructionKind::Compute &&
          producer->operation == MirOperation::Literal &&
          producer->programConstantSubstitution &&
          referent.kind == SemanticType::Class;
      const bool scalarComputation =
          producer && producer->kind == MirInstructionKind::Compute &&
          (isPassiveScalarValueType(referent) ||
           (referent.kind == SemanticType::Enum &&
            producer->operation != MirOperation::PayloadConstruct) ||
           (referent.kind == SemanticType::StringView &&
            producer->operation == MirOperation::Literal));
      // A passive scalar or plain-enum result owns no storage another value
      // could borrow, so semantics admits every resolved producer of one. A
      // closure invocation or an intrinsic publishes the same fresh value as
      // a direct call; the exact materialization and drop obligation below
      // are what this input borrows. Program verification separates plain
      // from payload enumerations.
      const bool scalarCallResult =
          producer && producer->kind == MirInstructionKind::Call &&
          (isPassiveScalarValueType(referent) ||
           referent.kind == SemanticType::Enum);
      const bool ordinaryConstruction =
          producer != nullptr &&
          producer->kind == MirInstructionKind::Construct &&
          producer->constructorKind == ConstructorKind::Ordinary &&
          producer->constructorTarget && !producer->functionTarget &&
          !producer->lambdaTarget && producer->intrinsic == IntrinsicKind::None;
      const bool generatedDefault =
          producer != nullptr &&
          mir_detail::generatedDefaultConstruction(*producer);
      // A source function or lambda can produce the exact by-value temporary.
      // Its call instruction separately proves the target and receiver.
      const bool ordinaryCall =
          producer != nullptr && producer->kind == MirInstructionKind::Call &&
          (producer->functionTarget.has_value() !=
           producer->lambdaTarget.has_value()) &&
          !producer->constructorTarget && !producer->bodyTarget &&
          producer->intrinsic == IntrinsicKind::None;
      const bool payloadConstruction =
          producer != nullptr && referent.kind == SemanticType::Enum &&
          producer->kind == MirInstructionKind::Compute &&
          producer->operation == MirOperation::PayloadConstruct &&
          producer->enumOwner == referent.enumId && producer->enumVariant &&
          !producer->constructorTarget && !producer->functionTarget &&
          !producer->lambdaTarget;
      // The exact materialization query also identifies a join's transport
      // from its hidden slot. Lifecycle flow independently requires its exact
      // owner definitely live at this input, including every incoming arm.
      const bool joinedTemporary =
          producer != nullptr && place != nullptr &&
          place->root == MirPlaceRootKind::Temporary &&
          (producer->kind == MirInstructionKind::Load ||
           producer->kind == MirInstructionKind::Move);
      if (place == nullptr || source == nullptr || producer == nullptr ||
          loan == nullptr || loan->kind != MirLoanKind::CallArgument ||
          loan->source != place->id || loan->access != AccessMode::ReadOnly ||
          loan->entry || loan->escapes || loan->parent != 0 ||
          loan->producedBy != input.callSite || !place->projections.empty() ||
          place->access != AccessMode::Mutable ||
          place->sourceValue != input.hirValue || place->type != referent ||
          source->sourceValue != input.hirValue ||
          source->info.type != referent ||
          source->info.category != ValueCategory::Value ||
          source->info.traits.containsBorrowedState != borrowed ||
          loan->storedDependency !=
              (captureDependency ? captureDependency.loan->id : 0) ||
          !sameCallInputTraits(place->traits, source->info.traits) ||
          !producer->result || *producer->result != source->id ||
          producer->hirValue != input.hirValue ||
          producer->info.type != referent ||
          producer->info.category != ValueCategory::Value ||
          producer->info.traits.containsBorrowedState != borrowed ||
          !sameCallInputTraits(producer->info.traits, source->info.traits) ||
          (!ordinaryConstruction && !generatedDefault && !ordinaryCall &&
           !mir_detail::taskTake(*producer) && !scalarComputation &&
           !scalarCallResult && !payloadConstruction && !constantConstruction &&
           !callableConstruction && !joinedTemporary &&
           producer->kind != MirInstructionKind::Move)) {
        return false;
      }

      const auto obligations = dropsForValue(input.hirValue);
      if (obligations.size() != 1 ||
          obligations.front()->place != operand.place ||
          obligations.front()->dropType.type != referent ||
          obligations.front()->hirFullExpression == 0 ||
          obligations.front()->fullExpression == 0) {
        return false;
      }
      const MirDropObligationId obligation = obligations.front()->id;
      return joinedTemporary || producer->successResultDrop == obligation ||
             std::any_of(
                 producer->lifecycle.begin(), producer->lifecycle.end(),
                 [&](const MirLifecycleEvent &event) {
                   return event.target == obligation && !event.conditional &&
                          !event.failureCleanup &&
                          (event.kind == MirLifecycleEventKind::Initialize ||
                           event.kind == MirLifecycleEventKind::Reparent ||
                           event.kind == MirLifecycleEventKind::Move);
                 });
    };
    switch (instruction.kind) {
    case MirInstructionKind::Compute:
      return !instruction.receiver &&
             (!instruction.loan ||
              instruction.operation == MirOperation::Closure ||
              stagedPayloadConstruction(instruction)) &&
             (instruction.operation == MirOperation::FunctionItem
                  ? instruction.functionTarget.has_value()
                  : !instruction.functionTarget) &&
             !instruction.constructorTarget &&
             (instruction.operation == MirOperation::Closure ||
              !instruction.lambdaTarget) &&
             validCompute(instruction);
    case MirInstructionKind::Load: {
      const MirPlace *source =
          instruction.operands.size() == 1
              ? body.findPlace(instruction.operands.front().place)
              : nullptr;
      return noOperation && hasResult && !instruction.destination &&
             source != nullptr &&
             instruction.operands.front().type == source->type &&
             instruction.operands.front().kind == MirOperandKind::Copy;
    }
    case MirInstructionKind::Initialize: {
      if (!noOperation || hasResult || !instruction.destination ||
          instruction.operands.size() > 1) {
        return false;
      }
      const MirPlace *destination = body.findPlace(*instruction.destination);
      // A Loan publishes an address alias. An owning value instead needs
      // its typed value/copy/move publication, never reference transport
      // disguised by changing only the destination's stored type.
      if (destination != nullptr &&
          destination->root == MirPlaceRootKind::Binding &&
          destination->type.kind != SemanticType::Reference &&
          instruction.operands.size() == 1 &&
          instruction.operands.front().kind == MirOperandKind::Loan)
        return false;
      if (destination == nullptr ||
          destination->root != MirPlaceRootKind::Binding ||
          destination->type.kind != SemanticType::Reference) {
        return true;
      }
      // A reference field without an in-class initializer is represented by
      // an empty placeholder in the class field-initializer body; a
      // constructor initializer supplies the actual address later.
      if (instruction.operands.empty()) {
        return body.kind == MirBodyKind::FieldInitializers;
      }
      if (instruction.operands.size() != 1 ||
          instruction.operands.front().kind != MirOperandKind::Loan ||
          instruction.operands.front().place == 0 ||
          destination->type.arguments.size() != 1) {
        return false;
      }
      const MirOperand &source = instruction.operands.front();
      const MirPlace *address = body.findPlace(source.place);
      const MirLoan *loan = body.findLoan(source.loan);
      const MirLoan *addressLoan =
          address != nullptr && address->root == MirPlaceRootKind::Loan
              ? body.findLoan(address->loan)
              : nullptr;
      return address != nullptr && loan != nullptr &&
             mir_detail::referenceAddressRetainsLoan(body, *address, *loan) &&
             // A Stored loan describes external provenance, not a runtime
             // address. A reference may name the actual carrier's place or
             // a separately produced child address, but not that metadata.
             (address->root != MirPlaceRootKind::Loan ||
              (addressLoan != nullptr &&
               addressLoan->kind != MirLoanKind::Stored)) &&
             std::find(loan->carriers.begin(), loan->carriers.end(),
                       destination->binding) != loan->carriers.end() &&
             (destination->type.referenceAccess != AccessMode::Mutable ||
              loan->access == AccessMode::Mutable);
    }
    case MirInstructionKind::Assign:
      return hasResult && instruction.destination &&
             instruction.operands.size() == 1 &&
             (instruction.operation == MirOperation::Assign ||
              instruction.operation == MirOperation::AddAssign ||
              instruction.operation == MirOperation::SubtractAssign ||
              instruction.operation == MirOperation::MultiplyAssign ||
              instruction.operation == MirOperation::DivideAssign ||
              instruction.operation == MirOperation::RemainderAssign ||
              instruction.operation == MirOperation::BitwiseAndAssign ||
              instruction.operation == MirOperation::BitwiseOrAssign ||
              instruction.operation == MirOperation::BitwiseXorAssign ||
              instruction.operation == MirOperation::ShiftLeftAssign ||
              instruction.operation == MirOperation::ShiftRightAssign);
    case MirInstructionKind::Modify:
      return hasResult && instruction.destination &&
             instruction.operands.empty() &&
             (instruction.operation == MirOperation::PreIncrement ||
              instruction.operation == MirOperation::PreDecrement ||
              instruction.operation == MirOperation::PostIncrement ||
              instruction.operation == MirOperation::PostDecrement);
    case MirInstructionKind::Move: {
      const MirOperand *operand = instruction.operands.size() == 1
                                      ? &instruction.operands.front()
                                      : nullptr;
      const MirPlace *source =
          operand == nullptr ? nullptr : body.findPlace(operand->place);
      return noOperation && hasResult && operand != nullptr &&
             operand->kind == MirOperandKind::Move && source != nullptr &&
             operand->type == source->type &&
             instruction.info.type == source->type;
    }
    case MirInstructionKind::Borrow:
      return noOperation && !hasResult && instruction.loan &&
             instruction.operands.size() == 1 &&
             (instruction.operands.front().kind == MirOperandKind::BorrowRead ||
              instruction.operands.front().kind ==
                  MirOperandKind::BorrowWrite ||
              instruction.operands.front().kind == MirOperandKind::Loan);
    case MirInstructionKind::ActivateBorrow:
      return noOperation && !hasResult && !instruction.destination &&
             !instruction.receiver && instruction.loan &&
             instruction.operands.empty() &&
             instruction.info.type == SemanticType::Unknown;
    case MirInstructionKind::CallInput: {
      const bool temporaryArgument =
          instruction.callInputRole == MirCallInputRole::Argument &&
          instruction.callInputKind == HirCallInputKind::ReadTemporaryBorrow;
      const bool temporaryCarrierReceiver =
          instruction.callInputRole == MirCallInputRole::Receiver &&
          instruction.info.traits.containsBorrowedState &&
          (instruction.callInputKind == HirCallInputKind::ReadTemporaryBorrow ||
           instruction.callInputKind ==
               HirCallInputKind::MutableTemporaryBorrow);
      if (!noOperation || !hasResult ||
          (instruction.destination.has_value() !=
           instruction.preparedParameterDrop.has_value()) ||
          instruction.receiver ||
          instruction.loan.has_value() !=
              (temporaryArgument || temporaryCarrierReceiver) ||
          instruction.functionTarget || instruction.constructorTarget ||
          instruction.lambdaTarget || instruction.fullExpressionEnd != 0 ||
          instruction.cleanupBoundaryEnd != 0 ||
          instruction.operands.size() != 1 ||
          !mir_detail::validCallInputType(instruction.operands.front().type,
                                          instruction.info.type,
                                          instruction.callInputKind) ||
          (*instruction.callInputRole == MirCallInputRole::Receiver &&
           (instruction.callInputIndex != 0 ||
            instruction.callInputKind == HirCallInputKind::CopyValue))) {
        return false;
      }
      const MirOperand &operand = instruction.operands.front();
      switch (instruction.callInputKind) {
      case HirCallInputKind::RetainedReceiver: {
        const MirPlace *place = body.findPlace(operand.place);
        const MirPlace *anchor =
            instruction.retainedOwnerPlace
                ? body.findPlace(*instruction.retainedOwnerPlace)
                : place;
        const MirLoan *loan =
            place != nullptr && place->root == MirPlaceRootKind::Loan
                ? body.findLoan(place->loan)
                : nullptr;
        const MirPlace *loanSource =
            loan == nullptr ? nullptr : body.findPlace(loan->source);
        const bool exactPointee =
            instruction.retainedOwnerPlace && place != nullptr &&
            place->root == MirPlaceRootKind::Loan &&
            place->projections.empty() && loan != nullptr &&
            loan->kind == MirLoanKind::CallResult &&
            loan->access == AccessMode::Mutable && !loan->entry &&
            !loan->escapes && !loan->lifecycleBound && !loan->twoPhase &&
            loan->parent == 0 && loan->carriers.empty() &&
            loanSource != nullptr && anchor != nullptr &&
            loanSource->root == anchor->root &&
            loanSource->key == anchor->key &&
            loanSource->projections == anchor->projections &&
            loanSource->type == anchor->type;
        return instruction.callInputRole == MirCallInputRole::Receiver &&
               !instruction.preparedParameterDrop && !instruction.destination &&
               instruction.lifecycle.empty() &&
               instruction.definedFailure.empty() &&
               (instruction.info.type.kind == SemanticType::Class ||
                instruction.info.type.kind == SemanticType::Lambda) &&
               instruction.info.category == ValueCategory::Value &&
               instruction.info.traits.movable &&
               !instruction.info.traits.containsBorrowedState &&
               operand.kind == MirOperandKind::BorrowWrite &&
               place != nullptr && anchor != nullptr &&
               (!instruction.retainedOwnerPlace || exactPointee) &&
               anchor->root == MirPlaceRootKind::This && anchor->key &&
               anchor->key->receiver && place->type == instruction.info.type &&
               place->access == AccessMode::Mutable &&
               anchor->access == AccessMode::Mutable &&
               !anchor->traits.containsBorrowedState &&
               (!instruction.retainedOwnerPlace ||
                anchor->type.kind == SemanticType::Class) &&
               (instruction.retainedOwnerPlace ||
                !anchor->projections.empty()) &&
               std::all_of(anchor->projections.begin(),
                           anchor->projections.end(),
                           [](const auto &projection) {
                             return projection.kind == MirProjectionKind::Field;
                           }) &&
               instruction.ownership &&
               instruction.ownership->kind ==
                   OwnershipEventKind::ConsumeReceiver &&
               instruction.ownership->place == *anchor->key &&
               instruction.ownership->before == OwnershipStateSet::Available &&
               instruction.ownership->after == OwnershipStateSet::Moved;
      }
      case HirCallInputKind::Value:
        return !instruction.preparedParameterDrop &&
               instruction.lifecycle.empty() &&
               operand.kind == MirOperandKind::Value;
      case HirCallInputKind::CopyValue:
        return validOwnedCopyInput(instruction, operand);
      case HirCallInputKind::MoveValue:
        return validOwnedMoveInput(instruction, operand);
      case HirCallInputKind::MoveBorrowedTemporary:
        return validBorrowedTemporaryMoveInput(instruction, operand);
      case HirCallInputKind::ReadBorrow:
        return !instruction.preparedParameterDrop &&
               instruction.lifecycle.empty() &&
               (operand.kind == MirOperandKind::BorrowRead ||
                operand.kind == MirOperandKind::Loan);
      case HirCallInputKind::MutableBorrow: {
        if (instruction.preparedParameterDrop ||
            !instruction.lifecycle.empty()) {
          return false;
        }
        if (operand.kind == MirOperandKind::BorrowWrite) {
          return true;
        }
        if (operand.kind != MirOperandKind::Loan) {
          return false;
        }
        const MirLoan *loan = body.findLoan(operand.loan);
        return loan != nullptr && loan->access == AccessMode::Mutable;
      }
      case HirCallInputKind::ReadTemporaryBorrow:
        return temporaryArgument
                   ? validTemporaryArgumentInput(instruction, operand)
                   : validTemporaryReceiverInput(instruction, operand,
                                                 MirOperandKind::BorrowRead);
      case HirCallInputKind::MutableTemporaryBorrow:
        return validTemporaryReceiverInput(instruction, operand,
                                           MirOperandKind::BorrowWrite);
      }
      return false;
    }
    case MirInstructionKind::Call:
      return noOperation &&
             hasResult == (instruction.info.type.kind != SemanticType::Void &&
                           !instruction.noNormalBorrowResult) &&
             (!instruction.successResultDestination ||
              (instruction.result && !instruction.destination &&
               !instruction.loan && !instruction.definedFailure.empty() &&
               instruction.info.traits.drop == DropKind::Lexical)) &&
             (instruction.callSite == 0 ||
              (instruction.nativeCalleeType && instruction.receiver &&
               !instruction.functionTarget && !instruction.constructorTarget &&
               !instruction.lambdaTarget) ||
              (instruction.lambdaTarget && !instruction.functionTarget &&
               !instruction.constructorTarget && instruction.receiver &&
               instruction.callableInvocation &&
               instruction.intrinsic == IntrinsicKind::None) ||
              (!instruction.lambdaTarget &&
               ((instruction.functionTarget &&
                 instruction.intrinsic == IntrinsicKind::None &&
                 !instruction.constructorTarget) ||
                (!instruction.functionTarget &&
                 (intrinsicTerminalFailureOutcome(instruction.intrinsic) ||
                  instruction.intrinsic == IntrinsicKind::ThreadScope ||
                  instruction.intrinsic == IntrinsicKind::TextViewFromAddress ||
                  instruction.intrinsic == IntrinsicKind::CStringFromAddress ||
                  instruction.intrinsic == IntrinsicKind::EraseReference ||
                  instruction.intrinsic == IntrinsicKind::EraseReferenceMut ||
                  instruction.intrinsic == IntrinsicKind::RestoreReference ||
                  instruction.intrinsic == IntrinsicKind::RestoreReferenceMut ||
                  instruction.intrinsic ==
                      IntrinsicKind::FunctionPointerFromItem ||
                  instruction.intrinsic ==
                      IntrinsicKind::FunctionPointerInvoke ||
                  instruction.intrinsic == IntrinsicKind::AllocateUniqueOwner ||
                  (instruction.intrinsic == IntrinsicKind::ObjectConstruct ||
                   instruction.intrinsic ==
                       IntrinsicKind::ObjectConstructOwned) ||
                  instruction.intrinsic ==
                      IntrinsicKind::OptionalStorageConstruct))))) &&
             validCallableInvocation() &&
             (!instruction.callableBoundary ||
              *instruction.callableBoundary == CallableBoundary::Confined) &&
             (!instruction.constructorTarget ||
              ((instruction.intrinsic == IntrinsicKind::AllocateUniqueOwner ||
                (instruction.intrinsic == IntrinsicKind::ObjectConstruct ||
                 instruction.intrinsic ==
                     IntrinsicKind::ObjectConstructOwned) ||
                instruction.intrinsic ==
                    IntrinsicKind::OptionalStorageConstruct) &&
               !instruction.functionTarget && !instruction.lambdaTarget)) &&
             std::all_of(
                 instruction.callableArguments.begin(),
                 instruction.callableArguments.end(),
                 [&](const CallableArgumentBoundary &argument) {
                   return argument.parameterIndex <
                              instruction.operands.size() &&
                          (argument.boundary == CallableBoundary::Confined ||
                           argument.boundary == CallableBoundary::Owned);
                 }) &&
             std::adjacent_find(instruction.callableArguments.begin(),
                                instruction.callableArguments.end(),
                                [](const CallableArgumentBoundary &left,
                                   const CallableArgumentBoundary &right) {
                                  return left.parameterIndex >=
                                         right.parameterIndex;
                                }) == instruction.callableArguments.end() &&
             (instruction.dispatch != CallDispatch::Virtual ||
              (instruction.functionTarget && instruction.receiver &&
               instruction.dispatchOwner.kind == SemanticType::Class)) &&
             validRawMemberCallReceiver(instruction);
    case MirInstructionKind::Construct:
      return noOperation && hasResult && !instruction.receiver &&
             (!instruction.successResultDestination ||
              (!instruction.destination && !instruction.loan &&
               !instruction.definedFailure.empty() &&
               instruction.info.traits.drop == DropKind::Lexical)) &&
             instruction.info.type.kind == SemanticType::Class &&
             instruction.intrinsic == IntrinsicKind::None &&
             !instruction.functionTarget && !instruction.lambdaTarget &&
             (instruction.callSite == 0 ||
              (instruction.constructorTarget &&
               instruction.constructorKind == ConstructorKind::Ordinary &&
               !instruction.operands.empty())) &&
             (instruction.constructorKind == ConstructorKind::Ordinary ||
              (!instruction.constructorTarget &&
               instruction.operands.size() == 1));
    case MirInstructionKind::Drop:
      return noOperation && !hasResult && instruction.destination &&
             instruction.operands.empty();
    case MirInstructionKind::CleanupBeforeAssign: {
      const MirPlace *destination =
          instruction.destination ? body.findPlace(*instruction.destination)
                                  : nullptr;
      return noOperation && !hasResult && destination != nullptr &&
             instruction.replacementCleanup &&
             instruction.replacementPair != 0 &&
             instruction.replacementCleanup->type == destination->type &&
             !instruction.replacementCleanup->recursiveCleanup &&
             !instruction.receiver && instruction.operands.empty() &&
             !instruction.loan && !instruction.functionTarget &&
             !instruction.constructorTarget && !instruction.bodyTarget &&
             !instruction.lambdaTarget && instruction.lifecycle.empty() &&
             !instruction.ownership &&
             instruction.intrinsic == IntrinsicKind::None;
    }
    case MirInstructionKind::EndBorrow:
      return noOperation && !hasResult && instruction.loan &&
             instruction.operands.empty();
    case MirInstructionKind::ParkRangeCursor:
    case MirInstructionKind::RestoreRangeCursor: {
      // These controls carry no executable operation, data or hidden cleanup.
      // The exact source range/call/loan schedule is checked independently.
      MirInstruction canonical{.id = instruction.id,
                               .kind = instruction.kind,
                               .hirValue = instruction.hirValue,
                               .hirStatement = instruction.hirStatement,
                               .loan = instruction.loan};
      return instruction.hirValue != 0 && instruction.hirStatement != 0 &&
             instruction.loan && instruction == canonical;
    }
    case MirInstructionKind::Lifecycle:
      return noOperation && !hasResult && !instruction.destination &&
             !instruction.receiver && instruction.operands.empty() &&
             !instruction.loan && !instruction.functionTarget &&
             !instruction.constructorTarget && !instruction.lambdaTarget &&
             ((!instruction.lifecycle.empty() &&
               instruction.fullExpressionEnd == 0 &&
               instruction.cleanupBoundaryEnd == 0) ||
              (instruction.lifecycle.empty() &&
               ((instruction.fullExpressionEnd != 0) !=
                (instruction.cleanupBoundaryEnd != 0))));
    case MirInstructionKind::CallBody:
      return noOperation && !hasResult && !instruction.destination &&
             !instruction.receiver && instruction.operands.empty() &&
             instruction.parameterTypes.empty() && !instruction.loan &&
             !instruction.functionTarget && !instruction.constructorTarget &&
             instruction.bodyTarget.has_value() && !instruction.lambdaTarget &&
             instruction.info.type == SemanticType::Void;
    case MirInstructionKind::EnsureThreadLocal:
      return noOperation && !hasResult && !instruction.destination &&
             !instruction.receiver && instruction.operands.empty() &&
             instruction.parameterTypes.empty() && !instruction.loan &&
             !instruction.functionTarget && !instruction.constructorTarget &&
             !instruction.lambdaTarget && instruction.threadLocalStorage != 0 &&
             instruction.bodyTarget ==
                 std::optional<MirBodyAddress>{
                     {.kind = MirBodyKind::ThreadLocalInitializer,
                      .owner = instruction.threadLocalStorage}} &&
             instruction.info.type == SemanticType::Void &&
             instruction.lifecycle.empty() &&
             (instruction.definedFailure.propagation ==
                  FailurePropagationKind::BodyCall ||
              instruction.definedFailure.empty());
    case MirInstructionKind::CleanupProgramStorage:
    case MirInstructionKind::DrainThreadLocals:
      return body.kind == MirBodyKind::HostedStartup && noOperation &&
             !hasResult && !instruction.destination && !instruction.receiver &&
             instruction.operands.empty() &&
             instruction.parameterTypes.empty() && !instruction.loan &&
             !instruction.functionTarget && !instruction.constructorTarget &&
             !instruction.lambdaTarget && !instruction.bodyTarget &&
             (instruction.definedFailure.empty() ||
              instruction.definedFailure.propagation ==
                  FailurePropagationKind::Destructor) &&
             instruction.info.type == SemanticType::Void &&
             instruction.lifecycle.empty();
    case MirInstructionKind::AsyncCurrentWaker:
      // The running frame's identity: an operand-free value of the waker
      // capability, formed only in an async body.
      return body.async &&
             (body.kind == MirBodyKind::Function ||
              body.kind == MirBodyKind::Lambda) &&
             noOperation && hasResult && !instruction.destination &&
             !instruction.receiver && instruction.operands.empty() &&
             instruction.parameterTypes.empty() && !instruction.loan &&
             !instruction.functionTarget && !instruction.constructorTarget &&
             !instruction.lambdaTarget && !instruction.bodyTarget &&
             instruction.intrinsic == IntrinsicKind::None &&
             instruction.definedFailure.empty() &&
             instruction.info.type.kind == SemanticType::Class &&
             instruction.lifecycle.empty();
    // Frame lowering's instructions have one canonical shape each; the
    // program verifier binds their positions to the frame table.
    case MirInstructionKind::AsyncLoadState:
      return body.asyncResume && hasResult &&
             instruction ==
                 MirInstruction{.id = instruction.id,
                                .kind = instruction.kind,
                                .result = instruction.result,
                                .info = {.type = SemanticType::UInt32}};
    case MirInstructionKind::AsyncStoreState:
      return body.asyncResume && instruction.operands.size() == 1 &&
             instruction.operands.front().literal &&
             instruction ==
                 MirInstruction{
                     .id = instruction.id,
                     .kind = instruction.kind,
                     .operands = {{.kind = MirOperandKind::Constant,
                                   .literal =
                                       instruction.operands.front().literal,
                                   .type = SemanticType::UInt32}},
                     .info = {.type = SemanticType::Void}};
    case MirInstructionKind::AsyncComplete:
      return body.asyncResume &&
             instruction ==
                 MirInstruction{.id = instruction.id,
                                .kind = instruction.kind,
                                .functionTarget = instruction.functionTarget,
                                .info = {.type = SemanticType::Void}};
    case MirInstructionKind::BeginThreadLocals:
    case MirInstructionKind::RetireProgramStorage:
      return body.kind == MirBodyKind::HostedStartup && noOperation &&
             !hasResult && !instruction.destination && !instruction.receiver &&
             instruction.operands.empty() &&
             instruction.parameterTypes.empty() && !instruction.loan &&
             !instruction.functionTarget && !instruction.constructorTarget &&
             !instruction.lambdaTarget && !instruction.bodyTarget &&
             instruction.definedFailure.empty() &&
             instruction.info.type == SemanticType::Void &&
             instruction.lifecycle.empty();
    case MirInstructionKind::AllocateObject: {
      const MirDropObligation *allocation =
          body.findDropObligation(instruction.objectAllocation);
      return noOperation && !hasResult && instruction.destination &&
             !instruction.receiver && instruction.operands.empty() &&
             instruction.parameterTypes.empty() && !instruction.loan &&
             !instruction.functionTarget && !instruction.constructorTarget &&
             !instruction.bodyTarget && !instruction.lambdaTarget &&
             instruction.intrinsic == IntrinsicKind::None &&
             allocation != nullptr &&
             allocation->kind == MirDropObligationKind::ObjectAllocation &&
             allocation->place == *instruction.destination &&
             !instruction.successResultDrop &&
             instruction.lifecycle ==
                 std::vector<MirLifecycleEvent>{
                     {.kind = MirLifecycleEventKind::Initialize,
                      .target = allocation->id}} &&
             allocation->dropType.type == instruction.info.type;
    }
    case MirInstructionKind::InitializeBase: {
      const MirPlace *base = instruction.destination
                                 ? body.findPlace(*instruction.destination)
                                 : nullptr;
      const MirDropObligation *rollback =
          instruction.successResultDrop
              ? body.findDropObligation(*instruction.successResultDrop)
              : nullptr;
      // A staged base hands each owned prepared parameter to its selected
      // constructor before that constructor begins, as a construction does.
      const auto transfers = static_cast<std::size_t>(
          std::find_if(
              instruction.lifecycle.begin(), instruction.lifecycle.end(),
              [](const MirLifecycleEvent &event) {
                return event.kind != MirLifecycleEventKind::TransferOut;
              }) -
          instruction.lifecycle.begin());
      const bool preparedTransfers = std::all_of(
          instruction.lifecycle.begin(),
          instruction.lifecycle.begin() +
              static_cast<std::ptrdiff_t>(transfers),
          [&](const MirLifecycleEvent &event) {
            const MirDropObligation *prepared =
                body.findDropObligation(event.source);
            return instruction.constructorTarget && prepared != nullptr &&
                   prepared->kind == MirDropObligationKind::PreparedParameter &&
                   event.target == 0 && !event.conditional &&
                   !event.failureCleanup;
          });
      const std::span<const MirLifecycleEvent> settled(
          instruction.lifecycle.data() + transfers,
          instruction.lifecycle.size() - transfers);
      return body.kind == MirBodyKind::Constructor && noOperation &&
             preparedTransfers && !hasResult && base != nullptr &&
             rollback != nullptr && !instruction.receiver &&
             instruction.constructorInitializer != 0 &&
             instruction.operands.size() == instruction.parameterTypes.size() &&
             std::equal(
                 instruction.operands.begin(), instruction.operands.end(),
                 instruction.parameterTypes.begin(),
                 [](const MirOperand &operand, const SemanticType &type) {
                   return operand.type == type &&
                          (operand.kind == MirOperandKind::Value ||
                           operand.kind == MirOperandKind::Constant ||
                           (type.kind == SemanticType::Reference &&
                            type.arguments.size() == 1 &&
                            ((operand.kind == MirOperandKind::BorrowRead &&
                              type.referenceAccess == AccessMode::ReadOnly) ||
                             (operand.kind == MirOperandKind::BorrowWrite &&
                              type.referenceAccess == AccessMode::Mutable))));
                 }) &&
             !instruction.loan && !instruction.functionTarget &&
             !instruction.bodyTarget && !instruction.lambdaTarget &&
             instruction.callSite == 0 && instruction.hirValue == 0 &&
             instruction.hirStatement == 0 &&
             instruction.intrinsic == IntrinsicKind::None &&
             instruction.constructorKind == ConstructorKind::Ordinary &&
             !instruction.ownership &&
             instruction.definedFailure.localOrigins.empty() &&
             ((instruction.constructorTarget &&
               instruction.definedFailure.propagation ==
                   FailurePropagationKind::Constructor &&
               settled.empty()) ||
              (instruction.definedFailure.empty() && settled.size() == 1 &&
               settled.front().kind == MirLifecycleEventKind::Initialize &&
               settled.front().source == 0 &&
               settled.front().target == rollback->id &&
               !settled.front().conditional &&
               !settled.front().failureCleanup)) &&
             base->root == MirPlaceRootKind::This &&
             base->projections.size() == 1 &&
             base->projections.front().kind == MirProjectionKind::Base &&
             base->access == AccessMode::Mutable &&
             instruction.info.access == AccessMode::Mutable &&
             instruction.info.category == ValueCategory::Place &&
             instruction.info.traits == base->traits &&
             base->type == instruction.info.type && rollback != nullptr &&
             rollback->kind == MirDropObligationKind::ConstructionRollback &&
             rollback->place == base->id && !rollback->initiallyActive &&
             rollback->dropType.type == base->type;
    }
    case MirInstructionKind::Count:
      return false;
    }
    return false;
  };

  std::size_t expectedUseCount = 0;
  std::unordered_map<HirBindingId, const SemanticType *> bindingStorageTypes;
  for (std::size_t index = 0; index < body.places.size(); ++index) {
    const MirPlace &place = body.places[index];
    if (place.id != index + 1 ||
        (place.root == MirPlaceRootKind::Binding && place.binding == 0) ||
        (place.root == MirPlaceRootKind::Symbol && place.symbol == 0) ||
        (place.capture != 0 && (place.root != MirPlaceRootKind::Symbol ||
                                body.kind != MirBodyKind::Lambda)) ||
        (place.root == MirPlaceRootKind::Temporary && place.temporary == 0) ||
        (place.root == MirPlaceRootKind::Value && !validValue(place.value)) ||
        (place.root == MirPlaceRootKind::Loan && !validLoan(place.loan))) {
      return failure(body, owner,
                     "place " + std::to_string(place.id) +
                         " has an invalid identity or root");
    }
    // All unprojected views name the same physical binding storage. A
    // reference's referent is a distinct, explicitly dereferenced place;
    // stripping that projection cannot manufacture a by-value object.
    if (place.root == MirPlaceRootKind::Binding && place.projections.empty()) {
      const auto [stored, inserted] =
          bindingStorageTypes.emplace(place.binding, &place.type);
      if (!inserted && *stored->second != place.type)
        return failure(body, owner,
                       "unprojected binding views disagree on stored type");
    }
    if (place.key) {
      if (!place.key->valid() || place.key->domain != body.placeDomain) {
        return failure(body, owner,
                       "place " + std::to_string(place.id) +
                           " has an invalid ownership domain or key");
      }
    }
    expectedUseCount += place.root == MirPlaceRootKind::Value ? 1 : 0;
    for (const MirPlaceProjection &projection : place.projections) {
      if (projection.kind == MirProjectionKind::Index && projection.index &&
          projection.constantIndex) {
        const auto *value = body.findValue(projection.index);
        const auto *block =
            value ? body.findBlock(value->definitionBlock) : nullptr;
        if (block)
          for (const auto &definition : block->instructions) {
            if (definition.id != value->definition ||
                definition.operation != MirOperation::Literal ||
                !definition.literal)
              continue;
            const auto *unsignedIndex =
                std::get_if<std::uint64_t>(&*definition.literal);
            if (unsignedIndex && *unsignedIndex != *projection.constantIndex)
              return failure(body, owner,
                             "constant array projection disagrees with its "
                             "literal index value");
          }
      }
      if ((projection.kind == MirProjectionKind::Base &&
           (body.kind != MirBodyKind::Constructor ||
            place.root != MirPlaceRootKind::This ||
            place.projections.size() != 1 ||
            place.type.kind != SemanticType::Class ||
            projection.selection == 0 || projection.field != 0 ||
            projection.index != 0 || projection.constantIndex)) ||
          (projection.kind == MirProjectionKind::Field &&
           projection.field == 0) ||
          (projection.kind == MirProjectionKind::RawIndex &&
           !validValue(projection.index)) ||
          (projection.kind == MirProjectionKind::Index &&
           ((projection.index == 0 && !projection.constantIndex &&
             projection.selection == 0) ||
            (projection.index != 0 && !validValue(projection.index)) ||
            (projection.constantIndex && projection.selection != 0))) ||
          (projection.kind == MirProjectionKind::PackElement &&
           (!projection.constantIndex || projection.field != 0 ||
            projection.index != 0 || projection.selection != 0))) {
        return failure(body, owner,
                       "place " + std::to_string(place.id) +
                           " has an invalid projection");
      }
      if (projection.kind == MirProjectionKind::PackElement) {
        if (&projection != &place.projections.front() ||
            mirConcretePackElementType(body, place) == nullptr) {
          return failure(body, owner,
                         "place " + std::to_string(place.id) +
                             " has an invalid concrete pack element");
        }
      }
      if (projection.kind == MirProjectionKind::RawDereference ||
          projection.kind == MirProjectionKind::RawIndex) {
        const bool firstProjection = &projection == &place.projections.front();
        const MirValue *root = place.root == MirPlaceRootKind::Value
                                   ? body.findValue(place.value)
                                   : nullptr;
        if (!firstProjection || root == nullptr ||
            !validRawPointer(root->info.type)) {
          return failure(body, owner,
                         "place " + std::to_string(place.id) +
                             " has a raw projection without a valid raw "
                             "pointer root");
        }
        if (projection.kind == MirProjectionKind::RawIndex) {
          const MirValue *indexValue = body.findValue(projection.index);
          if (indexValue == nullptr || !isIntegerType(indexValue->info.type)) {
            return failure(body, owner,
                           "place " + std::to_string(place.id) +
                               " has a non-integer raw pointer index");
          }
        }
      }
      expectedUseCount += (projection.kind == MirProjectionKind::Index ||
                           projection.kind == MirProjectionKind::RawIndex) &&
                                  projection.index != 0
                              ? 1
                              : 0;
    }
  }

  for (std::size_t index = 0; index < body.loans.size(); ++index) {
    const MirLoan &loan = body.loans[index];
    if (loan.referenceSelection) {
      const auto &selection = *loan.referenceSelection;
      const auto *selected = body.findValue(selection.value);
      const auto *block = selected == nullptr
                              ? nullptr
                              : body.findBlock(selected->definitionBlock);
      const MirInstruction *producer = nullptr;
      if (block != nullptr)
        for (const auto &instruction : block->instructions)
          if (instruction.id == selected->definition)
            producer = &instruction;
      if (selected == nullptr || producer == nullptr ||
          !validPlace(selection.carrier) || selection.fields.empty() ||
          selection.conditions.empty() ||
          selection.reference.kind != SemanticType::Reference ||
          selection.reference.arguments.size() != 1 || producer->tombstone ||
          producer->kind != MirInstructionKind::Compute ||
          producer->operation != MirOperation::PayloadExtract ||
          producer->result != selected->id ||
          producer->info != selected->info || producer->operands.size() != 1 ||
          producer->operands.front().place != selection.carrier ||
          !producer->payloadExtractionKind ||
          !isStoredReferenceExtraction(*producer->payloadExtractionKind) ||
          ((*producer->payloadExtractionKind ==
            PayloadExtractionKind::TransferReference) !=
           (selection.transferredFrom != 0)) ||
          (selection.transferredFrom != 0 &&
           (!validLoan(selection.transferredFrom) ||
            selection.transferredFrom == loan.id)) ||
          selected->info.category != ValueCategory::Place ||
          selected->info.type != selection.reference.arguments.front() ||
          (loan.access == AccessMode::Mutable &&
           (selection.reference.referenceAccess != AccessMode::Mutable ||
            selected->info.access != AccessMode::Mutable))) {
        return failure(body, owner,
                       "loan " + std::to_string(loan.id) +
                           " has no exact stored-reference selection producer");
      }
    }
    if (loan.id != index + 1 || !validPlace(loan.source) ||
        std::any_of(loan.additionalDependencies.begin(),
                    loan.additionalDependencies.end(),
                    [&](const auto &dependency) {
                      return (dependency.source == 0
                                  ? dependency.designatedFields.empty()
                                  : !validPlace(dependency.source)) ||
                             (dependency.parent != 0 &&
                              (!validLoan(dependency.parent) ||
                               dependency.parent == loan.id)) ||
                             (dependency.access != AccessMode::ReadOnly &&
                              dependency.access != AccessMode::Mutable);
                    }) ||
        (loan.parent != 0 &&
         (!validLoan(loan.parent) || loan.parent == loan.id)) ||
        (loan.storedDependency != 0 && (!validLoan(loan.storedDependency) ||
                                        loan.storedDependency == loan.id))) {
      return failure(body, owner,
                     "loan " + std::to_string(loan.id) +
                         " has an invalid identity, parent, stored dependency, "
                         "or source place");
    }
    if (loan.storedDependency != 0) {
      const MirLoan &dependency = body.loans[loan.storedDependency - 1];
      const bool restoredDependency =
          mir_detail::restoredBorrowAuthority(body, loan) != nullptr;
      const bool derivedStoredDependency =
          loan.kind == MirLoanKind::Stored && loan.parent != 0 &&
          body.loans[loan.parent - 1].storedDependency == loan.storedDependency;
      const bool publishedShellDependency =
          body.kind == MirBodyKind::Constructor &&
          loan.kind == MirLoanKind::Stored && loan.storedField != 0 &&
          loan.escapes && loan.parent == 0 &&
          abstractStoredEntry(body, dependency);
      const auto *source = body.findPlace(loan.source);
      const bool constructedShellDependency =
          loan.kind == MirLoanKind::Stored && !loan.entry && !loan.escapes &&
          loan.storedField == 0 && loan.parent == 0 && loan.producedBy != 0 &&
          source != nullptr && source->root != MirPlaceRootKind::Loan &&
          (source->traits.containsBorrowedState ||
           source->type.kind == SemanticType::StringView ||
           source->type.kind == SemanticType::CString);
      if ((loan.kind == MirLoanKind::Stored && !derivedStoredDependency &&
           !publishedShellDependency && !constructedShellDependency) ||
          (dependency.kind != MirLoanKind::Stored && !restoredDependency) ||
          (loan.storedDependency == loan.parent && !restoredDependency) ||
          (loan.entry && !dependency.entry)) {
        return failure(body, owner,
                       "carrier-shell loan " + std::to_string(loan.id) +
                           " must retain an independent Stored dependency "
                           "with a compatible entry lifetime");
      }
    }
    if (loan.parent != 0) {
      const MirLoan &parent = body.loans[loan.parent - 1];
      if (parent.storedDependency != 0 &&
          loan.storedDependency != parent.storedDependency) {
        return failure(body, owner,
                       "child loan " + std::to_string(loan.id) +
                           " does not preserve its parent's stored dependency");
      }
      if (loan.escapes || (loan.kind != MirLoanKind::Local &&
                           loan.kind != MirLoanKind::CallResult &&
                           loan.kind != MirLoanKind::Stored)) {
        return failure(body, owner,
                       "child loan " + std::to_string(loan.id) +
                           " must be a non-escaping Local, CallResult, or "
                           "Stored loan");
      }
      const bool sharedDerivedCall =
          (loan.kind == MirLoanKind::Local ||
           loan.kind == MirLoanKind::CallResult ||
           (loan.kind == MirLoanKind::Stored &&
            (parent.kind == MirLoanKind::CallResult ||
             parent.kind == MirLoanKind::Local ||
             parent.kind == MirLoanKind::Parameter ||
             parent.kind == MirLoanKind::Stored))) &&
          loan.access == AccessMode::ReadOnly &&
          parent.access == AccessMode::ReadOnly;
      const bool projectedStoredChild = parent.kind == MirLoanKind::Stored &&
                                        !parent.designatedFields.empty();
      const bool sharedCleanupDependency =
          loan.kind == MirLoanKind::Stored && loan.lifecycleBound &&
          loan.access == AccessMode::ReadOnly &&
          (parent.kind == MirLoanKind::Parameter ||
           parent.kind == MirLoanKind::Stored) &&
          parent.access == AccessMode::ReadOnly;
      if (loan.entry ||
          (parent.access != AccessMode::Mutable && !sharedDerivedCall &&
           !projectedStoredChild && !sharedCleanupDependency)) {
        return failure(body, owner,
                       "child loan " + std::to_string(loan.id) +
                           " must be non-entry and either have a mutable "
                           "parent or be a read-only derived local/call result "
                           "or stored accessor result");
      }
    }
    std::unordered_set<HirBindingId> carriers;
    for (const HirBindingId carrier : loan.carriers) {
      if (carrier == 0 || !carriers.insert(carrier).second) {
        return failure(body, owner,
                       "loan " + std::to_string(loan.id) +
                           " has an invalid or duplicate carrier binding");
      }
    }
    // The destination field and its field-relative external dependency path
    // are distinct. Program verification additionally requires the exact
    // initialized operand, whole-group publication and normal-exit coverage.
    const bool conditionalFieldPublication =
        body.kind == MirBodyKind::Constructor &&
        loan.kind == MirLoanKind::Stored && loan.escapes && !loan.entry &&
        loan.storedField != 0 && loan.producedBy != 0 && loan.parent == 0 &&
        loan.storedDependency == 0 && !loan.conditions.empty();
    if (loan.storedField != 0 && !loan.designatedFields.empty() &&
        !conditionalFieldPublication) {
      return failure(body, owner,
                     "loan " + std::to_string(loan.id) +
                         " cannot both initialize and designate a stored "
                         "reference field");
    }
    if (!loan.designatedFields.empty() &&
        !((loan.kind == MirLoanKind::Stored && !loan.escapes) ||
          (loan.kind == MirLoanKind::Return && loan.escapes) ||
          conditionalFieldPublication)) {
      return failure(body, owner,
                     "loan " + std::to_string(loan.id) +
                         " designates a stored referent without being one "
                         "non-escaping Stored loan or an escaping Return loan");
    }
    if (loan.twoPhase) {
      const MirPlace *source = body.findPlace(loan.source);
      if (loan.kind != MirLoanKind::CallResult || loan.entry || loan.escapes ||
          loan.access != AccessMode::Mutable || loan.producedBy == 0 ||
          loan.storedField != 0 || !loan.designatedFields.empty() ||
          !loan.carriers.empty() || source == nullptr ||
          source->root == MirPlaceRootKind::Symbol ||
          source->root == MirPlaceRootKind::Temporary ||
          source->root == MirPlaceRootKind::Value) {
        return failure(body, owner,
                       "two-phase loan " + std::to_string(loan.id) +
                           " must be one non-escaping mutable call-result "
                           "reservation over stable local storage");
      }
    }
    if (loan.kind == MirLoanKind::CallArgument) {
      const MirPlace *source = body.findPlace(loan.source);
      const auto carrier =
          source == nullptr ? MirTemporaryCarrierDependency{}
                            : findMirTemporaryCarrierDependency(body, *source);
      const bool receiver =
          carrier && loan.storedDependency == carrier.loan->id;
      // A branch-only temporary is promoted into the one hidden slot that
      // carries its conditional drop through the CFG merge; a borrow staged
      // inside the branch names that exact materialization.
      // An explicitly moved local is materialized the same way, in its own
      // hidden slot.
      const auto materialization =
          source && source->root == MirPlaceRootKind::Temporary
              ? findMirTemporaryMaterialization(body, *source,
                                                source->sourceValue)
              : MirTemporaryMaterialization{};
      const bool hiddenSlot =
          source != nullptr && source->root == MirPlaceRootKind::Temporary &&
          (bool(materialization) || bool(findMirMovedTemporaryMaterialization(
                                        body, *source, source->sourceValue)));
      if (loan.parent != 0 || loan.entry || loan.escapes ||
          (!receiver && loan.access != AccessMode::ReadOnly) ||
          loan.producedBy == 0 || !loan.carriers.empty() ||
          loan.storedField != 0 || loan.lifecycleBound || loan.twoPhase ||
          !loan.additionalSources().empty() || source == nullptr ||
          (source->root != MirPlaceRootKind::Value && !hiddenSlot) ||
          !source->projections.empty() ||
          !isTemporaryBorrowReferentType(source->type) ||
          (receiver && source->type.kind != SemanticType::Class &&
           source->type.kind != SemanticType::Lambda &&
           source->type.kind != SemanticType::StringView) ||
          source->access != AccessMode::Mutable ||
          source->traits.containsBorrowedState !=
              (receiver || mirJoinedView(*source, materialization)) ||
          (!receiver && loan.storedDependency != 0)) {
        return failure(body, owner,
                       "call-argument loan " + std::to_string(loan.id) +
                           " must be one exact non-escaping temporary input "
                           "loan with its required stored dependency");
      }
    }
    if (loan.entry) {
      const MirPlace *source = body.findPlace(loan.source);
      const bool capturedReference =
          body.kind == MirBodyKind::Lambda && source &&
          source->root == MirPlaceRootKind::Symbol && source->capture != 0 &&
          source->symbol != 0 && source->projections.empty() &&
          source->initiallyAvailable &&
          source->type.kind == SemanticType::Reference &&
          source->type.referenceAccess == loan.access &&
          loan.kind == MirLoanKind::Parameter && loan.producedBy == 0 &&
          loan.parent == 0 && !loan.escapes && loan.carriers.empty();
      // A by-value capture holding text (a view, or a closure over one)
      // keeps the caller's text owners as an abstract read-only entry.
      const bool capturedText =
          body.kind == MirBodyKind::Lambda && source &&
          source->root == MirPlaceRootKind::Symbol && source->capture != 0 &&
          source->symbol != 0 && source->projections.empty() &&
          source->initiallyAvailable &&
          (source->type.kind == SemanticType::StringView ||
           source->type.kind == SemanticType::CString ||
           source->type.kind == SemanticType::Lambda) &&
          loan.kind == MirLoanKind::Stored &&
          loan.access == AccessMode::ReadOnly && loan.producedBy == 0 &&
          loan.parent == 0 && !loan.escapes && !loan.lifecycleBound &&
          loan.designatedFields.empty() && loan.additionalDependencies.empty();
      // A pack-element entry is admitted by its structure alone: entry loans
      // have no parent, the check below requires no producer and the formal
      // binding among the carriers, and the program verifier pins the exact
      // per-element access, carrier set and count against the pack type.
      const bool packElement =
          source != nullptr && source->projections.size() == 1 &&
          source->projections.front().kind == MirProjectionKind::PackElement &&
          ((source->type.kind == SemanticType::Reference &&
            source->type.referenceAccess == loan.access &&
            loan.kind == MirLoanKind::Parameter) ||
           (source->type.kind == SemanticType::Class &&
            source->traits.containsBorrowedState &&
            loan.kind == MirLoanKind::Stored &&
            !loan.designatedFields.empty()) ||
           ((source->type.kind == SemanticType::StringView ||
             source->type.kind == SemanticType::CString) &&
            loan.kind == MirLoanKind::Stored &&
            loan.access == AccessMode::ReadOnly &&
            loan.designatedFields.empty() &&
            loan.additionalDependencies.empty() && loan.storedDependency == 0 &&
            !loan.lifecycleBound));
      if (!abstractStoredEntry(body, loan) && !capturedReference &&
          !capturedText &&
          (loan.producedBy != 0 || source == nullptr ||
           source->root != MirPlaceRootKind::Binding ||
           (!source->projections.empty() && !packElement) ||
           std::find(loan.carriers.begin(), loan.carriers.end(),
                     source->binding) == loan.carriers.end())) {
        return failure(body, owner,
                       "entry loan " + std::to_string(loan.id) +
                           " must originate at a formal parameter binding "
                           "that remains one of its carriers, or be an exact "
                           "abstract stored receiver/reference entry");
      }
    }
    if (loan.kind == MirLoanKind::Parameter && !loan.entry) {
      return failure(body, owner,
                     "parameter loan " + std::to_string(loan.id) +
                         " is not active at body entry");
    }
  }

  // Validate the union of physical reborrow and retained-dependency edges.
  // Their meanings remain distinct, but either edge extends the referenced
  // lifetime, so a cycle across the two families cannot be executable.
  std::vector<unsigned char> loanColors(body.loans.size(), 0);
  for (const MirLoan &loan : body.loans) {
    std::vector<std::pair<MirLoanId, bool>> pending{{loan.id, false}};
    while (!pending.empty()) {
      const auto [id, exit] = pending.back();
      pending.pop_back();
      if (exit) {
        loanColors[id - 1] = 2;
        continue;
      }
      if (loanColors[id - 1] == 2)
        continue;
      if (loanColors[id - 1] == 1) {
        return failure(body, owner,
                       "loan " + std::to_string(id) +
                           " participates in a parent/stored-dependency cycle");
      }
      loanColors[id - 1] = 1;
      pending.emplace_back(id, true);
      const MirLoan &record = body.loans[id - 1];
      if (record.parent != 0)
        pending.emplace_back(record.parent, false);
      if (record.storedDependency != 0)
        pending.emplace_back(record.storedDependency, false);
      for (const auto authority : additionalLoanAuthorities(body, record))
        pending.emplace_back(authority, false);
    }
  }

  // A return carrier remains callee-owned until cleanup succeeds.
  const auto isReturnCarrierType = [&](const SemanticType &type) {
    return type == body.returnType;
  };
  // Conditional and propagated owning values are materialized in a join
  // temporary, then transported by one exact Move SSA result. Their pending
  // return lifetime still owns that same physical place during callee cleanup.
  // Bind publication to the transport result without replacing its place or
  // accepting an arbitrary Temporary-rooted return obligation.
  const auto returnCarrierValue =
      [&](const MirDropObligation &obligation) -> MirValueId {
    const MirPlace *place = body.findPlace(obligation.place);
    if (place == nullptr || !place->projections.empty() ||
        place->sourceValue != obligation.value ||
        place->type != obligation.dropType.type) {
      return 0;
    }
    if (place->root == MirPlaceRootKind::Value) {
      const MirValue *value = body.findValue(place->value);
      return value != nullptr && value->sourceValue == obligation.value
                 ? value->id
                 : 0;
    }
    if (place->root != MirPlaceRootKind::Temporary || place->temporary == 0 ||
        place->value != 0) {
      return 0;
    }
    MirValueId result = 0;
    for (const MirValue &value : body.values) {
      if (value.sourceValue != obligation.value ||
          value.info.type != obligation.dropType.type ||
          value.info.category != ValueCategory::Value) {
        continue;
      }
      const MirBlock *block = body.findBlock(value.definitionBlock);
      if (block == nullptr)
        continue;
      const auto transport = std::find_if(
          block->instructions.begin(), block->instructions.end(),
          [&](const MirInstruction &instruction) {
            return instruction.id == value.definition &&
                   instruction.result == value.id &&
                   instruction.hirValue == obligation.value &&
                   instruction.kind == MirInstructionKind::Move &&
                   instruction.operation == MirOperation::None &&
                   instruction.intrinsic == IntrinsicKind::None &&
                   instruction.operands.size() == 1 &&
                   instruction.operands.front().kind == MirOperandKind::Move &&
                   instruction.operands.front().place == place->id &&
                   instruction.operands.front().type == place->type &&
                   instruction.lifecycle.empty();
          });
      if (transport == block->instructions.end())
        continue;
      if (result != 0)
        return 0;
      result = value.id;
    }
    return result;
  };
  std::unordered_set<HirDropObligationId> hirDropObligations;
  for (std::size_t index = 0; index < body.dropObligations.size(); ++index) {
    const MirDropObligation &obligation = body.dropObligations[index];
    const MirPlace *place = body.findPlace(obligation.place);
    const bool bindingKind = obligation.kind == MirDropObligationKind::Binding;
    const bool valueKind = obligation.kind == MirDropObligationKind::Value;
    const bool preparedKind =
        obligation.kind == MirDropObligationKind::PreparedParameter;
    const bool allocationKind =
        obligation.kind == MirDropObligationKind::ObjectAllocation;
    const bool returnKind =
        obligation.kind == MirDropObligationKind::ReturnResult;
    // Compiler-generated for one completed constructor subobject: no HIR
    // obligation or full-expression identity, and the place is the exact
    // This-rooted field place of its stage.
    const bool rollbackKind =
        obligation.kind == MirDropObligationKind::ConstructionRollback;
    const bool validHirIdentity =
        preparedKind || rollbackKind || allocationKind || returnKind
            ? obligation.hirObligation == 0
            : obligation.hirObligation != 0 &&
                  hirDropObligations.insert(obligation.hirObligation).second;
    const bool exactFullExpression =
        bindingKind || rollbackKind || returnKind
            ? obligation.fullExpression == 0 &&
                  obligation.hirFullExpression == 0
            : obligation.fullExpression != 0 &&
                  obligation.fullExpression <= body.fullExpressions.size() &&
                  body.fullExpressions[obligation.fullExpression - 1]
                          .hirExpression == obligation.hirFullExpression;
    const auto &dropType = obligation.dropType;
    const bool arrayRecipe =
        dropType.type.kind == SemanticType::Array && dropType.fixedArray &&
        dropType.type.arguments.size() == 1 && dropType.type.arrayLength != 0 &&
        dropType.type.arrayLengthParameterId == 0 &&
        dropType.aggregate.size() == 1 &&
        dropType.aggregate.front().type == dropType.type.arguments.front() &&
        dropType.aggregate.front().requiresActiveCleanup &&
        dropType.aggregate.front().uniqueOwnerField == 0 &&
        !dropType.aggregate.front().uniqueOwnerBase &&
        !dropType.aggregate.front().captureIndex && !dropType.classInstance &&
        !dropType.lambdaInstance && !dropType.uniquePointeeClass &&
        !dropType.polymorphicCleanup;
    if (obligation.id != index + 1 ||
        obligation.constructionOrder != index + 1 || !validHirIdentity ||
        place == nullptr || place->type != obligation.dropType.type ||
        obligation.dropType.type == SemanticType::Unknown ||
        obligation.dropType.type.kind == SemanticType::Reference ||
        (bindingKind != (obligation.binding != 0)) ||
        (((valueKind || returnKind) != (obligation.value != 0)) &&
         !rollbackKind) ||
        (rollbackKind && (obligation.value != 0 || obligation.binding != 0)) ||
        !exactFullExpression ||
        (obligation.initiallyActive && !bindingKind &&
         !(rollbackKind && body.kind == MirBodyKind::Constructor)) ||
        (rollbackKind && body.kind == MirBodyKind::Constructor &&
         (place->root != MirPlaceRootKind::This ||
          place->projections.size() != 1 ||
          (place->projections.front().kind != MirProjectionKind::Field &&
           place->projections.front().kind != MirProjectionKind::Base))) ||
        (rollbackKind && body.kind == MirBodyKind::FieldInitializers &&
         (place->root != MirPlaceRootKind::Binding || place->binding == 0 ||
          !place->projections.empty())) ||
        (rollbackKind && body.kind != MirBodyKind::Constructor &&
         body.kind != MirBodyKind::FieldInitializers) ||
        (returnKind && (returnCarrierValue(obligation) == 0 ||
                        !isReturnCarrierType(obligation.dropType.type))) ||
        ((preparedKind || allocationKind) &&
         (place->root != MirPlaceRootKind::Temporary || place->temporary == 0 ||
          place->sourceValue == 0)) ||
        (allocationKind &&
         (obligation.dropType.type.kind != SemanticType::UniqueOwner ||
          obligation.dropType.type.arguments.size() != 1 ||
          obligation.dropType.type.arguments.front().kind !=
              SemanticType::Class ||
          obligation.dropType.destructor || obligation.dropType.fixedArray ||
          obligation.dropType.uniquePointeeClass ||
          !obligation.dropType.aggregate.empty() ||
          !obligation.dropType.requiresActiveCleanup)) ||
        (obligation.dropType.type.kind == SemanticType::Class &&
         !obligation.dropType.classInstance) ||
        (obligation.dropType.classInstance &&
         obligation.dropType.type.kind != SemanticType::Class) ||
        (obligation.dropType.destructor && !obligation.dropType.classInstance &&
         !obligation.dropType.uniquePointeeClass &&
         (!obligation.dropType.fixedArray ||
          !obligation.dropType.fixedArray->leafClassInstance)) ||
        obligation.dropType.uniqueOwnerField != 0 ||
        obligation.dropType.uniqueOwnerBase ||
        obligation.dropType.captureIndex ||
        obligation.dropType.payloadVariant ||
        obligation.dropType.payloadField ||
        obligation.dropType.recursiveCleanup ||
        (obligation.dropType.uniquePointeeClass &&
         ((obligation.dropType.type.kind != SemanticType::UniqueOwner ||
           obligation.dropType.type.arguments.size() != 1 ||
           obligation.dropType.type.arguments.front().kind !=
               SemanticType::Class) ||
          obligation.dropType.fixedArray ||
          obligation.dropType.lambdaInstance ||
          (obligation.dropType.polymorphicCleanup
               ? obligation.dropType.destructor ||
                     !obligation.dropType.aggregate.empty()
           : obligation.dropType.destructor
               ? !obligation.dropType.aggregate.empty()
               // A passive class has allocation cleanup but no pointee drop.
               // Program verification proves the exact class/recipe pairing.
               : obligation.dropType.aggregate.size() > 1))) ||
        (obligation.dropType.polymorphicCleanup &&
         !obligation.dropType.uniquePointeeClass) ||
        (!obligation.dropType.aggregate.empty() &&
         !obligation.dropType.uniquePointeeClass && !arrayRecipe &&
         obligation.dropType.type.kind != SemanticType::Enum &&
         !(obligation.dropType.type.kind == SemanticType::Lambda &&
           obligation.dropType.lambdaInstance &&
           !obligation.dropType.classInstance &&
           !obligation.dropType.destructor &&
           !obligation.dropType.fixedArray) &&
         (obligation.dropType.type.kind != SemanticType::Class ||
          !obligation.dropType.classInstance ||
          obligation.dropType.fixedArray ||
          obligation.dropType.lambdaInstance))) {
      return failure(body, owner,
                     "drop obligation " + std::to_string(obligation.id) +
                         " has an invalid identity, place, or type");
    }
    if (bindingKind && (place->root != MirPlaceRootKind::Binding ||
                        place->binding != obligation.binding)) {
      return failure(body, owner,
                     "binding drop obligation does not name its exact place");
    }
    if (valueKind && place->sourceValue != obligation.value) {
      return failure(body, owner,
                     "value drop obligation does not retain source identity");
    }
  }

  const auto operandCarriesObligation =
      [&](const MirOperand &operand, const MirDropObligation &obligation) {
        if (operand.type != obligation.dropType.type) {
          return false;
        }
        if (operand.kind == MirOperandKind::Value) {
          const MirValue *value = body.findValue(operand.value);
          if (obligation.kind == MirDropObligationKind::Value) {
            return value != nullptr && value->sourceValue == obligation.value;
          }
          const MirInstruction *definition =
              value == nullptr ? nullptr
                               : linearValueDefinition(body, operand.value);
          if (obligation.kind == MirDropObligationKind::Binding &&
              definition != nullptr &&
              definition->kind == MirInstructionKind::Move &&
              definition->operands.size() == 1 &&
              definition->operands.front().kind == MirOperandKind::Move &&
              definition->operands.front().place == obligation.place) {
            const MirPlace *place = body.findPlace(obligation.place);
            return place != nullptr && place->projections.size() == 1 &&
                   place->projections.front().kind ==
                       MirProjectionKind::PackElement;
          }
          return obligation.kind == MirDropObligationKind::PreparedParameter &&
                 definition != nullptr &&
                 definition->kind == MirInstructionKind::CallInput &&
                 definition->preparedParameterDrop == obligation.id;
        }
        if (operand.kind == MirOperandKind::Copy ||
            operand.kind == MirOperandKind::Move ||
            operand.kind == MirOperandKind::Address ||
            operand.kind == MirOperandKind::BorrowRead ||
            operand.kind == MirOperandKind::BorrowWrite) {
          const MirPlace *place = body.findPlace(operand.place);
          const MirPlace *required = body.findPlace(obligation.place);
          if (place == nullptr || required == nullptr) {
            return false;
          }
          if (place->id == required->id) {
            return true;
          }
          if (obligation.kind == MirDropObligationKind::Binding) {
            return place->root == MirPlaceRootKind::Binding &&
                   place->binding == obligation.binding &&
                   place->projections.empty();
          }
          return obligation.kind == MirDropObligationKind::Value &&
                 place->sourceValue == obligation.value &&
                 place->projections.empty();
        }
        return false;
      };
  // The final instruction before a return. An async resume body completes
  // its frame (`AsyncComplete`) after it, immediately before the return; the
  // result was already published into the frame before that completion.
  const auto lastBeforeReturn = [&](const MirBlock &block,
                                    const MirInstruction &instruction) {
    const auto &instructions = block.instructions;
    if (&instruction == &instructions.back())
      return true;
    return body.asyncResume && instructions.size() >= 2 &&
           &instruction == &instructions[instructions.size() - 2] &&
           instructions.back().kind == MirInstructionKind::AsyncComplete;
  };
  const auto prematureReturnTransfer =
      [&](const MirBlock &block, const MirInstruction &instruction,
          const MirDropObligation &obligation) {
        if (instruction.kind != MirInstructionKind::Lifecycle ||
            obligation.kind != MirDropObligationKind::Value ||
            !isReturnCarrierType(obligation.dropType.type) ||
            std::none_of(body.blocks.begin(), body.blocks.end(),
                         [&](const auto &candidate) {
                           const auto &term = candidate.terminator;
                           const auto *value =
                               term.value &&
                                       term.value->kind == MirOperandKind::Value
                                   ? body.findValue(term.value->value)
                                   : nullptr;
                           return term.kind == MirTerminatorKind::Return &&
                                  value != nullptr &&
                                  value->sourceValue == obligation.value;
                         }))
          return false;
        std::vector<MirBlockId> pending{block.id};
        std::unordered_set<MirBlockId> visited;
        while (!pending.empty()) {
          const auto id = pending.back();
          pending.pop_back();
          if (!visited.insert(id).second)
            continue;
          const auto *candidate = body.findBlock(id);
          if (candidate == nullptr)
            continue;
          if (candidate->terminator.kind == MirTerminatorKind::Invoke)
            return true;
          const auto edges = successors(candidate->terminator);
          pending.insert(pending.end(), edges.begin(), edges.end());
        }
        return false;
      };
  const auto instructionConsumesObligation =
      [&](const MirInstruction &instruction,
          const MirDropObligation &obligation) {
        if (obligation.kind == MirDropObligationKind::ObjectAllocation) {
          return instruction.kind == MirInstructionKind::Lifecycle &&
                 instruction.objectAllocation == obligation.id;
        }
        if (obligation.kind == MirDropObligationKind::PreparedParameter &&
            instruction.kind == MirInstructionKind::Call &&
            instruction.receiver &&
            operandCarriesObligation(*instruction.receiver, obligation)) {
          return true;
        }
        for (std::size_t index = 0; index < instruction.operands.size();
             ++index) {
          const MirOperand &operand = instruction.operands[index];
          bool consuming = operand.kind == MirOperandKind::Move;
          if (operand.kind == MirOperandKind::Value) {
            switch (instruction.kind) {
            case MirInstructionKind::Initialize:
            case MirInstructionKind::Assign:
              consuming = index == 0;
              break;
            case MirInstructionKind::Call:
            case MirInstructionKind::Construct:
            case MirInstructionKind::InitializeBase:
              consuming = index < instruction.parameterTypes.size() &&
                          instruction.parameterTypes[index].kind !=
                              SemanticType::Reference;
              // The reference-shaped special-member formal selects a
              // generated move; its input is an owned SSA value, not a borrow.
              // Ordinary reference parameters retain the non-consuming rule.
              consuming =
                  consuming ||
                  (instruction.kind == MirInstructionKind::Construct &&
                   instruction.constructorKind == ConstructorKind::Move &&
                   !instruction.constructorTarget &&
                   !instruction.functionTarget && !instruction.receiver &&
                   instruction.callSite == 0 &&
                   instruction.intrinsic == IntrinsicKind::None &&
                   instruction.operands.size() == 1 &&
                   instruction.parameterTypes.size() == 1 &&
                   instruction.parameterTypes.front().kind ==
                       SemanticType::Reference &&
                   instruction.parameterTypes.front().arguments ==
                       std::vector<SemanticType>{instruction.info.type} &&
                   operand.type == instruction.info.type &&
                   instruction.info.type.kind == SemanticType::Class &&
                   instruction.result && instruction.definedFailure.empty());
              break;
            case MirInstructionKind::CallInput:
              consuming =
                  index == 0 &&
                  (instruction.callInputKind == HirCallInputKind::MoveValue ||
                   instruction.callInputKind ==
                       HirCallInputKind::MoveBorrowedTemporary);
              break;
            case MirInstructionKind::Compute:
              consuming =
                  instruction.operation == MirOperation::Aggregate ||
                  instruction.operation == MirOperation::PayloadConstruct ||
                  (instruction.operation == MirOperation::Closure &&
                   index < instruction.closureCaptureModes.size() &&
                   instruction.closureCaptureModes[index] ==
                       LambdaCaptureMode::Move) ||
                  ((instruction.operation == MirOperation::Identity ||
                    instruction.operation == MirOperation::Convert ||
                    instruction.operation == MirOperation::Comma) &&
                   index + 1 == instruction.operands.size());
              break;
            default:
              consuming = false;
              break;
            }
          }
          if (consuming && operandCarriesObligation(operand, obligation)) {
            return true;
          }
        }
        return false;
      };
  const auto instructionProducesObligation =
      [&](const MirInstruction &instruction,
          const MirDropObligation &obligation) {
        if (instruction.kind == MirInstructionKind::InitializeBase) {
          const MirPlace *place = body.findPlace(obligation.place);
          return obligation.kind ==
                     MirDropObligationKind::ConstructionRollback &&
                 place != nullptr && place->root == MirPlaceRootKind::This &&
                 place->projections.size() == 1 &&
                 place->projections.front().kind == MirProjectionKind::Base &&
                 instruction.destination == place->id &&
                 instruction.successResultDrop == obligation.id &&
                 instruction.info.type == obligation.dropType.type;
        }
        if (obligation.kind == MirDropObligationKind::ObjectAllocation) {
          return instruction.kind == MirInstructionKind::AllocateObject &&
                 instruction.objectAllocation == obligation.id &&
                 instruction.destination == obligation.place &&
                 instruction.info.type == obligation.dropType.type;
        }
        const MirPlace *place = body.findPlace(obligation.place);
        const MirValue *result =
            instruction.result ? body.findValue(*instruction.result) : nullptr;
        const bool valueResult =
            obligation.kind == MirDropObligationKind::Value &&
            result != nullptr && result->sourceValue == obligation.value &&
            instruction.hirValue == obligation.value;
        const bool preparedResult =
            obligation.kind == MirDropObligationKind::PreparedParameter &&
            instruction.kind == MirInstructionKind::CallInput &&
            instruction.preparedParameterDrop == obligation.id &&
            result != nullptr && result->sourceValue == instruction.hirValue;
        if ((!valueResult && !preparedResult) || place == nullptr ||
            instruction.info.type != obligation.dropType.type) {
          return false;
        }
        if (place->root == MirPlaceRootKind::Value) {
          // A producer creates its result only here (or on its Invoke
          // success edge); an already-live value slot contradicts that
          // publication contract independently of drop-state metadata.
          return place->value == result->id && !instruction.destination &&
                 !place->initiallyAvailable;
        }
        if (place->root != MirPlaceRootKind::Temporary) {
          return false;
        }
        if (instruction.destination == place->id) {
          return true;
        }
        return (instruction.kind == MirInstructionKind::Call ||
                instruction.kind == MirInstructionKind::Construct ||
                (instruction.kind == MirInstructionKind::Compute &&
                 isPassiveScalarValueType(instruction.info.type))) &&
               !instruction.destination &&
               instruction.successResultDrop == obligation.id;
      };
  const auto initializationTargetsObligation =
      [&](const MirInstruction &instruction,
          const MirDropObligation &obligation) {
        const MirPlace *place = body.findPlace(obligation.place);
        return instruction.kind == MirInstructionKind::Initialize &&
               place != nullptr && instruction.destination == place->id &&
               instruction.info.type == obligation.dropType.type;
      };
  const auto materializingInstructionKind = [](MirInstructionKind kind) {
    return kind == MirInstructionKind::Compute ||
           kind == MirInstructionKind::Move ||
           kind == MirInstructionKind::CallInput ||
           kind == MirInstructionKind::Call ||
           kind == MirInstructionKind::Construct;
  };

  if (body.valueUses.size() != body.values.size()) {
    return failure(body, owner,
                   "value-use index size does not match the value table");
  }
  std::vector<std::size_t> definitionCounts(body.values.size(), 0);
  for (const MirBlock &block : body.blocks) {
    for (const MirBlockParameter &parameter : block.parameters) {
      if (parameter.value != 0 && parameter.value <= definitionCounts.size()) {
        ++definitionCounts[parameter.value - 1];
      }
    }
  }
  // A resume body's loaded frame state is the one value without a source
  // expression: the entry block's only instruction defines it.
  const MirBlock *resumeEntry =
      body.asyncResume ? body.findBlock(body.entry) : nullptr;
  const MirValueId frameState =
      resumeEntry != nullptr && resumeEntry->instructions.size() == 1 &&
              resumeEntry->instructions.front().kind ==
                  MirInstructionKind::AsyncLoadState &&
              resumeEntry->instructions.front().result
          ? *resumeEntry->instructions.front().result
          : 0;
  for (std::size_t index = 0; index < body.values.size(); ++index) {
    const MirValue &value = body.values[index];
    const bool blockParameter =
        definitionCounts[index] == 1 && value.definition == 0;
    if (value.id != index + 1 ||
        (value.sourceValue == 0 && value.id != frameState) ||
        value.definitionBlock == 0 ||
        (!blockParameter && value.definition == 0)) {
      return failure(body, owner,
                     "value " + std::to_string(value.id) +
                         " has an invalid identity, provenance, or definition");
    }
    for (const MirValueUse &use : body.valueUses[index]) {
      if (use.value != value.id) {
        return failure(body, owner,
                       "value-use index is stored under the wrong value");
      }
    }
  }

  std::unordered_set<MirInstructionId> instructionIds;
  std::unordered_map<MirInstructionId, std::size_t> instructionOrders;
  std::unordered_map<MirInstructionId, MirBlockId> instructionBlocks;
  std::unordered_map<MirInstructionId, const MirInstruction *> instructionsById;
  std::vector<std::size_t> fullExpressionMarkers(body.fullExpressions.size(),
                                                 0);
  std::vector<std::size_t> primaryFullExpressionMarkers(
      body.fullExpressions.size(), 0);
  std::vector<std::size_t> cleanupBoundaryMarkers(body.cleanupBoundaries.size(),
                                                  0);
  std::vector<std::size_t> failureParameterCounts(body.failureRecords.size(),
                                                  0);
  std::vector<std::size_t> failureInvokeCounts(body.failureRecords.size(), 0);
  std::vector<std::size_t> failureEndpointCounts(body.failureRecords.size(), 0);
  std::unordered_map<MirInstructionId, std::size_t> invokedInstructions;
  const auto terminalContinuationIsUnreachable =
      [&](const MirBlock &start, std::size_t instructionIndex) {
        const MirBlock *block = &start;
        std::size_t next = instructionIndex + 1;
        std::unordered_set<MirBlockId> visited;
        while (block != nullptr && visited.insert(block->id).second) {
          // Only lifetime bookkeeping may occupy the impossible successful
          // continuation. In particular, no later argument, expression or
          // ordinary return may be made reachable by losing terminality.
          for (; next < block->instructions.size(); ++next) {
            const MirInstruction &tail = block->instructions[next];
            if (!tail.tombstone && tail.kind != MirInstructionKind::Lifecycle &&
                tail.kind != MirInstructionKind::EndBorrow &&
                tail.kind != MirInstructionKind::Drop) {
              return false;
            }
          }
          const MirTerminator &terminator = block->terminator;
          if (terminator.kind == MirTerminatorKind::Unreachable) {
            return true;
          }
          if (terminator.kind != MirTerminatorKind::Goto &&
              terminator.kind != MirTerminatorKind::Invoke) {
            return false;
          }
          block = body.findBlock(terminator.target);
          next = 0;
        }
        return false;
      };
  for (std::size_t index = 0; index < body.blocks.size(); ++index) {
    const MirBlock &block = body.blocks[index];
    if (block.id != index + 1) {
      return failure(body, owner,
                     "block identity does not match stored block order");
    }
    for (std::size_t instructionIndex = 0;
         instructionIndex < block.instructions.size(); ++instructionIndex) {
      if (block.instructions[instructionIndex].neverReturns &&
          !terminalContinuationIsUnreachable(block, instructionIndex)) {
        return failure(body, owner,
                       "terminal call has an ordinary normal continuation",
                       block.id, block.instructions[instructionIndex].id);
      }
    }
    if (body.kind != MirBodyKind::Module &&
        block.programInitializationStep != 0) {
      return failure(body, owner,
                     "non-module block carries a program-initialization step",
                     block.id);
    }
    if (block.id == body.entry && !block.parameters.empty()) {
      return failure(body, owner,
                     "entry block cannot require incoming value arguments",
                     block.id);
    }
    if (block.failureParameter != 0 && !block.parameters.empty()) {
      return failure(body, owner,
                     "failure-record block cannot also bind value parameters",
                     block.id);
    }
    std::unordered_set<MirValueId> blockParameters;
    for (const MirBlockParameter &parameter : block.parameters) {
      const MirValue *value = body.findValue(parameter.value);
      if (value == nullptr || !blockParameters.insert(parameter.value).second ||
          !isMirBlockParameterType(parameter.type) ||
          parameter.sourceValue == 0 || value->definitionBlock != block.id ||
          value->definition != 0 ||
          value->sourceValue != parameter.sourceValue ||
          value->info.type != parameter.type) {
        return failure(body, owner,
                       "block parameter has an invalid value, type, or "
                       "source provenance",
                       block.id);
      }
    }
    if (block.failureParameter != 0) {
      const MirFailureRecord *record =
          body.findFailureRecord(block.failureParameter);
      if (record == nullptr || record->parameterBlock != block.id ||
          block.id == body.entry) {
        return failure(body, owner,
                       "failure block has an invalid fixed-record parameter",
                       block.id);
      }
      ++failureParameterCounts[block.failureParameter - 1];
    }
    if (block.activeFailure != 0) {
      const MirFailureRecord *active =
          body.findFailureRecord(block.activeFailure);
      if (active == nullptr || block.id == body.entry) {
        return failure(body, owner,
                       "failure-cleanup block has an invalid active record",
                       block.id);
      }
      if (block.failureParameter != 0) {
        const MirFailureRecord *parameter =
            body.findFailureRecord(block.failureParameter);
        const bool producerRecord =
            parameter != nullptr &&
            parameter->kind == MirFailureRecordKind::Producer;
        const MirBlock *producer =
            !producerRecord ? nullptr
                            : body.findBlock(parameter->producerBlock);
        const bool primary = block.failureParameter == block.activeFailure &&
                             producer != nullptr &&
                             producer->activeFailure == 0;
        const bool secondary = block.failureParameter != block.activeFailure &&
                               producer != nullptr &&
                               producer->activeFailure == block.activeFailure;
        // A shared cleanup suffix binds its own continuation record. It has
        // no producer: the failures entering it keep their own records, and
        // its entry is reached only by ContinueFailure edges (checked below).
        const bool continuation =
            parameter != nullptr &&
            parameter->kind == MirFailureRecordKind::Continuation &&
            block.failureParameter == block.activeFailure &&
            parameter->producerBlock == 0 &&
            parameter->producerInstruction == 0 &&
            parameter->hostedStartupOperation == 0 &&
            body.kind != MirBodyKind::HostedStartup;
        if (!primary && !secondary && !continuation) {
          return failure(body, owner,
                         "failure parameter does not bind a primary, the "
                         "first cleanup secondary, or a shared cleanup "
                         "continuation",
                         block.id);
        }
      }
    } else if (block.failureParameter != 0) {
      return failure(body, owner,
                     "failure parameter is not carried as active cleanup",
                     block.id);
    }
    std::size_t previousFailureDrop = std::numeric_limits<std::size_t>::max();
    for (std::size_t instructionIndex = 0;
         instructionIndex < block.instructions.size(); ++instructionIndex) {
      const MirInstruction &instruction = block.instructions[instructionIndex];
      if (instruction.tombstone) {
        if (block.activeFailure != 0 || instruction.id == 0 ||
            !instructionIds.insert(instruction.id).second ||
            !validInstructionShape(instruction) ||
            (instruction.result && !validValue(*instruction.result))) {
          return failure(body, owner,
                         "instruction tombstone has an invalid canonical "
                         "shape or identity",
                         block.id, instruction.id);
        }
        instructionOrders.emplace(instruction.id, instructionIndex);
        instructionBlocks.emplace(instruction.id, block.id);
        instructionsById.emplace(instruction.id, &instruction);
        if (instruction.result) {
          const MirValue &value = body.values[*instruction.result - 1];
          if (value.definitionBlock != block.id ||
              value.definition != instruction.id ||
              value.info.type != instruction.info.type ||
              !body.valueUses[*instruction.result - 1].empty()) {
            return failure(body, owner,
                           "instruction tombstone retains a live or mismatched "
                           "result",
                           block.id, instruction.id);
          }
          ++definitionCounts[*instruction.result - 1];
        }
        continue;
      }
      if (block.activeFailure != 0) {
        const bool failureDrop =
            instruction.kind == MirInstructionKind::Drop &&
            instruction.lifecycle.size() == 1 &&
            instruction.lifecycle.front().kind == MirLifecycleEventKind::Drop &&
            instruction.lifecycle.front().failureCleanup;
        const bool failureBoundary =
            instruction.kind == MirInstructionKind::Lifecycle &&
            instruction.cleanupBoundaryEnd != 0 &&
            instruction.cleanupBoundaryEnd <= body.cleanupBoundaries.size() &&
            body.cleanupBoundaries[instruction.cleanupBoundaryEnd - 1].kind ==
                MirCleanupBoundaryKind::Failure;
        const bool endpointRestore =
            instructionIndex == 0 &&
            instruction.kind == MirInstructionKind::RestoreRangeCursor &&
            std::any_of(
                body.rangeIterations.begin(), body.rangeIterations.end(),
                [&](const auto &range) {
                  return range.endpointParking &&
                         range.endpointParking->cursor == instruction.loan &&
                         range.endpointParking->endValue ==
                             instruction.hirValue &&
                         range.hirStatement == instruction.hirStatement &&
                         std::find(
                             range.endpointParking->failureRestores.begin(),
                             range.endpointParking->failureRestores.end(),
                             instruction.id) !=
                             range.endpointParking->failureRestores.end();
                });
        if (instruction.kind != MirInstructionKind::EndBorrow && !failureDrop &&
            !failureBoundary && !endpointRestore) {
          return failure(body, owner,
                         "failure block contains a non-cleanup instruction",
                         block.id, instruction.id);
        }
        if (failureDrop) {
          const MirDropObligation *obligation =
              body.findDropObligation(instruction.lifecycle.front().source);
          if (obligation == nullptr ||
              obligation->constructionOrder >= previousFailureDrop) {
            return failure(body, owner,
                           "failure cleanup sequence is not in reverse "
                           "construction order",
                           block.id, instruction.id);
          }
          previousFailureDrop = obligation->constructionOrder;
        }
      }
      if (!validFailureInstructionShape(instruction) ||
          !validSafetyDischarges(instruction)) {
        const DefinedFailureOrigin *firstOrigin =
            instruction.definedFailure.localOrigins.empty()
                ? nullptr
                : &instruction.definedFailure.localOrigins.front();
        return failure(
            body, owner,
            "defined-failure metadata or safety-discharge metadata does not "
            "match instruction kind " +
                std::to_string(static_cast<unsigned>(instruction.kind)) +
                " and propagation " +
                std::to_string(static_cast<unsigned>(
                    instruction.definedFailure.propagation)) +
                "; local origins=" +
                std::to_string(instruction.definedFailure.localOrigins.size()) +
                (firstOrigin == nullptr
                     ? std::string{}
                     : ", first anchor unit=" +
                           std::to_string(firstOrigin->sourceUnit) +
                           " outcomes=" +
                           std::to_string(firstOrigin->outcomes.size())),
            block.id, instruction.id);
      }
      const auto exactPayloadFieldPublication =
          [&](const MirOperand &operand, const MirInstruction &producer) {
            const auto *published =
                instruction.loan ? body.findLoan(*instruction.loan) : nullptr;
            const auto *retained = body.findLoan(operand.loan);
            const auto *value = body.findValue(operand.value);
            if (body.kind != MirBodyKind::Constructor || !published ||
                !retained || !value || published->kind != MirLoanKind::Stored ||
                !published->storedField ||
                retained->kind != MirLoanKind::Stored || retained->entry ||
                retained->escapes || operand.place ||
                value->info.type != operand.type ||
                producer.id != value->definition ||
                producer.result != operand.value ||
                producer.loan != retained->id ||
                producer.hirValue != retained->producedBy ||
                producer.kind != MirInstructionKind::Compute ||
                producer.operation != MirOperation::PayloadConstruct ||
                operand.type.kind != SemanticType::Enum ||
                !producer.enumOwner || !producer.enumVariant ||
                !value->borrowDependencies ||
                value->borrowDependencies->dependencies.empty() ||
                !published->escapes || published->entry || published->parent ||
                published->storedDependency || retained->storedDependency ||
                published->producedBy != producer.hirValue ||
                published->source != retained->source ||
                published->access != retained->access ||
                published->designatedFields != retained->designatedFields ||
                published->conditions != retained->conditions ||
                published->additionalDependencies !=
                    retained->additionalDependencies)
              return false;
            std::vector<MirLoanDependency> exact{
                {.source = retained->source,
                 .parent = retained->parent,
                 .designatedFields = retained->designatedFields,
                 .access = retained->access,
                 .conditions = retained->conditions}};
            exact.insert(exact.end(), retained->additionalDependencies.begin(),
                         retained->additionalDependencies.end());
            if (exact != value->borrowDependencies->dependencies)
              return false;
            bool initialized = false;
            for (const auto &stage : block.instructions) {
              if (stage.id == instruction.id)
                break;
              if (stage.kind != MirInstructionKind::Initialize ||
                  stage.hirValue != producer.hirValue)
                continue;
              const auto *destination = stage.destination
                                            ? body.findPlace(*stage.destination)
                                            : nullptr;
              if (initialized || !stage.constructorInitializer ||
                  !destination || destination->root != MirPlaceRootKind::This ||
                  destination->projections.size() != 1 ||
                  destination->projections.front().kind !=
                      MirProjectionKind::Field ||
                  destination->projections.front().field !=
                      published->storedField ||
                  destination->type != operand.type ||
                  stage.operands.size() != 1 ||
                  stage.operands.front().kind != MirOperandKind::Value ||
                  stage.operands.front().value != operand.value ||
                  stage.operands.front().type != operand.type)
                return false;
              initialized = true;
            }
            return initialized;
          };
      const bool baseCarrierPublication =
          publishesForwardedBaseCarrier(body, block, instruction);
      const bool invalidLoanValueEvidence = std::any_of(
          instruction.operands.begin(), instruction.operands.end(),
          [&](const MirOperand &operand) {
            if (operand.kind != MirOperandKind::Loan || operand.value == 0) {
              return false;
            }
            const MirLoan *published =
                instruction.loan ? body.findLoan(*instruction.loan) : nullptr;
            const MirLoan *retained = body.findLoan(operand.loan);
            const bool storedCarrier =
                retained != nullptr && retained->kind == MirLoanKind::Stored &&
                retained->entry && !retained->designatedFields.empty();
            const bool dynamicTextCarrier =
                retained != nullptr && retained->kind == MirLoanKind::Stored &&
                retained->designatedFields.empty() &&
                (operand.type.kind == SemanticType::StringView ||
                 operand.type.kind == SemanticType::CString) &&
                published != nullptr &&
                published->access == AccessMode::ReadOnly;
            const bool callResult = retained != nullptr &&
                                    retained->kind == MirLoanKind::CallResult &&
                                    !retained->entry && !retained->escapes &&
                                    retained->producedBy != 0;
            const auto *value = body.findValue(operand.value);
            const auto *definition =
                value ? body.findBlock(value->definitionBlock) : nullptr;
            const bool constructedField =
                body.kind == MirBodyKind::Constructor && published &&
                published->kind == MirLoanKind::Stored &&
                published->storedField != 0 && retained && !retained->entry &&
                retained->kind == MirLoanKind::Stored && !retained->escapes &&
                value && definition && operand.place == 0 &&
                value->info.type == operand.type &&
                std::any_of(
                    definition->instructions.begin(),
                    definition->instructions.end(), [&](const auto &producer) {
                      return producer.id == value->definition &&
                             ((producer.kind == MirInstructionKind::Construct &&
                               producer.constructorTarget) ||
                              exactPayloadFieldPublication(operand,
                                                           producer)) &&
                             producer.result == operand.value &&
                             producer.loan == retained->id &&
                             producer.hirValue == retained->producedBy;
                    });
            return instruction.kind != MirInstructionKind::Borrow ||
                   instruction.operands.size() != 1 || published == nullptr ||
                   (published->kind != MirLoanKind::Return &&
                    !(body.kind == MirBodyKind::Constructor &&
                      published->kind == MirLoanKind::Stored &&
                      (published->storedField != 0 || baseCarrierPublication) &&
                      (storedCarrier || constructedField))) ||
                   (!storedCarrier && !dynamicTextCarrier &&
                    !constructedField &&
                    (!callResult || operand.place != 0 || operand.value != 0));
          });
      if (instruction.id == 0 ||
          !instructionIds.insert(instruction.id).second ||
          instruction.intrinsic == IntrinsicKind::Count ||
          (instruction.destination && !validPlace(*instruction.destination)) ||
          (instruction.receiver && !validOperand(*instruction.receiver)) ||
          (instruction.loan && !validLoan(*instruction.loan)) ||
          (instruction.result && !validValue(*instruction.result)) ||
          (instruction.preparedParameterDrop &&
           body.findDropObligation(*instruction.preparedParameterDrop) ==
               nullptr) ||
          (instruction.successResultDrop &&
           body.findDropObligation(*instruction.successResultDrop) ==
               nullptr) ||
          (instruction.successResultDestination &&
           body.findPlace(*instruction.successResultDestination) == nullptr) ||
          std::any_of(instruction.operands.begin(), instruction.operands.end(),
                      [&](const MirOperand &operand) {
                        return !validOperand(operand);
                      }) ||
          invalidLoanValueEvidence || !validInstructionShape(instruction)) {
        return failure(body, owner,
                       "instruction has an invalid shape or reference",
                       block.id, instruction.id);
      }
      if (instruction.fullExpressionEnd != 0) {
        if (instruction.fullExpressionEnd > body.fullExpressions.size()) {
          return failure(body, owner,
                         "full-expression marker names an invalid boundary",
                         block.id, instruction.id);
        }
        ++fullExpressionMarkers[instruction.fullExpressionEnd - 1];
        if (!instruction.earlyExitFullExpressionEnd) {
          ++primaryFullExpressionMarkers[instruction.fullExpressionEnd - 1];
        }
        const MirFullExpression &expression =
            body.fullExpressions[instruction.fullExpressionEnd - 1];
        const bool statementBoundary = expression.statement != 0;
        if (instruction.hirStatement != expression.statement ||
            (statementBoundary &&
             std::find(expression.roots.begin(), expression.roots.end(),
                       instruction.hirValue) == expression.roots.end()) ||
            (!statementBoundary && instruction.hirValue != 0)) {
          return failure(body, owner,
                         "full-expression marker does not retain its exact "
                         "HIR boundary identity",
                         block.id, instruction.id);
        }
      }
      if (instruction.cleanupBoundaryEnd != 0) {
        if (instruction.cleanupBoundaryEnd > body.cleanupBoundaries.size()) {
          return failure(body, owner,
                         "cleanup marker names an invalid boundary", block.id,
                         instruction.id);
        }
        const MirCleanupBoundary &boundary =
            body.cleanupBoundaries[instruction.cleanupBoundaryEnd - 1];
        if ((boundary.kind == MirCleanupBoundaryKind::Failure) !=
            (block.activeFailure != 0)) {
          return failure(body, owner,
                         "cleanup boundary is attached to the wrong control "
                         "flow kind",
                         block.id, instruction.id);
        }
        ++cleanupBoundaryMarkers[instruction.cleanupBoundaryEnd - 1];
      }
      const auto validLifecycleObligation = [&](MirDropObligationId id) {
        return id != 0 && body.findDropObligation(id) != nullptr;
      };
      // Assignment consumes its held owning RHS, even when the destination is
      // a borrowed referent and has no drop obligation in this body. Checking
      // only lifecycle events that are present misses a deleted Replace: the
      // source would otherwise remain live and be dropped after publication.
      // A conversion into a distinct owning wrapper instead transfers the
      // source out; the destination keeps owning the converted value.
      if (instruction.kind == MirInstructionKind::Assign) {
        const MirPlace *assigned =
            instruction.destination ? body.findPlace(*instruction.destination)
                                    : nullptr;
        for (const MirDropObligation &source : body.dropObligations) {
          if (source.kind != MirDropObligationKind::Value ||
              !source.dropType.requiresActiveCleanup ||
              !instructionConsumesObligation(instruction, source))
            continue;
          const MirLifecycleEventKind transfer =
              assigned != nullptr && assigned->type != source.dropType.type
                  ? MirLifecycleEventKind::TransferOut
                  : MirLifecycleEventKind::Replace;
          if (std::count_if(
                  instruction.lifecycle.begin(), instruction.lifecycle.end(),
                  [&](const MirLifecycleEvent &event) {
                    return event.kind == transfer && event.source == source.id;
                  }) != 1)
            return failure(
                body, owner,
                "owning assignment lacks its exact replacement transfer",
                block.id, instruction.id);
        }
      }
      for (const MirLifecycleEvent &event : instruction.lifecycle) {
        const bool hasSource = event.source != 0;
        const bool hasTarget = event.target != 0;
        bool validEvent = !event.conditional && !event.failureCleanup;
        switch (event.kind) {
        case MirLifecycleEventKind::Initialize:
          validEvent = !hasSource && hasTarget && !event.conditional &&
                       !event.failureCleanup;
          break;
        case MirLifecycleEventKind::Move:
        case MirLifecycleEventKind::Reparent:
          validEvent = hasSource && hasTarget && event.source != event.target &&
                       !event.conditional && !event.failureCleanup;
          break;
        case MirLifecycleEventKind::Replace:
          validEvent = hasSource && event.source != event.target &&
                       !event.conditional && !event.failureCleanup;
          break;
        case MirLifecycleEventKind::TransferOut:
          validEvent = hasSource && !hasTarget && !event.conditional &&
                       !event.failureCleanup;
          break;
        case MirLifecycleEventKind::Drop:
          validEvent = hasSource && !hasTarget;
          break;
        }
        validEvent = validEvent &&
                     (!hasSource || validLifecycleObligation(event.source)) &&
                     (!hasTarget || validLifecycleObligation(event.target));
        if (!validEvent) {
          return failure(body, owner,
                         "instruction has an invalid lifecycle event", block.id,
                         instruction.id);
        }
        const MirDropObligation *source =
            hasSource ? body.findDropObligation(event.source) : nullptr;
        const MirDropObligation *target =
            hasTarget ? body.findDropObligation(event.target) : nullptr;
        if (source != nullptr && target != nullptr &&
            source->dropType.type != target->dropType.type) {
          return failure(body, owner,
                         "lifecycle source and target types do not match",
                         block.id, instruction.id);
        }
        bool boundToInstruction = true;
        switch (event.kind) {
        case MirLifecycleEventKind::Initialize:
          boundToInstruction =
              target != nullptr &&
              (initializationTargetsObligation(instruction, *target) ||
               (instruction.kind == MirInstructionKind::AllocateObject &&
                target->kind == MirDropObligationKind::ObjectAllocation &&
                instruction.objectAllocation == target->id &&
                instruction.destination == target->place &&
                instruction.info.type == target->dropType.type) ||
               ((instruction.kind == MirInstructionKind::Compute ||
                 instruction.kind == MirInstructionKind::Move ||
                 instruction.kind == MirInstructionKind::CallInput ||
                 instruction.kind == MirInstructionKind::Call ||
                 instruction.kind == MirInstructionKind::Construct ||
                 instruction.kind == MirInstructionKind::InitializeBase) &&
                instructionProducesObligation(instruction, *target)));
          break;
        case MirLifecycleEventKind::Move:
          boundToInstruction =
              source != nullptr && target != nullptr &&
              (instruction.kind == MirInstructionKind::Move ||
               (instruction.kind == MirInstructionKind::CallInput &&
                instruction.callInputKind == HirCallInputKind::MoveValue &&
                instruction.preparedParameterDrop == target->id &&
                source->kind == MirDropObligationKind::Binding)) &&
              instructionConsumesObligation(instruction, *source) &&
              instructionProducesObligation(instruction, *target);
          break;
        case MirLifecycleEventKind::Reparent:
          boundToInstruction =
              source != nullptr && target != nullptr &&
              ((instruction.kind == MirInstructionKind::Lifecycle &&
                source->kind == MirDropObligationKind::Value &&
                target->kind == MirDropObligationKind::ReturnResult &&
                instruction.hirValue == source->value &&
                source->value == target->value &&
                source->place == target->place &&
                source->dropType == target->dropType && !event.conditional &&
                !event.failureCleanup) ||
               (instructionConsumesObligation(instruction, *source) &&
                (initializationTargetsObligation(instruction, *target) ||
                 ((instruction.kind == MirInstructionKind::Compute ||
                   instruction.kind == MirInstructionKind::CallInput) &&
                  instructionProducesObligation(instruction, *target)))));
          break;
        case MirLifecycleEventKind::Replace: {
          const MirPlace *destination =
              instruction.destination ? body.findPlace(*instruction.destination)
                                      : nullptr;
          boundToInstruction =
              source != nullptr &&
              instruction.kind == MirInstructionKind::Assign &&
              destination != nullptr &&
              destination->type == source->dropType.type &&
              instructionConsumesObligation(instruction, *source) &&
              (target == nullptr || target->place == destination->id);
          break;
        }
        case MirLifecycleEventKind::TransferOut:
          boundToInstruction =
              source != nullptr &&
              ((instruction.kind == MirInstructionKind::Lifecycle &&
                source->kind == MirDropObligationKind::Value &&
                instruction.hirValue == source->value) ||
               (instruction.kind == MirInstructionKind::Lifecycle &&
                source->kind == MirDropObligationKind::ReturnResult &&
                instruction.hirValue == source->value &&
                lastBeforeReturn(block, instruction) &&
                block.terminator.kind == MirTerminatorKind::Return &&
                block.terminator.value &&
                block.terminator.value->kind == MirOperandKind::Value &&
                block.terminator.value->value == returnCarrierValue(*source) &&
                !event.conditional && !event.failureCleanup) ||
               // Normal constructor completion retires each armed rollback
               // subobject by transferring it to the caller through one
               // standalone retirement instruction.
               (instruction.kind == MirInstructionKind::Lifecycle &&
                source->kind == MirDropObligationKind::ConstructionRollback &&
                (body.kind == MirBodyKind::Constructor ||
                 body.kind == MirBodyKind::FieldInitializers)) ||
               (instruction.kind == MirInstructionKind::Lifecycle &&
                source->kind == MirDropObligationKind::ObjectAllocation &&
                instruction.objectAllocation == source->id) ||
               ((instruction.kind == MirInstructionKind::Compute ||
                 instruction.kind == MirInstructionKind::Initialize ||
                 instruction.kind == MirInstructionKind::CallInput ||
                 instruction.kind == MirInstructionKind::Call ||
                 instruction.kind == MirInstructionKind::Construct ||
                 instruction.kind == MirInstructionKind::InitializeBase) &&
                instructionConsumesObligation(instruction, *source)) ||
               // An Assign converting its owning source into a distinct
               // wrapper type transfers the source out of its lifetime.
               (instruction.kind == MirInstructionKind::Assign &&
                instruction.destination &&
                body.findPlace(*instruction.destination) != nullptr &&
                body.findPlace(*instruction.destination)->type !=
                    source->dropType.type &&
                instructionConsumesObligation(instruction, *source)));
          if (boundToInstruction &&
              prematureReturnTransfer(block, instruction, *source)) {
            return failure(body, owner,
                           "return ownership transfers before fallible cleanup "
                           "without an unpublished-result obligation",
                           block.id, instruction.id);
          }
          break;
        case MirLifecycleEventKind::Drop:
          break;
        }
        if (!boundToInstruction) {
          return failure(body, owner,
                         "lifecycle event does not match its instruction "
                         "input, output, or destination",
                         block.id, instruction.id);
        }
        if ((event.kind == MirLifecycleEventKind::Drop) !=
            (instruction.kind == MirInstructionKind::Drop)) {
          return failure(body, owner,
                         "drop lifecycle event does not match its instruction",
                         block.id, instruction.id);
        }
        if (event.kind == MirLifecycleEventKind::Drop) {
          const MirDropObligation &obligation =
              *body.findDropObligation(event.source);
          if (event.failureCleanup != (block.activeFailure != 0) ||
              !instruction.destination ||
              *instruction.destination != obligation.place) {
            return failure(body, owner,
                           "drop lifecycle event names a different place",
                           block.id, instruction.id);
          }
        }
      }
      if (instruction.destination &&
          materializingInstructionKind(instruction.kind)) {
        const MirPlace *destination = body.findPlace(*instruction.destination);
        const bool boundResultSlot =
            destination != nullptr &&
            destination->root == MirPlaceRootKind::Temporary &&
            std::any_of(
                instruction.lifecycle.begin(), instruction.lifecycle.end(),
                [&](const MirLifecycleEvent &event) {
                  if (event.target == 0 ||
                      (event.kind != MirLifecycleEventKind::Initialize &&
                       event.kind != MirLifecycleEventKind::Move &&
                       event.kind != MirLifecycleEventKind::Reparent)) {
                    return false;
                  }
                  const MirDropObligation *obligation =
                      body.findDropObligation(event.target);
                  return obligation != nullptr &&
                         obligation->place == destination->id &&
                         instructionProducesObligation(instruction,
                                                       *obligation);
                });
        if (!boundResultSlot) {
          return failure(body, owner,
                         "materializing instruction has an unbound result slot",
                         block.id, instruction.id);
        }
      }
      instructionOrders.emplace(instruction.id, instructionIndex);
      instructionBlocks.emplace(instruction.id, block.id);
      instructionsById.emplace(instruction.id, &instruction);
      if (instruction.kind == MirInstructionKind::Borrow) {
        const MirLoan &produced = body.loans[*instruction.loan - 1];
        const MirOperand &source = instruction.operands.front();
        if (produced.kind == MirLoanKind::Return &&
            source.kind == MirOperandKind::Loan &&
            body.loans[source.loan - 1].storedDependency !=
                produced.storedDependency) {
          return failure(body, owner,
                         "return publication does not preserve the source "
                         "shell's stored dependency",
                         block.id, instruction.id);
        }
        const bool storedCarrierReturnTransfer = [&] {
          const bool fieldPublication =
              body.kind == MirBodyKind::Constructor &&
              produced.kind == MirLoanKind::Stored &&
              (produced.storedField != 0 || baseCarrierPublication);
          if ((produced.kind != MirLoanKind::Return && !fieldPublication) ||
              produced.entry || !produced.escapes || produced.parent != 0 ||
              source.kind != MirOperandKind::Loan ||
              instruction.hirValue == 0 ||
              instruction.hirValue != produced.producedBy) {
            return false;
          }
          const MirLoan *retained = body.findLoan(source.loan);
          // A returned borrowed-carrier referent of a by-value carrier formal
          // is read through a body-local loan whose stored dependency is the
          // formal's entry; the Return loan keeps that entry dependency.
          if (const MirLoan *entry =
                  retained != nullptr && retained->kind == MirLoanKind::Local &&
                          !retained->entry && !retained->escapes &&
                          retained->parent == 0 && retained->carriers.empty() &&
                          produced.kind == MirLoanKind::Return &&
                          produced.storedDependency != 0 &&
                          retained->storedDependency ==
                              produced.storedDependency &&
                          instruction.info.traits.containsBorrowedState
                      ? body.findLoan(retained->storedDependency)
                      : nullptr;
              entry != nullptr && entry->kind == MirLoanKind::Stored &&
              entry->entry && !entry->designatedFields.empty() &&
              entry->source == produced.source)
            retained = entry;
          // A returned borrowed-carrier referent reached through a reference
          // formal's stored reference is read through that formal's entry
          // Parameter loan, whose stored dependency is the formal's entry
          // group; the Return loan keeps that group.
          else if (const MirLoan *group =
                       retained != nullptr &&
                               retained->kind == MirLoanKind::Parameter &&
                               retained->entry && !retained->escapes &&
                               retained->parent == 0 &&
                               retained->producedBy == 0 &&
                               produced.kind == MirLoanKind::Return &&
                               produced.storedDependency != 0 &&
                               retained->storedDependency ==
                                   produced.storedDependency &&
                               retained->source == produced.source &&
                               instruction.info.traits.containsBorrowedState
                           ? body.findLoan(retained->storedDependency)
                           : nullptr;
                   group != nullptr && group->kind == MirLoanKind::Stored &&
                   group->entry && !group->designatedFields.empty() &&
                   group->source == produced.source) {
            const MirPlace *formal = body.findPlace(retained->source);
            const MirPlace *runtime = body.findPlace(source.place);
            // The address must be read through the formal itself, past one
            // of the stored references its entry group designates.
            if (formal != nullptr &&
                formal->root == MirPlaceRootKind::Binding &&
                formal->projections.empty() &&
                formal->type.kind == SemanticType::Reference &&
                std::find(retained->carriers.begin(), retained->carriers.end(),
                          formal->binding) != retained->carriers.end() &&
                runtime != nullptr &&
                runtime->root == MirPlaceRootKind::Binding &&
                runtime->binding == formal->binding &&
                runtime->symbol == formal->symbol &&
                !runtime->projections.empty() &&
                runtime->projections.back().kind ==
                    MirProjectionKind::Dereference &&
                mir_detail::storedGroupReachesProjections(*group,
                                                          runtime->projections))
              retained = group;
          }
          // A reference read out of one field of a local composed carrier
          // publishes that field's own dependency (designated by the exact
          // field path the runtime place reads), not the carrier's group.
          const auto localFieldSource = [&]() -> std::optional<MirPlaceId> {
            const MirPlace *runtime = body.findPlace(source.place);
            if (retained == nullptr || retained->entry || retained->escapes ||
                !retained->conditions.empty() || runtime == nullptr ||
                runtime->root != MirPlaceRootKind::Binding ||
                std::find(retained->carriers.begin(), retained->carriers.end(),
                          runtime->binding) == retained->carriers.end() ||
                runtime->projections.size() < 2 ||
                runtime->projections.back().kind !=
                    MirProjectionKind::Dereference)
              return std::nullopt;
            std::vector<SymbolId> path;
            for (std::size_t index = 0; index + 1 < runtime->projections.size();
                 ++index) {
              if (runtime->projections[index].kind != MirProjectionKind::Field)
                return std::nullopt;
              path.push_back(runtime->projections[index].field);
            }
            // A compact single-origin carrier names no field: each of its
            // stored references holds that one source.
            if (retained->designatedFields == path ||
                (retained->designatedFields.empty() &&
                 retained->additionalDependencies.empty()))
              return retained->source;
            for (const auto &dependency : retained->additionalDependencies)
              if (dependency.designatedFields == path &&
                  dependency.conditions.empty() && dependency.source != 0)
                return dependency.source;
            return std::nullopt;
          }();
          if (retained == nullptr || retained->kind != MirLoanKind::Stored ||
              (retained->source != produced.source &&
               localFieldSource != produced.source) ||
              (retained->access != produced.access &&
               !(localFieldSource &&
                 produced.access == AccessMode::ReadOnly)) ||
              source.type != instruction.info.type) {
            return false;
          }
          const bool exactStoredCarrierEntry =
              retained->entry && !retained->designatedFields.empty();
          const bool textValue =
              retained->designatedFields.empty() &&
              (source.type.kind == SemanticType::StringView ||
               source.type.kind == SemanticType::CString) &&
              instruction.info.type == source.type;
          const auto *textProducer =
              textValue ? mir_detail::definitionFor(body, source.value)
                        : nullptr;
          const bool directText =
              textProducer && textProducer->loan == retained->id &&
              textProducer->hirValue == retained->producedBy &&
              textProducer->result == source.value &&
              textProducer->info.type == source.type;
          const auto *textCopy =
              textProducer && textProducer->kind == MirInstructionKind::Load &&
                      textProducer->operands.size() == 1 &&
                      textProducer->operands.front().kind ==
                          MirOperandKind::Copy &&
                      textProducer->info.type == source.type
                  ? body.findPlace(textProducer->operands.front().place)
                  : nullptr;
          const bool carriedText =
              textCopy && textCopy->root == MirPlaceRootKind::Binding &&
              textCopy->projections.empty() && textCopy->type == source.type &&
              std::find(retained->carriers.begin(), retained->carriers.end(),
                        textCopy->binding) != retained->carriers.end();
          const bool exactDynamicTextEntry =
              textValue && (retained->entry || directText || carriedText);
          const auto *constructedValue = body.findValue(source.value);
          const auto *constructedBlock =
              constructedValue
                  ? body.findBlock(constructedValue->definitionBlock)
                  : nullptr;
          const bool exactConstructedField =
              fieldPublication && !retained->entry && !retained->escapes &&
              constructedValue && constructedValue->info.type == source.type &&
              constructedBlock &&
              std::any_of(
                  constructedBlock->instructions.begin(),
                  constructedBlock->instructions.end(),
                  [&](const auto &producer) {
                    return producer.id == constructedValue->definition &&
                           ((producer.kind == MirInstructionKind::Construct &&
                             producer.constructorTarget) ||
                            exactPayloadFieldPublication(source, producer)) &&
                           producer.result == source.value &&
                           producer.loan == retained->id &&
                           producer.hirValue == retained->producedBy;
                  });
          const MirPlace *runtime = body.findPlace(source.place);
          const bool valueTransfer =
              source.place == 0 &&
              (((exactStoredCarrierEntry || exactDynamicTextEntry ||
                 exactConstructedField) &&
                source.value != 0) ||
               (!exactStoredCarrierEntry && !textValue &&
                !exactConstructedField && source.value == 0)) &&
              instruction.info.traits.containsBorrowedState;
          const bool referenceTransfer =
              source.place != 0 && source.value == 0 && runtime != nullptr &&
              runtime->type == source.type;
          if (!valueTransfer && !referenceTransfer) {
            return false;
          }
          // Copying a shared carrier produces a distinct result shell. Its
          // external owner is unchanged, while physical reference formals can
          // remain live for scope cleanup. Preserve the original entry until
          // those shells end; flow verification still requires child-first
          // retirement before every value Return and failure exit.
          if (!fieldPublication && valueTransfer &&
              source.type.kind == SemanticType::Class &&
              retained->access == AccessMode::ReadOnly &&
              abstractStoredEntry(body, *retained)) {
            const MirValue *copied = body.findValue(source.value);
            const auto copy = std::find_if(
                block.instructions.begin(), block.instructions.end(),
                [&](const MirInstruction &candidate) {
                  return copied != nullptr &&
                         candidate.id == copied->definition;
                });
            const auto publication = std::find_if(
                block.instructions.begin(), block.instructions.end(),
                [&](const MirInstruction &candidate) {
                  return candidate.id == instruction.id;
                });
            if (copied != nullptr && copied->definitionBlock == block.id &&
                copied->info.type == source.type &&
                copy != block.instructions.end() && copy < publication &&
                copy->kind == MirInstructionKind::Load &&
                copy->result == source.value && copy->info.traits.copyable &&
                copy->operands.size() == 1 &&
                copy->operands.front().kind == MirOperandKind::Copy &&
                copy->operands.front().type == source.type &&
                std::any_of(
                    body.loans.begin(), body.loans.end(),
                    [&](const MirLoan &shell) {
                      return shell.storedDependency == retained->id;
                    }))
              return true;
          }
          const auto current =
              std::find_if(block.instructions.begin(), block.instructions.end(),
                           [&](const MirInstruction &candidate) {
                             return candidate.id == instruction.id;
                           });
          if (current == block.instructions.end() ||
              std::next(current) == block.instructions.end()) {
            return false;
          }
          // A cleanup-bound local carrier, or a cleanup-bound by-value
          // carrier parameter's exact entry, keeps its group until its drop;
          // the field's own external dependency publishes independently.
          if ((localFieldSource ||
               (exactStoredCarrierEntry && referenceTransfer)) &&
              retained->lifecycleBound)
            return true;
          const MirInstruction &retire = *std::next(current);
          return retire.kind == MirInstructionKind::EndBorrow && retire.loan &&
                 *retire.loan == source.loan &&
                 retire.hirValue == instruction.hirValue;
        }();
        // A summarized reference return forwards the runtime address held by
        // its transient call-result chain into the published Return loan (the
        // loan renames only provenance) and retires that chain at this exact
        // instruction boundary.
        const bool callResultReturnTransfer = [&] {
          const bool field = body.kind == MirBodyKind::Constructor &&
                             produced.kind == MirLoanKind::Stored &&
                             produced.storedField != 0;
          if ((!field && produced.kind != MirLoanKind::Return) ||
              produced.entry || !produced.escapes || produced.parent != 0 ||
              source.kind != MirOperandKind::Loan || source.place != 0 ||
              source.value != 0 || instruction.hirValue == 0 ||
              instruction.hirValue != produced.producedBy ||
              source.type != instruction.info.type) {
            return false;
          }
          const MirLoan *retained = body.findLoan(source.loan);
          if (retained == nullptr ||
              retained->kind != MirLoanKind::CallResult || retained->entry ||
              retained->escapes || retained->producedBy == 0 ||
              retained->producedBy != instruction.hirValue ||
              retained->source != produced.source ||
              retained->storedDependency != produced.storedDependency ||
              retained->additionalDependencies !=
                  produced.additionalDependencies ||
              (retained->access != produced.access &&
               retained->access != AccessMode::Mutable)) {
            return false;
          }
          const auto current =
              std::find_if(block.instructions.begin(), block.instructions.end(),
                           [&](const MirInstruction &candidate) {
                             return candidate.id == instruction.id;
                           });
          if (current == block.instructions.end() ||
              std::next(current) == block.instructions.end()) {
            return false;
          }
          // Local reference aliases of the call result name its exact address
          // and end with the body. Escape authority stays with the Return
          // loan's own source and summary checks, as for an unaliased result.
          if (!retained->carriers.empty() &&
              (field || !mir_detail::callResultReferenceAliases(
                            body, *retained, block,
                            static_cast<std::size_t>(
                                current - block.instructions.begin()))))
            return false;
          const MirInstruction &retire = *std::next(current);
          return retire.kind == MirInstructionKind::EndBorrow && retire.loan &&
                 *retire.loan == source.loan &&
                 retire.hirValue == instruction.hirValue;
        }();
        // A selected scalar reference keeps its local activation proof until
        // publication. Returning it transfers the same evaluated address and
        // complete dependency inventory into a fresh escaping capability; it
        // does not reclassify the tag-checked local selection as an entry loan.
        // A payload borrowed through a reference parameter publishes the same
        // way.
        const bool selectedReferenceReturnTransfer = [&] {
          if (body.returnType.kind != SemanticType::Reference ||
              body.returnType.arguments.size() != 1 ||
              source.type != body.returnType.arguments.front() ||
              instruction.info.type != source.type ||
              produced.kind != MirLoanKind::Return || produced.entry ||
              !produced.escapes || produced.parent != 0 ||
              source.kind != MirOperandKind::Loan || source.place != 0 ||
              source.value != 0 || instruction.hirValue == 0 ||
              instruction.hirValue != produced.producedBy)
            return false;
          const MirLoan *retained = body.findLoan(source.loan);
          // Local reference aliases and accessor results retain their
          // caller-owned entry ancestry. Each local selection/borrow keeps
          // its own activation proof until this exact publication boundary.
          std::unordered_set<MirLoanId> seenParents;
          const MirLoan *entry =
              retained == nullptr ? nullptr : body.findLoan(retained->parent);
          MirPlaceId publicationSource =
              retained == nullptr ? 0 : retained->source;
          while (retained != nullptr && !retained->referenceSelection &&
                 entry != nullptr && seenParents.insert(entry->id).second &&
                 (entry->kind == MirLoanKind::Local ||
                  entry->kind == MirLoanKind::CallResult) &&
                 !entry->entry && !entry->escapes) {
            publicationSource = entry->source;
            entry = body.findLoan(entry->parent);
          }
          const MirPlace *formal =
              entry == nullptr ? nullptr : body.findPlace(entry->source);
          const bool parameterChild =
              entry != nullptr && entry->kind == MirLoanKind::Parameter &&
              entry->entry && !entry->escapes && entry->parent == 0 &&
              formal != nullptr && formal->root == MirPlaceRootKind::Binding &&
              formal->projections.empty() &&
              formal->type.kind == SemanticType::Reference &&
              std::find(entry->carriers.begin(), entry->carriers.end(),
                        formal->binding) != entry->carriers.end();
          const bool receiverChild = [&] {
            if (seenParents.empty() || entry != nullptr)
              return false;
            std::unordered_map<HirBindingId, std::vector<MirLoanId>> carriers;
            for (const MirLoan &loan : body.loans)
              for (const HirBindingId carrier : loan.carriers)
                carriers[carrier].push_back(loan.id);
            const MirCanonicalPlace physical = canonicalBorrowOriginPlace(
                body, publicationSource, carriers, true);
            return !physical.ambiguous &&
                   physical.root == MirPlaceRootKind::This;
          }();
          if (retained == nullptr || retained->id == produced.id ||
              retained->kind != MirLoanKind::Local ||
              (!retained->referenceSelection && !parameterChild &&
               !receiverChild) ||
              retained->entry || retained->escapes ||
              retained->producedBy == 0 ||
              retained->producedBy != instruction.hirValue ||
              publicationSource != produced.source ||
              retained->storedDependency != produced.storedDependency ||
              retained->additionalDependencies !=
                  produced.additionalDependencies ||
              retained->designatedFields != produced.designatedFields ||
              retained->conditions != produced.conditions ||
              (retained->access != produced.access &&
               retained->access != AccessMode::Mutable))
            return false;
          const auto current =
              std::find_if(block.instructions.begin(), block.instructions.end(),
                           [&](const MirInstruction &candidate) {
                             return candidate.id == instruction.id;
                           });
          if (current == block.instructions.end() ||
              std::next(current) == block.instructions.end())
            return false;
          const MirInstruction &retire = *std::next(current);
          return retire.kind == MirInstructionKind::EndBorrow && retire.loan &&
                 *retire.loan == retained->id &&
                 retire.hirValue == instruction.hirValue;
        }();
        // A reference parameter's entry loan is seeded at the body entry and
        // has no producing instruction, so it cannot become the escaping
        // Return loan by reclassification: nothing would ever name the address
        // it publishes. A body that returns its read-only reference parameter
        // forwards that entry loan's caller-owned dependency into a fresh
        // parentless Return loan and retires the entry loan at this exact
        // instruction boundary, exactly as the by-value carrier and
        // nested-call transfers above do.
        const bool parameterEntryReturnTransfer =
            mir_detail::referenceParameterReturnPublication(body, block,
                                                            instruction);
        if ((produced.parent == 0 && source.kind == MirOperandKind::Loan &&
             !storedCarrierReturnTransfer && !callResultReturnTransfer &&
             !selectedReferenceReturnTransfer &&
             !parameterEntryReturnTransfer) ||
            (produced.parent != 0 && (source.kind != MirOperandKind::Loan ||
                                      source.loan != produced.parent))) {
          return failure(body, owner,
                         "borrow instruction does not match the loan's parent",
                         block.id, instruction.id);
        }
      }
      if (instruction.result) {
        const MirValue &result = body.values[*instruction.result - 1];
        if (result.definitionBlock != block.id ||
            result.definition != instruction.id ||
            result.info.type != instruction.info.type) {
          return failure(
              body, owner,
              "instruction result does not match its value definition",
              block.id, instruction.id);
        }
        ++definitionCounts[*instruction.result - 1];
      }
      expectedUseCount += static_cast<std::size_t>(instruction.receiver &&
                                                   instruction.receiver->kind ==
                                                       MirOperandKind::Value);
      expectedUseCount += static_cast<std::size_t>(std::count_if(
          instruction.operands.begin(), instruction.operands.end(),
          [](const MirOperand &operand) {
            return operand.kind == MirOperandKind::Value;
          }));
    }

    if (block.terminator.kind == MirTerminatorKind::None) {
      return failure(body, owner, "block has no terminator", block.id);
    }
    const auto validTarget = [&](MirBlockId target) {
      return target > 0 && target <= body.blocks.size();
    };
    const auto validEdge = [&](MirBlockId target,
                               const std::vector<MirOperand> &arguments) {
      if (!validTarget(target)) {
        return false;
      }
      const std::vector<MirBlockParameter> &parameters =
          body.blocks[target - 1].parameters;
      if (arguments.size() != parameters.size()) {
        return false;
      }
      for (std::size_t index = 0; index < arguments.size(); ++index) {
        if ((arguments[index].kind != MirOperandKind::Value &&
             arguments[index].kind != MirOperandKind::Constant) ||
            !validOperand(arguments[index]) ||
            arguments[index].type != parameters[index].type) {
          return false;
        }
      }
      return true;
    };
    if (block.terminator.kind == MirTerminatorKind::Goto &&
        (!validEdge(block.terminator.target,
                    block.terminator.targetArguments) ||
         !block.terminator.elseArguments.empty())) {
      return failure(body, owner, "goto target or value arguments are invalid",
                     block.id);
    }
    if (block.terminator.kind == MirTerminatorKind::Branch &&
        (!validEdge(block.terminator.target,
                    block.terminator.targetArguments) ||
         !validEdge(block.terminator.elseTarget,
                    block.terminator.elseArguments) ||
         !block.terminator.value || !validOperand(*block.terminator.value) ||
         block.terminator.value->type != SemanticType::Bool)) {
      return failure(body, owner,
                     "branch condition, target, or value arguments are invalid",
                     block.id);
    }
    if (block.terminator.kind == MirTerminatorKind::Switch &&
        (!block.terminator.value || !validOperand(*block.terminator.value) ||
         !validEdge(block.terminator.target,
                    block.terminator.targetArguments) ||
         !block.terminator.elseArguments.empty() ||
         std::any_of(block.terminator.switchTargets.begin(),
                     block.terminator.switchTargets.end(),
                     [&](const MirSwitchTarget &target) {
                       return !validEdge(target.target, target.arguments);
                     }))) {
      return failure(body, owner,
                     "switch value, target, or value arguments are invalid",
                     block.id);
    }
    if (block.terminator.kind == MirTerminatorKind::Switch) {
      const SemanticType &switchType = block.terminator.value->type;
      if (!isIntegerType(switchType) && switchType != SemanticType::Char &&
          switchType.kind != SemanticType::Enum) {
        return failure(body, owner,
                       "switch selector is not an integer, char, or enum",
                       block.id);
      }
      for (std::size_t index = 0; index < block.terminator.switchTargets.size();
           ++index) {
        const MirSwitchTarget &target = block.terminator.switchTargets[index];
        const SwitchCaseValue *value = target.value ? &*target.value : nullptr;
        bool validCase =
            value != nullptr && value->type == switchType &&
            !(value->value.negative && value->value.magnitude == 0);
        if (validCase && value->kind == SwitchCaseKind::Integer) {
          const std::optional<CheckedIntegerDomain> domain =
              constantIntegerDomain(value->type);
          validCase = value->enumOwner == 0 && domain &&
                      checkedIntegerFits({.negative = value->value.negative,
                                          .magnitude = value->value.magnitude},
                                         *domain);
        } else if (validCase && value->kind == SwitchCaseKind::Character) {
          validCase = value->type == SemanticType::Char &&
                      value->enumOwner == 0 && !value->value.negative &&
                      value->value.magnitude <=
                          std::numeric_limits<std::uint8_t>::max();
        } else if (validCase && value->kind == SwitchCaseKind::Enumerator) {
          validCase = switchType.kind == SemanticType::Enum &&
                      switchType.enumId != 0 &&
                      value->enumOwner == switchType.enumId;
        } else {
          validCase = false;
        }
        const bool duplicate =
            value != nullptr &&
            std::any_of(block.terminator.switchTargets.begin(),
                        block.terminator.switchTargets.begin() +
                            static_cast<std::ptrdiff_t>(index),
                        [&](const MirSwitchTarget &earlier) {
                          return earlier.value == target.value;
                        });
        if (!validCase || duplicate) {
          return failure(body, owner,
                         "switch case is invalid, noncanonical, or duplicate",
                         block.id);
        }
      }
    }
    const bool edgeTerminator =
        block.terminator.kind == MirTerminatorKind::Goto ||
        block.terminator.kind == MirTerminatorKind::Branch ||
        block.terminator.kind == MirTerminatorKind::Switch ||
        block.terminator.kind == MirTerminatorKind::Invoke;
    if (!edgeTerminator && (!block.terminator.targetArguments.empty() ||
                            !block.terminator.elseArguments.empty())) {
      return failure(body, owner,
                     "terminal control flow retains value arguments", block.id);
    }
    const bool hasFailureTerminatorState =
        block.terminator.invokeInstruction != 0 ||
        block.terminator.failureRecord != 0 ||
        !block.terminator.successLifecycle.empty();
    if (block.terminator.kind != MirTerminatorKind::Invoke &&
        block.terminator.kind != MirTerminatorKind::PropagateFailure &&
        block.terminator.kind != MirTerminatorKind::ContainFailure &&
        block.terminator.kind != MirTerminatorKind::TerminateCleanupFailure &&
        block.terminator.kind != MirTerminatorKind::ContinueFailure &&
        hasFailureTerminatorState) {
      return failure(body, owner,
                     "non-failure terminator retains failure-edge state",
                     block.id);
    }
    if (block.terminator.kind == MirTerminatorKind::Suspend) {
      // An await suspends only on its await_suspend call's report: the one
      // predecessor branches on that call's result to this otherwise empty
      // block or straight to the resume block. A suspension is never part of
      // failure cleanup.
      const MirTerminator &suspend = block.terminator;
      const MirBlock *resume = body.findBlock(suspend.target);
      const MirBlock *predecessor = nullptr;
      std::size_t predecessors = 0;
      for (const MirBlock &candidate : body.blocks)
        for (const MirBlockId successor : successors(candidate.terminator))
          if (successor == block.id) {
            predecessor = &candidate;
            ++predecessors;
          }
      // The report may come from an invocation that ended an earlier block.
      const MirInstruction *reported = nullptr;
      if (predecessor != nullptr &&
          predecessor->terminator.kind == MirTerminatorKind::Branch &&
          predecessor->terminator.value &&
          predecessor->terminator.value->kind == MirOperandKind::Value)
        if (const MirValue *condition =
                body.findValue(predecessor->terminator.value->value))
          if (const MirBlock *defining =
                  body.findBlock(condition->definitionBlock))
            for (const MirInstruction &instruction : defining->instructions)
              if (!instruction.tombstone &&
                  instruction.id == condition->definition &&
                  instruction.result == condition->id)
                reported = &instruction;
      if (!body.async || body.asyncResume || block.activeFailure != 0 ||
          block.failureParameter != 0 || !block.instructions.empty() ||
          !block.parameters.empty() || suspend.hirValue == 0 || suspend.value ||
          suspend.elseTarget != 0 || !suspend.switchTargets.empty() ||
          resume == nullptr || resume->id == block.id ||
          !resume->parameters.empty() || resume->activeFailure != 0 ||
          resume->failureParameter != 0 || predecessors != 1 ||
          predecessor->activeFailure != 0 ||
          predecessor->terminator.kind != MirTerminatorKind::Branch ||
          predecessor->terminator.hirValue != suspend.hirValue ||
          predecessor->terminator.target != block.id ||
          predecessor->terminator.elseTarget != resume->id ||
          reported == nullptr || reported->kind != MirInstructionKind::Call ||
          !reported->functionTarget ||
          reported->info.type != SemanticType::Bool) {
        return failure(body, owner,
                       "async suspension is outside an async body or does not "
                       "follow its await_suspend report",
                       block.id);
      }
    }
    if (block.terminator.kind == MirTerminatorKind::ResumeDispatch) {
      // The resume entry: its one instruction loads the state, and state 0
      // continues to `target`, the original entry. The other states' edges
      // live only in the function's frame table, so every proof follows the
      // virtual CFG on which state k continues its suspension's path.
      const MirTerminator &dispatch = block.terminator;
      const MirInstruction *load = block.instructions.size() == 1
                                       ? &block.instructions.front()
                                       : nullptr;
      const MirBlock *initial = body.findBlock(dispatch.target);
      if (!body.async || !body.asyncResume || block.id != body.entry ||
          block.activeFailure != 0 || block.failureParameter != 0 ||
          !block.parameters.empty() || load == nullptr ||
          load->kind != MirInstructionKind::AsyncLoadState || !load->result ||
          !dispatch.value || dispatch.value->kind != MirOperandKind::Value ||
          dispatch.value->value != *load->result ||
          dispatch.value->type != SemanticType::UInt32 ||
          dispatch.hirValue != 0 || dispatch.hirStatement != 0 ||
          dispatch.returnLoan || dispatch.elseTarget != 0 ||
          !dispatch.switchTargets.empty() || initial == nullptr ||
          initial->id == block.id || !initial->parameters.empty() ||
          initial->activeFailure != 0 || initial->failureParameter != 0)
        return failure(body, owner,
                       "async resume dispatch is not the entry's state load "
                       "and initial edge",
                       block.id);
    }
    if (block.terminator.kind == MirTerminatorKind::SuspendReturn) {
      // A lowered suspension stores the next state and returns; the virtual
      // edge continues at the resume block, as Suspend did before lowering.
      const MirTerminator &suspend = block.terminator;
      const MirBlock *resume = body.findBlock(suspend.target);
      if (!body.async || !body.asyncResume || block.activeFailure != 0 ||
          block.failureParameter != 0 || !block.parameters.empty() ||
          block.instructions.size() != 1 ||
          block.instructions.front().kind !=
              MirInstructionKind::AsyncStoreState ||
          suspend.hirValue == 0 || suspend.hirStatement != 0 || suspend.value ||
          suspend.returnLoan || suspend.elseTarget != 0 ||
          !suspend.switchTargets.empty() || resume == nullptr ||
          resume->id == block.id || !resume->parameters.empty() ||
          resume->activeFailure != 0 || resume->failureParameter != 0)
        return failure(body, owner,
                       "async suspension return does not store its state or "
                       "name its resume block",
                       block.id);
    }
    if (body.asyncResume &&
        (block.terminator.kind == MirTerminatorKind::Return) !=
            (!block.instructions.empty() &&
             block.instructions.back().kind ==
                 MirInstructionKind::AsyncComplete))
      return failure(body, owner,
                     "async resume body completes the frame other than "
                     "immediately before a return",
                     block.id);
    if (block.terminator.kind == MirTerminatorKind::Invoke) {
      const MirFailureRecord *record =
          body.findFailureRecord(block.terminator.failureRecord);
      const auto invocation =
          instructionsById.find(block.terminator.invokeInstruction);
      const MirFailureRecordId expectedFailureActive =
          block.activeFailure == 0 ? block.terminator.failureRecord
                                   : block.activeFailure;
      if (!validEdge(block.terminator.target,
                     block.terminator.targetArguments) ||
          !validEdge(block.terminator.elseTarget,
                     block.terminator.elseArguments) ||
          block.terminator.target == block.terminator.elseTarget ||
          block.terminator.value || block.terminator.returnLoan ||
          !block.terminator.switchTargets.empty() || record == nullptr ||
          record->kind != MirFailureRecordKind::Producer ||
          record->producerBlock != block.id ||
          record->producerInstruction != block.terminator.invokeInstruction ||
          record->parameterBlock != block.terminator.elseTarget ||
          body.blocks[block.terminator.target - 1].failureParameter != 0 ||
          body.blocks[block.terminator.target - 1].activeFailure !=
              block.activeFailure ||
          body.blocks[block.terminator.elseTarget - 1].failureParameter !=
              block.terminator.failureRecord ||
          body.blocks[block.terminator.elseTarget - 1].activeFailure !=
              expectedFailureActive ||
          block.terminator.failureRecord == block.activeFailure ||
          invocation == instructionsById.end() ||
          instructionBlocks.at(block.terminator.invokeInstruction) !=
              block.id ||
          block.instructions.empty() ||
          block.instructions.back().id != block.terminator.invokeInstruction ||
          !supportsMirFailureControlFlow(body.kind) ||
          !requiresMirFailureControlFlow(*invocation->second)) {
        return failure(body, owner,
                       "invoke terminator does not match its exact operation, "
                       "record, or successors",
                       block.id);
      }
      const std::optional<MirDropObligationId> successResultDrop =
          invocation->second->successResultDrop;
      const bool exactSuccessLifecycle =
          successResultDrop
              ? block.terminator.successLifecycle.size() == 1 &&
                    block.terminator.successLifecycle.front().kind ==
                        MirLifecycleEventKind::Initialize &&
                    block.terminator.successLifecycle.front().source == 0 &&
                    block.terminator.successLifecycle.front().target ==
                        *successResultDrop &&
                    !block.terminator.successLifecycle.front().conditional &&
                    !block.terminator.successLifecycle.front().failureCleanup
              : block.terminator.successLifecycle.empty();
      const MirDropObligation *successResult =
          successResultDrop ? body.findDropObligation(*successResultDrop)
                            : nullptr;
      const std::optional<MirPlaceId> successResultDestination =
          invocation->second->successResultDestination;
      bool exactSuccessDestination = !successResultDestination;
      if (successResultDestination && invocation->second->result) {
        const MirPlace *destination = body.findPlace(*successResultDestination);
        const MirInstruction *initialize = nullptr;
        std::size_t executableUses = 0;
        for (const MirValueUse &use :
             body.usesOf(*invocation->second->result)) {
          if (use.kind != MirValueUseKind::InstructionOperand) {
            ++executableUses;
            continue;
          }
          ++executableUses;
          const MirBlock *consumerBlock = body.findBlock(use.block);
          const auto consumer =
              consumerBlock == nullptr
                  ? std::vector<MirInstruction>::const_iterator{}
                  : std::find_if(consumerBlock->instructions.begin(),
                                 consumerBlock->instructions.end(),
                                 [&](const MirInstruction &candidate) {
                                   return candidate.id == use.instruction;
                                 });
          const MirInstruction *consumerInstruction =
              consumerBlock == nullptr ||
                      consumer == consumerBlock->instructions.end()
                  ? nullptr
                  : &*consumer;
          if (consumerInstruction != nullptr && use.operandIndex == 0 &&
              use.block == block.terminator.target &&
              consumerInstruction->kind == MirInstructionKind::Initialize &&
              consumerInstruction->destination == successResultDestination &&
              consumerInstruction->operands.size() == 1 &&
              consumerInstruction->operands.front().kind ==
                  MirOperandKind::Value &&
              consumerInstruction->operands.front().value ==
                  *invocation->second->result) {
            initialize = consumerInstruction;
          }
        }
        const MirDropObligation *destinationDrop = nullptr;
        bool duplicateDestinationDrop = false;
        for (const MirDropObligation &candidate : body.dropObligations) {
          if (candidate.kind == MirDropObligationKind::Binding &&
              candidate.place == *successResultDestination) {
            if (destinationDrop != nullptr) {
              duplicateDestinationDrop = true;
              break;
            }
            destinationDrop = &candidate;
          }
        }
        const bool exactDestinationLifecycle =
            !duplicateDestinationDrop &&
            (destinationDrop == nullptr
                 ? initialize != nullptr && initialize->lifecycle.empty()
                 : initialize != nullptr && initialize->lifecycle.size() == 1 &&
                       initialize->lifecycle.front().kind ==
                           MirLifecycleEventKind::Initialize &&
                       initialize->lifecycle.front().source == 0 &&
                       initialize->lifecycle.front().target ==
                           destinationDrop->id &&
                       !initialize->lifecycle.front().conditional &&
                       !initialize->lifecycle.front().failureCleanup);
        exactSuccessDestination =
            destination != nullptr &&
            destination->root == MirPlaceRootKind::Binding &&
            destination->projections.empty() &&
            destination->type == invocation->second->info.type &&
            executableUses == 1 && initialize != nullptr &&
            exactDestinationLifecycle;
      }
      if (!exactSuccessLifecycle || !exactSuccessDestination ||
          (successResultDrop &&
           (successResult == nullptr ||
            (successResult->kind != MirDropObligationKind::Value &&
             successResult->kind != MirDropObligationKind::ObjectAllocation &&
             !(successResult->kind ==
                   MirDropObligationKind::ConstructionRollback &&
               invocation->second->kind ==
                   MirInstructionKind::InitializeBase)) ||
            !instructionProducesObligation(*invocation->second,
                                           *successResult)))) {
        return failure(body, owner,
                       "invoke success edge does not initialize its exact "
                       "owning result or direct destination",
                       block.id, block.terminator.invokeInstruction);
      }
      if (invocation->second->result &&
          std::any_of(body.usesOf(*invocation->second->result).begin(),
                      body.usesOf(*invocation->second->result).end(),
                      [&](const MirValueUse &use) {
                        return use.block == block.terminator.elseTarget;
                      })) {
        return failure(body, owner,
                       "invoke result is used on its failure successor",
                       block.id, block.terminator.invokeInstruction);
      }
      ++failureInvokeCounts[block.terminator.failureRecord - 1];
      ++invokedInstructions[block.terminator.invokeInstruction];
    }
    const bool emptyFailureEndpointPayload =
        block.terminator.invokeInstruction == 0 && !block.terminator.value &&
        !block.terminator.returnLoan && block.terminator.target == 0 &&
        block.terminator.elseTarget == 0 &&
        block.terminator.switchTargets.empty() &&
        block.terminator.successLifecycle.empty();
    if (block.terminator.kind == MirTerminatorKind::PropagateFailure) {
      const MirFailureRecord *record =
          body.findFailureRecord(block.terminator.failureRecord);
      if (record == nullptr || block.activeFailure == 0 ||
          block.activeFailure != block.terminator.failureRecord ||
          body.kind == MirBodyKind::HostedStartup || body.asyncResume ||
          !emptyFailureEndpointPayload) {
        return failure(body, owner,
                       "failure propagation does not preserve its exact "
                       "fixed record",
                       block.id);
      }
      ++failureEndpointCounts[block.terminator.failureRecord - 1];
    }
    if (block.terminator.kind == MirTerminatorKind::ContainFailure) {
      const MirFailureRecord *record =
          body.findFailureRecord(block.terminator.failureRecord);
      // A task's defined failure ends the process after its frame's
      // cleanup (async slice 1): nothing awaits the failure itself.
      if (record == nullptr ||
          (body.kind != MirBodyKind::HostedStartup && !body.asyncResume) ||
          block.activeFailure == 0 ||
          block.activeFailure != block.terminator.failureRecord ||
          !emptyFailureEndpointPayload) {
        return failure(body, owner,
                       "hosted containment does not consume its exact active "
                       "failure",
                       block.id);
      }
      ++failureEndpointCounts[block.terminator.failureRecord - 1];
    }
    if (block.terminator.kind == MirTerminatorKind::TerminateCleanupFailure) {
      const MirFailureRecord *secondary =
          body.findFailureRecord(block.terminator.failureRecord);
      const MirBlock *producer = secondary == nullptr
                                     ? nullptr
                                     : body.findBlock(secondary->producerBlock);
      if (secondary == nullptr ||
          secondary->kind != MirFailureRecordKind::Producer ||
          block.activeFailure == 0 || block.failureParameter == 0 ||
          block.failureParameter != block.terminator.failureRecord ||
          block.activeFailure == block.terminator.failureRecord ||
          producer == nullptr ||
          producer->activeFailure != block.activeFailure ||
          !emptyFailureEndpointPayload) {
        return failure(body, owner,
                       "cleanup-failure termination does not preserve its "
                       "primary and first secondary records",
                       block.id);
      }
      ++failureEndpointCounts[block.terminator.failureRecord - 1];
    }
    if (block.terminator.kind == MirTerminatorKind::ContinueFailure) {
      // The source is primary cleanup of any record: a producer's private
      // cleanup prefix or an earlier shared suffix. Its own record's chain
      // ends here; the continuation carries that failure on unchanged. A
      // secondary cleanup failure never continues: it terminates at once.
      const MirFailureRecord *continuation =
          body.findFailureRecord(block.terminator.failureRecord);
      const MirBlock *entry =
          continuation == nullptr
              ? nullptr
              : body.findBlock(continuation->parameterBlock);
      if (continuation == nullptr ||
          continuation->kind != MirFailureRecordKind::Continuation ||
          body.kind == MirBodyKind::HostedStartup || block.activeFailure == 0 ||
          (block.failureParameter != 0 &&
           block.failureParameter != block.activeFailure) ||
          block.activeFailure == continuation->id || entry == nullptr ||
          entry->id != block.terminator.target ||
          entry->failureParameter != continuation->id ||
          entry->activeFailure != continuation->id ||
          block.terminator.invokeInstruction != 0 || block.terminator.value ||
          block.terminator.returnLoan || block.terminator.elseTarget != 0 ||
          !block.terminator.targetArguments.empty() ||
          !block.terminator.elseArguments.empty() ||
          !block.terminator.switchTargets.empty() ||
          !block.terminator.successLifecycle.empty()) {
        return failure(body, owner,
                       "failure continuation does not enter its exact shared "
                       "cleanup from primary cleanup",
                       block.id);
      }
      ++failureEndpointCounts[block.activeFailure - 1];
    }
    if ((block.terminator.returnLoan &&
         block.terminator.kind != MirTerminatorKind::Return) ||
        (block.terminator.returnLoan &&
         !validLoan(*block.terminator.returnLoan))) {
      return failure(body, owner, "return dependency loan is invalid",
                     block.id);
    }
    if (block.terminator.kind == MirTerminatorKind::Return) {
      if (body.returnType == SemanticType::Void &&
          (block.terminator.value || block.terminator.returnLoan)) {
        return failure(body, owner, "void return carries a runtime result",
                       block.id);
      }
      if (block.terminator.value && !validOperand(*block.terminator.value)) {
        return failure(body, owner, "return operand is invalid", block.id);
      }
      if (block.terminator.value &&
          mir_detail::scalarReturnConversion(body, *block.terminator.value) ==
              mir_detail::MirScalarReturnConversion::Invalid) {
        return failure(body, owner,
                       "scalar return lacks its permitted value conversion",
                       block.id);
      }
      if (block.terminator.returnLoan) {
        const MirLoan &loan = *body.findLoan(*block.terminator.returnLoan);
        if (loan.kind != MirLoanKind::Return || !loan.escapes) {
          return failure(body, owner,
                         "return dependency loan is not marked as escaping",
                         block.id);
        }
      }
    }
    expectedUseCount += static_cast<std::size_t>(block.terminator.value &&
                                                 block.terminator.value->kind ==
                                                     MirOperandKind::Value);
    const auto countEdgeUses = [](const std::vector<MirOperand> &arguments) {
      return static_cast<std::size_t>(std::count_if(
          arguments.begin(), arguments.end(), [](const MirOperand &operand) {
            return operand.kind == MirOperandKind::Value;
          }));
    };
    expectedUseCount += countEdgeUses(block.terminator.targetArguments);
    expectedUseCount += countEdgeUses(block.terminator.elseArguments);
    for (const MirSwitchTarget &target : block.terminator.switchTargets) {
      expectedUseCount += countEdgeUses(target.arguments);
    }
  }
  std::vector<std::size_t> failurePredecessorCounts(body.failureRecords.size(),
                                                    0);
  for (const MirBlock &block : body.blocks) {
    for (const MirBlockId successor : successors(block.terminator)) {
      const MirBlock &target = body.blocks[successor - 1];
      const MirFailureRecordId parameter = target.failureParameter;
      const bool invokeFailure =
          block.terminator.kind == MirTerminatorKind::Invoke &&
          block.terminator.elseTarget == successor;
      const bool continuationEdge =
          block.terminator.kind == MirTerminatorKind::ContinueFailure;
      const MirFailureRecordId expectedActive =
          invokeFailure
              ? (block.activeFailure == 0 ? block.terminator.failureRecord
                                          : block.activeFailure)
          : continuationEdge ? block.terminator.failureRecord
                             : block.activeFailure;
      if (target.activeFailure != expectedActive ||
          (!invokeFailure && !continuationEdge && parameter != 0)) {
        return failure(body, owner,
                       "control-flow edge does not preserve exact active "
                       "failure state",
                       successor);
      }
      if (parameter == 0) {
        continue;
      }
      const bool exactFailureEdge = (invokeFailure || continuationEdge) &&
                                    block.terminator.failureRecord == parameter;
      if (!exactFailureEdge) {
        return failure(body, owner,
                       "failure-record parameter has a non-failure "
                       "predecessor",
                       successor);
      }
      ++failurePredecessorCounts[parameter - 1];
    }
  }
  std::unordered_map<MirFailureRecordId, std::vector<const MirBlock *>>
      blocksByActiveFailure;
  for (const MirBlock &candidate : body.blocks) {
    blocksByActiveFailure[candidate.activeFailure].push_back(&candidate);
  }
  static const std::vector<const MirBlock *> noBlocks;
  // Each record's own chain ends at its endpoint or enters one shared
  // continuation. Its first and last failure drops let reverse construction
  // order be checked across those edges without walking a shared suffix
  // once per record that enters it.
  constexpr std::size_t noChainDrop = std::numeric_limits<std::size_t>::max();
  std::vector<std::size_t> firstChainDrop(body.failureRecords.size(),
                                          noChainDrop);
  std::vector<std::size_t> lastChainDrop(body.failureRecords.size(),
                                         noChainDrop);
  std::vector<MirFailureRecordId> continuesInto(body.failureRecords.size(), 0);
  for (const MirFailureRecord &record : body.failureRecords) {
    const MirBlock *parameter = body.findBlock(record.parameterBlock);
    if (parameter == nullptr) {
      continue;
    }
    if (parameter->activeFailure != record.id) {
      if (parameter->failureParameter != record.id ||
          !parameter->instructions.empty() ||
          parameter->terminator.kind !=
              MirTerminatorKind::TerminateCleanupFailure ||
          parameter->terminator.failureRecord != record.id) {
        return failure(body, owner,
                       "cleanup secondary does not terminate immediately",
                       parameter->id);
      }
      continue;
    }

    const MirTerminatorKind expectedEndpoint =
        body.kind == MirBodyKind::HostedStartup || body.asyncResume
            ? MirTerminatorKind::ContainFailure
            : MirTerminatorKind::PropagateFailure;
    const MirBlock *cursor = parameter;
    std::unordered_set<MirBlockId> primaryChain;
    std::size_t previousConstructionOrder =
        std::numeric_limits<std::size_t>::max();
    while (true) {
      if (cursor == nullptr || cursor->activeFailure != record.id ||
          !primaryChain.insert(cursor->id).second ||
          (cursor->failureParameter != 0 &&
           cursor->failureParameter != record.id)) {
        return failure(body, owner,
                       "primary failure cleanup is cyclic or changes its "
                       "active record",
                       cursor == nullptr ? 0 : cursor->id);
      }
      for (const MirInstruction &instruction : cursor->instructions) {
        if (instruction.kind != MirInstructionKind::Drop ||
            instruction.lifecycle.size() != 1 ||
            !instruction.lifecycle.front().failureCleanup) {
          continue;
        }
        const MirDropObligation *obligation =
            body.findDropObligation(instruction.lifecycle.front().source);
        if (obligation == nullptr ||
            obligation->constructionOrder >= previousConstructionOrder) {
          return failure(body, owner,
                         "primary failure cleanup is not globally in reverse "
                         "construction order",
                         cursor->id, instruction.id);
        }
        previousConstructionOrder = obligation->constructionOrder;
        if (firstChainDrop[record.id - 1] == noChainDrop) {
          firstChainDrop[record.id - 1] = obligation->constructionOrder;
        }
        lastChainDrop[record.id - 1] = obligation->constructionOrder;
      }

      if (cursor->terminator.kind == expectedEndpoint) {
        if (cursor->terminator.failureRecord != record.id) {
          return failure(body, owner,
                         "primary failure cleanup reaches the wrong terminal "
                         "record",
                         cursor->id);
        }
        break;
      }
      if (cursor->terminator.kind == MirTerminatorKind::ContinueFailure) {
        continuesInto[record.id - 1] = cursor->terminator.failureRecord;
        break;
      }
      if (cursor->terminator.kind == MirTerminatorKind::Goto) {
        cursor = body.findBlock(cursor->terminator.target);
        continue;
      }
      if (cursor->terminator.kind == MirTerminatorKind::Invoke) {
        const MirBlock *normal = body.findBlock(cursor->terminator.target);
        const MirBlock *secondary =
            body.findBlock(cursor->terminator.elseTarget);
        if (secondary == nullptr || secondary->activeFailure != record.id ||
            secondary->failureParameter != cursor->terminator.failureRecord ||
            secondary->failureParameter == record.id ||
            !secondary->instructions.empty() ||
            secondary->terminator.kind !=
                MirTerminatorKind::TerminateCleanupFailure ||
            secondary->terminator.failureRecord !=
                secondary->failureParameter) {
          return failure(body, owner,
                         "fallible failure cleanup does not route its first "
                         "secondary directly to emergency termination",
                         cursor->id, cursor->terminator.invokeInstruction);
        }
        cursor = normal;
        continue;
      }
      return failure(body, owner,
                     "primary failure cleanup bypasses its exact terminal "
                     "endpoint",
                     cursor->id);
    }

    const auto active = blocksByActiveFailure.find(record.id);
    for (const MirBlock *candidate :
         active == blocksByActiveFailure.end() ? noBlocks : active->second) {
      const bool primaryState = candidate->failureParameter == 0 ||
                                candidate->failureParameter == record.id;
      if (primaryState && !primaryChain.contains(candidate->id)) {
        return failure(body, owner,
                       "active primary failure block is disconnected from "
                       "its parameter-to-endpoint chain",
                       candidate->id);
      }
    }
  }
  // A complete cleanup path may cross several continuations; drops along it
  // stay in strictly reverse construction order. Continuations must form an
  // acyclic graph, so each one's first drop ahead is memoized once.
  std::vector<std::size_t> firstDropAhead(body.failureRecords.size(),
                                          noChainDrop);
  std::vector<std::uint8_t> aheadState(body.failureRecords.size(), 0);
  for (const MirFailureRecord &record : body.failureRecords) {
    std::vector<MirFailureRecordId> path;
    MirFailureRecordId cursor = record.id;
    while (cursor != 0 && aheadState[cursor - 1] != 2) {
      if (aheadState[cursor - 1] == 1) {
        return failure(body, owner,
                       "shared failure-cleanup continuations form a cycle",
                       body.failureRecords[cursor - 1].parameterBlock);
      }
      aheadState[cursor - 1] = 1;
      path.push_back(cursor);
      cursor = continuesInto[cursor - 1];
    }
    std::size_t ahead = cursor == 0 ? noChainDrop : firstDropAhead[cursor - 1];
    for (auto id = path.rbegin(); id != path.rend(); ++id) {
      if (firstChainDrop[*id - 1] != noChainDrop) {
        ahead = firstChainDrop[*id - 1];
      }
      firstDropAhead[*id - 1] = ahead;
      aheadState[*id - 1] = 2;
    }
  }
  for (const MirFailureRecord &record : body.failureRecords) {
    const MirFailureRecordId next = continuesInto[record.id - 1];
    if (next != 0 && lastChainDrop[record.id - 1] != noChainDrop &&
        firstDropAhead[next - 1] != noChainDrop &&
        lastChainDrop[record.id - 1] <= firstDropAhead[next - 1]) {
      return failure(body, owner,
                     "shared failure-cleanup continuation is not in reverse "
                     "construction order after its predecessor",
                     record.parameterBlock);
    }
  }
  for (std::size_t index = 0; index < body.failureRecords.size(); ++index) {
    // A producer has exactly one Invoke and predecessor. A shared
    // continuation has no Invoke and is entered only by its continuation
    // edges, at least one. Each has one parameter block and one endpoint:
    // its propagation or the continuation edge that ends its own chain.
    const bool continuation =
        body.failureRecords[index].kind == MirFailureRecordKind::Continuation;
    if (failureParameterCounts[index] != 1 ||
        failureEndpointCounts[index] != 1 ||
        (continuation ? failureInvokeCounts[index] != 0 ||
                            failurePredecessorCounts[index] == 0
                      : failureInvokeCounts[index] != 1 ||
                            failurePredecessorCounts[index] != 1)) {
      return failure(body, owner,
                     "failure record must have one invoke, predecessor, "
                     "parameter, and terminal endpoint, or as a shared "
                     "continuation one parameter, continuation entries and "
                     "one endpoint");
    }
  }
  if (std::any_of(primaryFullExpressionMarkers.begin(),
                  primaryFullExpressionMarkers.end(),
                  [](std::size_t count) { return count != 1; }) ||
      std::any_of(fullExpressionMarkers.begin(), fullExpressionMarkers.end(),
                  [](std::size_t count) { return count == 0; })) {
    return failure(body, owner,
                   "full-expression must have exactly one primary boundary "
                   "marker");
  }
  if (std::any_of(cleanupBoundaryMarkers.begin(), cleanupBoundaryMarkers.end(),
                  [](std::size_t count) { return count != 1; })) {
    return failure(body, owner,
                   "cleanup sequence must have exactly one boundary marker");
  }
  const MirBlockPredecessors predecessors = blockPredecessors(body);
  std::unordered_map<MirInstructionId, std::size_t> bindingDropCoverage;
  const auto temporaryDependencyEnd = [&](const MirInstruction &instruction) {
    if (instruction.kind != MirInstructionKind::EndBorrow || !instruction.loan)
      return false;
    return std::any_of(
        body.dropObligations.begin(), body.dropObligations.end(),
        [&](const MirDropObligation &drop) {
          const auto *place = body.findPlace(drop.place);
          const auto carrier =
              place == nullptr
                  ? MirTemporaryCarrierDependency{}
                  : findMirTemporaryCarrierDependency(body, *place);
          return carrier && mirLoanRetainsDependency(body, carrier.loan->id,
                                                     *instruction.loan);
        });
  };
  const auto precedingDropSequence = [&](const MirBlock &markerBlock,
                                         std::size_t markerIndex,
                                         std::size_t dropCount)
      -> std::optional<std::vector<const MirInstruction *>> {
    std::vector<const MirInstruction *> reversed;
    reversed.reserve(dropCount);
    const MirBlock *cursor = &markerBlock;
    std::size_t cursorIndex = markerIndex;
    std::unordered_set<MirBlockId> visited;
    while (reversed.size() < dropCount) {
      if (!visited.insert(cursor->id).second) {
        return std::nullopt;
      }
      while (cursorIndex != 0 && reversed.size() < dropCount) {
        const MirInstruction &candidate = cursor->instructions[cursorIndex - 1];
        if (candidate.kind == MirInstructionKind::EndBorrow) {
          const MirLoan *loan = body.findLoan(candidate.loan.value_or(0));
          // This boundary describes the exact runtime drop order. Borrow
          // endpoints have no runtime action and may separate lexical scopes
          // within one failure drain, including retained shared value groups.
          // Loan flow independently verifies activity, child-before-parent
          // order, and that no owner is dropped while still borrowed.
          if (loan != nullptr) {
            --cursorIndex;
            continue;
          }
        }
        if (candidate.kind != MirInstructionKind::Drop) {
          break;
        }
        reversed.push_back(&candidate);
        --cursorIndex;
      }
      if (reversed.size() == dropCount) {
        break;
      }
      if (cursorIndex != 0) {
        return std::nullopt;
      }
      const MirBlock *predecessor =
          soleInvokePredecessor(predecessors, *cursor);
      if (predecessor == nullptr) {
        return std::nullopt;
      }
      cursor = predecessor;
      cursorIndex = cursor->instructions.size();
    }
    std::reverse(reversed.begin(), reversed.end());
    return reversed;
  };
  for (const MirBlock &block : body.blocks) {
    for (std::size_t markerIndex = 0; markerIndex < block.instructions.size();
         ++markerIndex) {
      const MirInstruction &marker = block.instructions[markerIndex];
      if (marker.cleanupBoundaryEnd == 0) {
        continue;
      }
      const MirCleanupBoundary &boundary =
          body.cleanupBoundaries[marker.cleanupBoundaryEnd - 1];
      const auto drops = precedingDropSequence(block, markerIndex,
                                               boundary.obligations.size());
      if (!drops || drops->size() != boundary.obligations.size()) {
        return failure(body, owner,
                       "cleanup sequence is not connected to its exact "
                       "boundary marker",
                       block.id, marker.id);
      }
      for (std::size_t dropIndex = 0; dropIndex < boundary.obligations.size();
           ++dropIndex) {
        const MirInstruction &drop = *(*drops)[dropIndex];
        if (drop.lifecycle.size() != 1 ||
            drop.lifecycle.front().kind != MirLifecycleEventKind::Drop ||
            drop.lifecycle.front().source != boundary.obligations[dropIndex] ||
            drop.lifecycle.front().failureCleanup !=
                (boundary.kind == MirCleanupBoundaryKind::Failure)) {
          return failure(body, owner,
                         "cleanup sequence is not the exact reverse "
                         "construction order",
                         block.id, drop.id);
        }
        ++bindingDropCoverage[drop.id];
      }
    }
  }
  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.kind != MirInstructionKind::Drop ||
          instruction.lifecycle.size() != 1) {
        continue;
      }
      const MirDropObligation *obligation =
          body.findDropObligation(instruction.lifecycle.front().source);
      const bool failureCleanup = instruction.lifecycle.front().failureCleanup;
      const bool requiresBoundary =
          failureCleanup ||
          (obligation != nullptr &&
           obligation->kind == MirDropObligationKind::Binding);
      if (requiresBoundary && bindingDropCoverage[instruction.id] != 1) {
        return failure(body, owner,
                       failureCleanup
                           ? "failure drop is not covered by exactly one "
                             "failure cleanup boundary"
                           : "binding drop is not covered by exactly one "
                             "lexical cleanup boundary",
                       block.id, instruction.id);
      }
    }
  }

  if (std::any_of(definitionCounts.begin(), definitionCounts.end(),
                  [](std::size_t count) { return count != 1; })) {
    return failure(body, owner,
                   "every value must have exactly one instruction or block "
                   "parameter definition");
  }

  const std::vector<bool> expectedReachability = reachableBlocks(body);
  for (std::size_t index = 0; index < body.blocks.size(); ++index) {
    if (body.blocks[index].reachable != expectedReachability[index]) {
      return failure(body, owner, "block reachability index is stale",
                     body.blocks[index].id);
    }
  }
  for (const MirBlock &block : body.blocks) {
    const MirTerminatorProvenance &provenance = block.terminator.provenance;
    if (provenance.kind == MirTerminatorProvenanceKind::None) {
      if (provenance.foldSourceValue != 0) {
        return failure(body, owner,
                       "terminator without rewrite provenance carries a fold "
                       "source",
                       block.id);
      }
      continue;
    }
    if (provenance.kind != MirTerminatorProvenanceKind::BranchFold ||
        block.terminator.kind != MirTerminatorKind::Goto ||
        block.terminator.target == 0 || provenance.foldSourceValue == 0) {
      return failure(body, owner,
                     "terminator rewrite provenance is outside the "
                     "branch-fold contract",
                     block.id);
    }
    const MirValue *condition = body.findValue(provenance.foldSourceValue);
    bool literalCondition = false;
    if (condition != nullptr) {
      for (const MirBlock &candidate : body.blocks) {
        for (const MirInstruction &instruction : candidate.instructions) {
          if (instruction.result &&
              *instruction.result == provenance.foldSourceValue &&
              instruction.kind == MirInstructionKind::Compute &&
              instruction.operation == MirOperation::Literal &&
              instruction.literal &&
              std::holds_alternative<bool>(*instruction.literal)) {
            literalCondition = true;
          }
        }
      }
    }
    if (!literalCondition) {
      return failure(body, owner,
                     "branch fold does not retain its dominating literal "
                     "condition",
                     block.id);
    }
  }

  std::size_t indexedUseCount = 0;
  for (const std::vector<MirValueUse> &uses : body.valueUses) {
    for (const MirValueUse &use : uses) {
      const MirBlock *block = body.findBlock(use.block);
      const MirPlace *place = body.findPlace(use.place);
      const MirInstruction *instruction = nullptr;
      if (block != nullptr && use.instruction != 0) {
        const auto found =
            std::find_if(block->instructions.begin(), block->instructions.end(),
                         [&](const MirInstruction &candidate) {
                           return candidate.id == use.instruction;
                         });
        instruction = found == block->instructions.end() ? nullptr : &*found;
      }
      switch (use.kind) {
      case MirValueUseKind::InstructionOperand:
        if (instruction == nullptr ||
            use.operandIndex >= instruction->operands.size() ||
            instruction->operands[use.operandIndex].kind !=
                MirOperandKind::Value ||
            instruction->operands[use.operandIndex].value != use.value) {
          return failure(body, owner,
                         "indexed instruction operand use does not match MIR");
        }
        break;
      case MirValueUseKind::InstructionReceiver:
        if (instruction == nullptr || !instruction->receiver ||
            instruction->receiver->kind != MirOperandKind::Value ||
            instruction->receiver->value != use.value) {
          return failure(body, owner,
                         "indexed receiver use does not match MIR");
        }
        break;
      case MirValueUseKind::Terminator:
        if (block == nullptr || !block->terminator.value ||
            block->terminator.value->kind != MirOperandKind::Value ||
            block->terminator.value->value != use.value) {
          return failure(body, owner,
                         "indexed terminator use does not match MIR");
        }
        break;
      case MirValueUseKind::EdgeArgument: {
        const MirOperand *argument = nullptr;
        if (block != nullptr && use.edgeIndex == 0 &&
            block->terminator.target == use.edgeTarget &&
            use.operandIndex < block->terminator.targetArguments.size()) {
          argument = &block->terminator.targetArguments[use.operandIndex];
        } else if (block != nullptr && use.edgeIndex == 1 &&
                   block->terminator.elseTarget == use.edgeTarget &&
                   use.operandIndex < block->terminator.elseArguments.size()) {
          argument = &block->terminator.elseArguments[use.operandIndex];
        } else if (block != nullptr && use.edgeIndex >= 2 &&
                   use.edgeIndex - 2 < block->terminator.switchTargets.size()) {
          const MirSwitchTarget &target =
              block->terminator.switchTargets[use.edgeIndex - 2];
          if (target.target == use.edgeTarget &&
              use.operandIndex < target.arguments.size()) {
            argument = &target.arguments[use.operandIndex];
          }
        }
        if (argument == nullptr || argument->kind != MirOperandKind::Value ||
            argument->value != use.value) {
          return failure(body, owner,
                         "indexed edge argument use does not match MIR");
        }
        break;
      }
      case MirValueUseKind::PlaceRoot:
        if (place == nullptr || place->root != MirPlaceRootKind::Value ||
            place->value != use.value) {
          return failure(body, owner,
                         "indexed place-root use does not match MIR");
        }
        break;
      case MirValueUseKind::PlaceIndex:
        if (place == nullptr ||
            std::none_of(
                place->projections.begin(), place->projections.end(),
                [&](const MirPlaceProjection &projection) {
                  return (projection.kind == MirProjectionKind::Index ||
                          projection.kind == MirProjectionKind::RawIndex) &&
                         projection.index == use.value;
                })) {
          return failure(body, owner,
                         "indexed place-projection use does not match MIR");
        }
        break;
      }
    }
    indexedUseCount += uses.size();
  }
  if (indexedUseCount != expectedUseCount) {
    return failure(body, owner,
                   "value-use index count does not match MIR operands");
  }

  const std::optional<MirDominanceInfo> dominance =
      computeMirDominance(body, reuse);
  if (!dominance) {
    return failure(body, owner, "MIR dominance analysis rejected the body CFG");
  }
  const auto strictlyPrecedes = [&](const MirInstruction &before,
                                    const MirInstruction &after) {
    const auto beforeBlock = instructionBlocks.find(before.id);
    const auto afterBlock = instructionBlocks.find(after.id);
    const auto beforeOrder = instructionOrders.find(before.id);
    const auto afterOrder = instructionOrders.find(after.id);
    if (beforeBlock == instructionBlocks.end() ||
        afterBlock == instructionBlocks.end() ||
        beforeOrder == instructionOrders.end() ||
        afterOrder == instructionOrders.end()) {
      return false;
    }
    if (beforeBlock->second == afterBlock->second) {
      return beforeOrder->second < afterOrder->second;
    }
    return dominance->dominates(beforeBlock->second, afterBlock->second);
  };
  const auto definingInstruction = [&](MirValueId valueId) {
    const MirValue *value = body.findValue(valueId);
    if (value == nullptr) {
      return static_cast<const MirInstruction *>(nullptr);
    }
    const auto definition = instructionsById.find(value->definition);
    return definition == instructionsById.end() ? nullptr : definition->second;
  };
  for (const MirBlock &block : body.blocks) {
    const MirTerminatorProvenance &provenance = block.terminator.provenance;
    if (provenance.kind != MirTerminatorProvenanceKind::BranchFold) {
      continue;
    }
    const MirInstruction *source =
        definingInstruction(provenance.foldSourceValue);
    const auto sourceBlock = source == nullptr
                                 ? instructionBlocks.end()
                                 : instructionBlocks.find(source->id);
    if (source == nullptr || sourceBlock == instructionBlocks.end() ||
        (sourceBlock->second != block.id &&
         !dominance->dominates(sourceBlock->second, block.id))) {
      return failure(body, owner,
                     "branch fold condition does not dominate the folded "
                     "terminator",
                     block.id);
    }
  }
  const auto exactComputeFoldRewrite = [&](const MirInstruction &instruction) {
    const MirLiteralProvenance &provenance = instruction.literalProvenance;
    if (!instruction.literal || !instruction.result ||
        provenance.sourceValue != 0 || provenance.sourceValues.empty() ||
        provenance.sourceValues.size() > 2) {
      return false;
    }
    std::vector<MirComputeFoldOperand> operands;
    operands.reserve(provenance.sourceValues.size());
    for (const MirValueId sourceValue : provenance.sourceValues) {
      const MirValue *value = body.findValue(sourceValue);
      const MirInstruction *source = definingInstruction(sourceValue);
      if (value == nullptr || source == nullptr ||
          sourceValue == *instruction.result ||
          !strictlyPrecedes(*source, instruction) ||
          source->kind != MirInstructionKind::Compute ||
          source->operation != MirOperation::Literal || !source->literal) {
        return false;
      }
      operands.push_back(
          {.literal = *source->literal, .type = value->info.type});
    }
    const std::optional<Literal> folded = evaluateMirComputeFold(
        provenance.sourceOperation, operands, instruction.info.type);
    return folded && *folded == *instruction.literal;
  };
  const auto exactLiteralRewrite = [&](const MirInstruction &instruction) {
    if (!instruction.literal || !instruction.result ||
        instruction.literalProvenance.kind !=
            MirLiteralProvenanceKind::IdentityFold) {
      return false;
    }
    const SemanticType &type = instruction.info.type;
    MirValueId sourceValue = instruction.literalProvenance.sourceValue;
    const MirInstruction *source = definingInstruction(sourceValue);
    if (source == nullptr || !strictlyPrecedes(*source, instruction)) {
      return false;
    }

    std::unordered_set<MirValueId> visited;
    while (sourceValue != 0 && visited.size() <= body.values.size() &&
           visited.insert(sourceValue).second) {
      const MirValue *value = body.findValue(sourceValue);
      source = definingInstruction(sourceValue);
      if (value == nullptr || source == nullptr || value->info.type != type ||
          source->info.type != type ||
          source->kind != MirInstructionKind::Compute) {
        return false;
      }
      if (source->operation == MirOperation::Literal) {
        return source->literal && *source->literal == *instruction.literal;
      }
      if (source->operation != MirOperation::Identity ||
          source->operands.size() != 1 ||
          source->operands.front().kind != MirOperandKind::Value ||
          source->operands.front().type != type) {
        return false;
      }
      sourceValue = source->operands.front().value;
    }
    return false;
  };
  std::unordered_map<HirValueId, std::size_t>
      programConstantMaterializationCounts;
  std::unordered_map<HirValueId, std::unordered_set<MirValueId>>
      programConstantScheduleValues;
  std::unordered_set<MirInstructionId> programConstantMagnitudeInstructions;
  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.kind == MirInstructionKind::Load &&
          expectedProgramConstants.contains(instruction.hirValue)) {
        return failure(body, owner,
                       "program-constant substitution was lowered as a "
                       "storage load",
                       block.id, instruction.id);
      }
      if (instruction.programConstantSubstitution) {
        const auto expected =
            expectedProgramConstants.find(instruction.hirValue);
        const MirValue *resultValue =
            instruction.result ? body.findValue(*instruction.result) : nullptr;
        if (expected == expectedProgramConstants.end() ||
            ++programConstantMaterializationCounts[instruction.hirValue] != 1 ||
            resultValue == nullptr ||
            resultValue->sourceValue != instruction.hirValue ||
            resultValue->info != instruction.info ||
            instruction.info.category != ValueCategory::Value ||
            instruction.info.access != AccessMode::ReadOnly ||
            !programConstantMatchesType(*expected->second,
                                        instruction.info.type)) {
          return failure(body, owner,
                         "program-constant substitution materialization "
                         "does not match its exact MIR inventory",
                         block.id, instruction.id);
        }
        programConstantScheduleValues[instruction.hirValue].insert(
            *instruction.result);
        const ConstantValue &constant = *expected->second;
        const auto *integer = std::get_if<ConstantInteger>(&constant);
        const auto *enumerator = std::get_if<ConstantEnum>(&constant);
        const std::optional<Literal> literal = programConstantLiteral(constant);
        bool exact = false;
        if (instruction.info.type.kind == SemanticType::Enum &&
            !std::holds_alternative<ConstantAggregateValue>(constant)) {
          const ConstantInteger *enumValue =
              enumerator == nullptr ? integer : &enumerator->value;
          exact = enumValue != nullptr &&
                  (enumerator == nullptr ||
                   enumerator->enumId == instruction.info.type.enumId) &&
                  instruction.operation == MirOperation::EnumConstant &&
                  instruction.operands.empty() && !instruction.literal &&
                  instruction.enumOwner == instruction.info.type.enumId &&
                  instruction.enumValue ==
                      std::optional<EnumConstant>{
                          EnumConstant{.negative = enumValue->negative,
                                       .magnitude = enumValue->magnitude}};
        } else if (integer != nullptr && integer->negative) {
          const MirValueId magnitudeValue =
              instruction.operands.size() == 1 &&
                      instruction.operands.front().kind == MirOperandKind::Value
                  ? instruction.operands.front().value
                  : 0;
          const MirInstruction *magnitude =
              magnitudeValue == 0 ? nullptr
                                  : definingInstruction(magnitudeValue);
          const std::vector<MirValueUse> &magnitudeUses =
              body.usesOf(magnitudeValue);
          exact = instruction.operation == MirOperation::Negate &&
                  instruction.operands.size() == 1 && magnitude != nullptr &&
                  magnitude->result == magnitudeValue &&
                  strictlyPrecedes(*magnitude, instruction) &&
                  magnitude->kind == MirInstructionKind::Compute &&
                  magnitude->hirValue == instruction.hirValue &&
                  magnitude->operation == MirOperation::Literal &&
                  magnitude->literal == literal &&
                  magnitude->literalProvenance.kind ==
                      MirLiteralProvenanceKind::Source &&
                  !magnitude->programConstantSubstitution &&
                  magnitude->info.type == instruction.info.type &&
                  magnitudeUses.size() == 1 &&
                  magnitudeUses.front().kind ==
                      MirValueUseKind::InstructionOperand &&
                  magnitudeUses.front().instruction == instruction.id &&
                  magnitudeUses.front().operandIndex == 0;
          if (exact) {
            programConstantScheduleValues[instruction.hirValue].insert(
                magnitudeValue);
            programConstantMagnitudeInstructions.insert(magnitude->id);
          }
        } else if (std::holds_alternative<ConstantAggregateValue>(constant)) {
          exact = instruction.operation == MirOperation::Literal &&
                  instruction.operands.empty() && !instruction.literal &&
                  instruction.literalProvenance.kind ==
                      MirLiteralProvenanceKind::Source;
        } else {
          exact = literal && instruction.operation == MirOperation::Literal &&
                  instruction.operands.empty() &&
                  instruction.literal == literal &&
                  instruction.literalProvenance.kind ==
                      MirLiteralProvenanceKind::Source;
        }
        if (!exact) {
          return failure(body, owner,
                         "program-constant substitution has the wrong exact "
                         "constant schedule",
                         block.id, instruction.id);
        }
      }
      if (instruction.literalProvenance.kind ==
              MirLiteralProvenanceKind::IdentityFold &&
          !exactLiteralRewrite(instruction)) {
        return failure(body, owner,
                       "literal rewrite does not retain an exact dominating "
                       "MIR identity-fold proof",
                       block.id, instruction.id);
      }
      if (instruction.literalProvenance.kind ==
              MirLiteralProvenanceKind::ComputeFold &&
          !exactComputeFoldRewrite(instruction)) {
        return failure(body, owner,
                       "literal rewrite does not retain an exact dominating "
                       "MIR compute-fold proof",
                       block.id, instruction.id);
      }
    }
  }
  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.kind == MirInstructionKind::Compute &&
          expectedProgramConstants.contains(instruction.hirValue) &&
          !instruction.programConstantSubstitution &&
          !programConstantMagnitudeInstructions.contains(instruction.id)) {
        return failure(body, owner,
                       "program-constant substitution retains an extra "
                       "unmarked compute",
                       block.id, instruction.id);
      }
    }
  }
  // An ordered call stages its inputs, so a substituted constant used as a
  // receiver or argument keeps its exact HIR identity on the staged value as
  // well as on its one materialization. Admit only a stage that forwards an
  // already scheduled value of the same constant.
  for (bool changed = true; changed;) {
    changed = false;
    for (const MirBlock &block : body.blocks) {
      for (const MirInstruction &instruction : block.instructions) {
        if (instruction.kind != MirInstructionKind::CallInput ||
            instruction.programConstantSubstitution || !instruction.result ||
            instruction.operands.size() != 1) {
          continue;
        }
        const auto &operand = instruction.operands.front();
        MirValueId materialized =
            operand.kind == MirOperandKind::Value ? operand.value : 0;
        if (instruction.callInputRole == MirCallInputRole::Argument &&
            instruction.callInputKind ==
                HirCallInputKind::ReadTemporaryBorrow &&
            operand.kind == MirOperandKind::BorrowRead) {
          const auto *place = body.findPlace(operand.place);
          // Call-input verification independently proves the exact live
          // temporary, loan and cleanup. This stage borrows the one constant
          // materialization; it does not evaluate another constant value.
          if (place && place->root == MirPlaceRootKind::Value &&
              place->projections.empty() &&
              place->sourceValue == instruction.hirValue)
            materialized = place->value;
        }
        const auto schedule =
            programConstantScheduleValues.find(instruction.hirValue);
        if (schedule == programConstantScheduleValues.end() ||
            !schedule->second.contains(materialized)) {
          continue;
        }
        const MirValue *staged = body.findValue(*instruction.result);
        if (staged == nullptr || staged->sourceValue != instruction.hirValue) {
          continue;
        }
        changed =
            schedule->second.insert(*instruction.result).second || changed;
      }
    }
  }
  for (const MirValue &value : body.values) {
    const auto expected = expectedProgramConstants.find(value.sourceValue);
    if (expected == expectedProgramConstants.end()) {
      continue;
    }
    const auto schedule = programConstantScheduleValues.find(value.sourceValue);
    if (schedule == programConstantScheduleValues.end() ||
        !schedule->second.contains(value.id)) {
      return failure(body, owner,
                     "program-constant substitution retains an extra MIR "
                     "value schedule");
    }
  }
  for (const auto &[hirValue, _] : expectedProgramConstants) {
    if (programConstantMaterializationCounts[hirValue] != 1) {
      return failure(body, owner,
                     "program-constant substitution has no exact MIR "
                     "materialization");
    }
  }
  std::unordered_set<HirValueId> fullExpressionRoots;
  for (const MirFullExpression &expression : body.fullExpressions) {
    fullExpressionRoots.insert(expression.roots.begin(),
                               expression.roots.end());
  }
  const auto isFullExpressionRoot = [&](const MirInstruction &instruction) {
    return fullExpressionRoots.contains(instruction.hirValue);
  };
  std::unordered_map<HirValueId, std::size_t> orderedInvocationCounts;
  std::vector<std::size_t> preparedParameterCounts(body.dropObligations.size(),
                                                   0);
  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &instruction : block.instructions) {
      if (orderedInvocation(instruction) && instruction.callSite != 0 &&
          ++orderedInvocationCounts[instruction.callSite] != 1) {
        return failure(body, owner,
                       "ordered invocation site is executed more than once",
                       block.id, instruction.id);
      }
      if (instruction.kind != MirInstructionKind::CallInput) {
        continue;
      }
      if (instruction.preparedParameterDrop) {
        ++preparedParameterCounts[*instruction.preparedParameterDrop - 1];
      }
      std::vector<MirValueUse> uses = body.usesOf(*instruction.result);
      if (uses.empty() && mirCallInputAbandonedByTerminal(body, instruction)) {
        continue;
      }
      if (uses.size() != 1) {
        return failure(body, owner,
                       "call input must have exactly one executable use or "
                       "be abandoned by a terminal argument",
                       block.id, instruction.id);
      }
      const MirValueUse &use = uses.front();
      const auto callEntry = instructionsById.find(use.instruction);
      const MirInstruction *invocation =
          callEntry == instructionsById.end() ? nullptr : callEntry->second;
      const bool receiverUse =
          *instruction.callInputRole == MirCallInputRole::Receiver &&
          use.kind == MirValueUseKind::InstructionReceiver;
      const bool argumentUse =
          *instruction.callInputRole == MirCallInputRole::Argument &&
          use.kind == MirValueUseKind::InstructionOperand &&
          use.operandIndex == instruction.callInputIndex;
      const bool callLike =
          invocation != nullptr && orderedInvocation(*invocation);
      if (!callLike || invocation->callSite != instruction.callSite ||
          (invocation->kind == MirInstructionKind::InitializeBase &&
           (receiverUse || instruction.constructorInitializer !=
                               invocation->constructorInitializer)) ||
          ((invocation->kind == MirInstructionKind::Construct ||
            stagedPayloadConstruction(*invocation)) &&
           receiverUse) ||
          (!receiverUse && !argumentUse)) {
        return failure(body, owner,
                       "call input use does not match its ordered invocation",
                       block.id, instruction.id);
      }
    }
  }
  for (const MirDropObligation &obligation : body.dropObligations) {
    const std::size_t references = preparedParameterCounts[obligation.id - 1];
    if ((obligation.kind == MirDropObligationKind::PreparedParameter) !=
        (references == 1)) {
      return failure(body, owner,
                     "prepared-parameter obligation must belong to exactly one "
                     "call input");
    }
  }
  // A moved borrow carrier relocates as the addresses it holds (owner
  // decision 2026-10-28), so a loan it carries never borrows the carrier's
  // own storage. An opaque entry loan stands at a by-value parameter carrier
  // for its caller's external referents and is not such a borrow.
  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.tombstone ||
          instruction.kind != MirInstructionKind::Move ||
          instruction.operands.size() != 1 ||
          instruction.operands.front().kind != MirOperandKind::Move ||
          !instruction.info.traits.containsBorrowedState) {
        continue;
      }
      const MirPlace *moved =
          body.findPlace(instruction.operands.front().place);
      if (moved == nullptr || moved->root != MirPlaceRootKind::Binding ||
          moved->binding == 0) {
        continue;
      }
      for (const MirLoan &loan : body.loans) {
        if (loan.kind != MirLoanKind::Stored || loan.entry ||
            std::find(loan.carriers.begin(), loan.carriers.end(),
                      moved->binding) == loan.carriers.end()) {
          continue;
        }
        const MirPlace *source = body.findPlace(loan.source);
        if (source != nullptr && source->root == MirPlaceRootKind::Binding &&
            source->binding == moved->binding) {
          return failure(body, owner,
                         "moved borrow carrier stores a loan of its own "
                         "storage",
                         block.id, instruction.id);
        }
      }
    }
  }
  const auto callInputFor =
      [&](const MirOperand &operand) -> const MirInstruction * {
    if (operand.kind != MirOperandKind::Value) {
      return nullptr;
    }
    const MirValue *value = body.findValue(operand.value);
    if (value == nullptr) {
      return nullptr;
    }
    const auto definition = instructionsById.find(value->definition);
    return definition == instructionsById.end() ||
                   definition->second->kind != MirInstructionKind::CallInput
               ? nullptr
               : definition->second;
  };
  const auto exactReceiverInputKind = [&](const MirInstruction &invocation,
                                          const MirInstruction &receiver) {
    if (!invocation.callableInvocation) {
      return receiver.callInputKind == HirCallInputKind::Value ||
             receiver.callInputKind == HirCallInputKind::ReadBorrow ||
             receiver.callInputKind == HirCallInputKind::MutableBorrow ||
             receiver.callInputKind == HirCallInputKind::ReadTemporaryBorrow ||
             receiver.callInputKind == HirCallInputKind::MutableTemporaryBorrow;
    }
    const bool exactMovedReceiver =
        ((receiver.callInputKind == HirCallInputKind::MutableTemporaryBorrow ||
          receiver.callInputKind == HirCallInputKind::RetainedReceiver ||
          receiver.callInputKind == HirCallInputKind::MoveValue ||
          (receiver.callInputKind == HirCallInputKind::Value &&
           receiver.info.type.kind == SemanticType::Lambda)) &&
         invocation.receiver &&
         consumedCallableReceiver(body, *invocation.receiver,
                                  MirValueUseKind::InstructionReceiver,
                                  invocation.id));
    switch (*invocation.callableInvocation) {
    case CallableInvocationCapability::Read:
      return receiver.callInputKind == HirCallInputKind::Value ||
             receiver.callInputKind == HirCallInputKind::ReadBorrow ||
             receiver.callInputKind == HirCallInputKind::ReadTemporaryBorrow ||
             exactMovedReceiver;
    case CallableInvocationCapability::Mutable:
      return receiver.callInputKind == HirCallInputKind::Value ||
             receiver.callInputKind == HirCallInputKind::MutableBorrow ||
             receiver.callInputKind ==
                 HirCallInputKind::MutableTemporaryBorrow ||
             exactMovedReceiver;
    case CallableInvocationCapability::Once:
      return exactMovedReceiver;
    }
    return false;
  };
  // A base stage has no call site: its constructor initializer identifies its
  // inputs, and its cleanup-free by-value arguments are passed directly.
  const auto baseStage = [](const MirInstruction &invocation) {
    return invocation.kind == MirInstructionKind::InitializeBase &&
           invocation.callSite == 0 && invocation.constructorInitializer != 0;
  };
  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &invocation : block.instructions) {
      if (!orderedInvocation(invocation) ||
          (invocation.callSite == 0 && !baseStage(invocation))) {
        continue;
      }
      std::vector<const MirInstruction *> inputs;
      if (invocation.receiver) {
        const MirInstruction *receiver = callInputFor(*invocation.receiver);
        if (receiver == nullptr || receiver->callSite != invocation.callSite ||
            *receiver->callInputRole != MirCallInputRole::Receiver ||
            !exactReceiverInputKind(invocation, *receiver) ||
            receiver->info.type != invocation.receiver->type) {
          return failure(body, owner,
                         "ordered call receiver is not prepared by its exact "
                         "receiver input",
                         block.id, invocation.id);
        }
        inputs.push_back(receiver);
      }
      bool defaultArgumentSuffix = false;
      for (std::size_t index = 0; index < invocation.operands.size(); ++index) {
        const MirInstruction *argument =
            callInputFor(invocation.operands[index]);
        const SemanticType &parameter = invocation.parameterTypes[index];
        if (baseStage(invocation) && argument == nullptr &&
            parameter.kind != SemanticType::Reference) {
          const MirOperand &operand = invocation.operands[index];
          const MirValue *value = operand.kind == MirOperandKind::Value
                                      ? body.findValue(operand.value)
                                      : nullptr;
          if (operand.kind == MirOperandKind::Constant ||
              (value != nullptr &&
               value->info.traits.drop == DropKind::Trivial)) {
            continue;
          }
        }
        const bool mutableStorageInput =
            argument != nullptr && index == 0 &&
            argument->callInputKind == HirCallInputKind::MutableBorrow &&
            parameter.kind == SemanticType::Class &&
            invocation.intrinsic == IntrinsicKind::OptionalStorageConstruct;
        const bool temporaryReadArgument =
            argument != nullptr &&
            (invocation.kind == MirInstructionKind::Call ||
             invocation.kind == MirInstructionKind::Construct) &&
            parameter.kind == SemanticType::Reference &&
            parameter.referenceAccess == AccessMode::ReadOnly &&
            argument->callInputKind == HirCallInputKind::ReadTemporaryBorrow;
        const bool exactKind =
            argument != nullptr &&
            (mutableStorageInput || temporaryReadArgument ||
             ((parameter.kind == SemanticType::Class ||
               (parameter.kind == SemanticType::Lambda &&
                argument->callInputKind != HirCallInputKind::Value) ||
               (parameter.kind == SemanticType::Enum &&
                argument->info.traits.drop == DropKind::Lexical))
                  ? (argument->callInputKind == HirCallInputKind::CopyValue ||
                     argument->callInputKind == HirCallInputKind::MoveValue ||
                     (parameter.kind != SemanticType::Lambda &&
                      parameter == argument->info.type &&
                      parameter == argument->operands.front().type &&
                      argument->info.traits.containsBorrowedState &&
                      argument->callInputKind ==
                          HirCallInputKind::MoveBorrowedTemporary))
                  : argument->callInputKind ==
                        (parameter.kind != SemanticType::Reference
                             ? HirCallInputKind::Value
                             : (parameter.referenceAccess == AccessMode::Mutable
                                    ? HirCallInputKind::MutableBorrow
                                    : HirCallInputKind::ReadBorrow))));
        if (argument == nullptr || argument->callSite != invocation.callSite ||
            *argument->callInputRole != MirCallInputRole::Argument ||
            argument->callInputIndex != index || !exactKind ||
            argument->info.type != invocation.parameterTypes[index]) {
          return failure(body, owner,
                         "ordered invocation argument is not prepared by its "
                         "exact "
                         "indexed input",
                         block.id, invocation.id);
        }
        if (argument->defaultArgument) {
          defaultArgumentSuffix = true;
        } else if (defaultArgumentSuffix) {
          return failure(body, owner,
                         "ordered invocation default arguments must form a "
                         "trailing parameter suffix",
                         block.id, invocation.id);
        }
        inputs.push_back(argument);
      }
      // Parameter positions above prove the ABI mapping independently of
      // the strict preparation chain. A reordered constructor must supply
      // every ordinal exactly once, including slots filled by defaults.
      if (std::any_of(inputs.begin(), inputs.end(), [](const auto *input) {
            return input->designatedOrdinal != 0;
          })) {
        if (invocation.kind != MirInstructionKind::Construct ||
            invocation.constructorKind != ConstructorKind::Ordinary ||
            !invocation.constructorTarget || invocation.receiver)
          return failure(body, owner,
                         "designated input outside an ordinary constructor",
                         block.id, invocation.id);
        std::vector<const MirInstruction *> ordered(inputs.size());
        for (const auto *input : inputs) {
          const auto ordinal = input->designatedOrdinal;
          if (!ordinal || ordinal > ordered.size() || ordered[ordinal - 1])
            return failure(body, owner, "invalid designated preparation order",
                           block.id, invocation.id);
          ordered[ordinal - 1] = input;
        }
        inputs.swap(ordered);
      }
      const MirInstruction *previous = nullptr;
      std::unordered_set<MirDropObligationId> preparedDrops;
      const bool preparedConstructor =
          invocation.kind == MirInstructionKind::Construct &&
          invocation.constructorTarget &&
          invocation.constructorKind == ConstructorKind::Ordinary &&
          std::any_of(inputs.begin(), inputs.end(),
                      [](const MirInstruction *input) {
                        return input->preparedParameterDrop.has_value();
                      });
      for (const MirInstruction *input : inputs) {
        if (input->callInputKind == HirCallInputKind::ReadTemporaryBorrow ||
            input->callInputKind == HirCallInputKind::MutableTemporaryBorrow) {
          const MirPlace *place = body.findPlace(input->operands.front().place);
          MirTemporaryMaterialization materialization =
              place == nullptr ? MirTemporaryMaterialization{}
                               : findMirTemporaryMaterialization(
                                     body, *place, input->hirValue);
          if (!materialization && place != nullptr &&
              input->callInputRole == MirCallInputRole::Argument) {
            materialization = findMirMovedTemporaryMaterialization(
                body, *place, input->hirValue);
          }
          const MirInstruction *producer = materialization.producer;
          if (producer == nullptr || !strictlyPrecedes(*producer, *input)) {
            return failure(body, owner,
                           "temporary producer must strictly precede its "
                           "ordered borrow input",
                           block.id, invocation.id);
          }
        }
        if ((previous != nullptr && !strictlyPrecedes(*previous, *input)) ||
            !strictlyPrecedes(*input, invocation)) {
          return failure(body, owner,
                         "ordered invocation inputs must form a strict "
                         "receiver, argument, invocation chain",
                         block.id, invocation.id);
        }
        const bool owningInput =
            input->callInputKind == HirCallInputKind::CopyValue ||
            input->callInputKind == HirCallInputKind::MoveValue ||
            input->callInputKind == HirCallInputKind::MoveBorrowedTemporary;
        const MirDropObligation *receiverLifetime = nullptr;
        if (input->callInputRole == MirCallInputRole::Receiver &&
            input->callInputKind == HirCallInputKind::MoveValue &&
            !input->preparedParameterDrop) {
          for (const auto &drop : body.dropObligations) {
            if (drop.kind == MirDropObligationKind::Value &&
                drop.value == input->hirValue &&
                drop.dropType.type == input->info.type) {
              receiverLifetime = &drop;
            }
          }
        }
        if (receiverLifetime != nullptr) {
          const auto transfersReceiver = [&](const MirLifecycleEvent &event) {
            return event.source == receiverLifetime->id &&
                   event.kind != MirLifecycleEventKind::Drop;
          };
          for (const auto &candidate : body.blocks) {
            if (std::any_of(candidate.terminator.successLifecycle.begin(),
                            candidate.terminator.successLifecycle.end(),
                            transfersReceiver) ||
                std::any_of(candidate.instructions.begin(),
                            candidate.instructions.end(),
                            [&](const auto &item) {
                              return std::any_of(item.lifecycle.begin(),
                                                 item.lifecycle.end(),
                                                 transfersReceiver);
                            })) {
              return failure(body, owner,
                             "consumed receiver must retain its caller-owned "
                             "full-expression lifetime until cleanup",
                             block.id, invocation.id);
            }
          }
        }
        if ((invocation.kind == MirInstructionKind::Call ||
             stagedPayloadConstruction(invocation) || preparedConstructor ||
             baseStage(invocation)) &&
            owningInput && receiverLifetime == nullptr) {
          if (!input->preparedParameterDrop ||
              !preparedDrops.insert(*input->preparedParameterDrop).second) {
            return failure(
                body, owner,
                "staged invocation owning inputs require distinct prepared "
                "parameter obligations",
                block.id, invocation.id);
          }
          const std::size_t transfers = static_cast<std::size_t>(std::count_if(
              invocation.lifecycle.begin(), invocation.lifecycle.end(),
              [&](const MirLifecycleEvent &event) {
                return event.kind == MirLifecycleEventKind::TransferOut &&
                       event.source == *input->preparedParameterDrop;
              }));
          if (transfers != 1) {
            return failure(
                body, owner,
                "prepared owning parameter must transfer exactly once when "
                "the callee begins",
                block.id, invocation.id);
          }
        } else if (input->preparedParameterDrop) {
          return failure(body, owner,
                         "prepared parameter obligation is attached to an "
                         "unsupported invocation input",
                         block.id, invocation.id);
        }
        previous = input;
      }
      std::vector<MirLoanId> temporaryArgumentLoans;
      for (const MirInstruction *input : inputs) {
        if (input->callInputRole == MirCallInputRole::Argument &&
            input->callInputKind == HirCallInputKind::ReadTemporaryBorrow) {
          if (!input->loan) {
            return failure(body, owner,
                           "temporary argument input has no call-scoped loan",
                           block.id, invocation.id);
          }
          temporaryArgumentLoans.push_back(*input->loan);
        }
      }
      const auto exactEndPrefix = [&](const MirBlock *endingBlock,
                                      std::size_t begin,
                                      bool failedInvocation = false) -> bool {
        // Failure cleanup first retires the call's provisional result loan.
        // It cannot retain a temporary input (program result-origin proof).
        if (failedInvocation && endingBlock && invocation.loan &&
            begin < endingBlock->instructions.size() &&
            endingBlock->instructions[begin].kind ==
                MirInstructionKind::EndBorrow &&
            endingBlock->instructions[begin].loan == invocation.loan)
          ++begin;
        if (endingBlock == nullptr || begin + temporaryArgumentLoans.size() >
                                          endingBlock->instructions.size()) {
          return false;
        }
        for (std::size_t offset = 0; offset < temporaryArgumentLoans.size();
             ++offset) {
          const MirInstruction &ending =
              endingBlock->instructions[begin + offset];
          const MirLoanId expected =
              temporaryArgumentLoans[temporaryArgumentLoans.size() - offset -
                                     1];
          if (ending.kind != MirInstructionKind::EndBorrow ||
              ending.loan != expected) {
            return false;
          }
        }
        return true;
      };
      if (!temporaryArgumentLoans.empty()) {
        const bool invoke =
            block.terminator.kind == MirTerminatorKind::Invoke &&
            block.terminator.invokeInstruction == invocation.id;
        if (invoke) {
          if (!exactEndPrefix(body.findBlock(block.terminator.target), 0) ||
              !exactEndPrefix(body.findBlock(block.terminator.elseTarget), 0,
                              true)) {
            return failure(
                body, owner,
                "temporary argument loans must end in reverse order at the "
                "start of both invocation successors",
                block.id, invocation.id);
          }
        } else {
          const auto position =
              std::find_if(block.instructions.begin(), block.instructions.end(),
                           [&](const MirInstruction &candidate) {
                             return candidate.id == invocation.id;
                           });
          const std::size_t begin =
              position == block.instructions.end()
                  ? block.instructions.size()
                  : static_cast<std::size_t>(
                        std::distance(block.instructions.begin(), position)) +
                        1;
          if (!exactEndPrefix(&block, begin)) {
            return failure(body, owner,
                           "temporary argument loans must end in reverse "
                           "order immediately after the invocation",
                           block.id, invocation.id);
          }
        }
      }
      for (const MirLifecycleEvent &event : invocation.lifecycle) {
        if ((invocation.intrinsic == IntrinsicKind::ObjectConstruct ||
             invocation.intrinsic == IntrinsicKind::ObjectConstructOwned) &&
            (event.kind != MirLifecycleEventKind::TransferOut ||
             !preparedDrops.contains(event.source))) {
          return failure(body, owner,
                         "in-place construction may transfer only its exact "
                         "prepared parameters",
                         block.id, invocation.id);
        }
        const MirDropObligation *source =
            event.kind == MirLifecycleEventKind::TransferOut
                ? body.findDropObligation(event.source)
                : nullptr;
        if (source != nullptr &&
            source->kind == MirDropObligationKind::PreparedParameter &&
            !preparedDrops.contains(source->id)) {
          return failure(body, owner,
                         "call transfers a prepared parameter owned by a "
                         "different invocation",
                         block.id, invocation.id);
        }
      }
    }
  }
  struct PreparedCallArgumentContext {
    std::vector<MirDropObligationId> priorPreparedDrops;
  };
  // Every invocation operand staged by a single-value call input, keyed by
  // the staged value and kept in body order. A detector consults only the
  // sites that stage its own result instead of rescanning every invocation.
  struct PreparedArgumentSite {
    const MirInstruction *invocation = nullptr;
    std::size_t index = 0;
    const MirInstruction *argument = nullptr;
  };
  std::unordered_map<MirValueId, std::vector<PreparedArgumentSite>>
      preparedArgumentSites;
  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &invocation : block.instructions) {
      if (!orderedInvocation(invocation) || invocation.callSite == 0) {
        continue;
      }
      for (std::size_t index = 0; index < invocation.operands.size(); ++index) {
        const MirInstruction *argument =
            callInputFor(invocation.operands[index]);
        if (argument == nullptr || argument->operands.size() != 1 ||
            argument->operands.front().kind != MirOperandKind::Value) {
          continue;
        }
        preparedArgumentSites[argument->operands.front().value].push_back(
            {.invocation = &invocation, .index = index, .argument = argument});
      }
    }
  }
  const auto preparedCallArgumentContext = [&](const MirInstruction &detector)
      -> std::optional<PreparedCallArgumentContext> {
    if (!detector.result || isFullExpressionRoot(detector)) {
      return std::nullopt;
    }
    const auto sites = preparedArgumentSites.find(*detector.result);
    if (sites == preparedArgumentSites.end()) {
      return std::nullopt;
    }
    for (const PreparedArgumentSite &site : sites->second) {
      const MirInstruction &invocation = *site.invocation;
      const std::size_t index = site.index;
      const MirInstruction *argument = site.argument;
      if (argument->hirValue != detector.hirValue ||
          (argument->callInputKind != HirCallInputKind::Value &&
           !(argument->callInputKind == HirCallInputKind::MoveValue &&
             detector.kind == MirInstructionKind::Construct &&
             detector.info.type.kind == SemanticType::Class)) ||
          !strictlyPrecedes(detector, *argument)) {
        continue;
      }
      PreparedCallArgumentContext context;
      const auto addPriorStage = [&](const MirInstruction *input) {
        if (input != nullptr && input->preparedParameterDrop &&
            strictlyPrecedes(*input, detector)) {
          context.priorPreparedDrops.push_back(*input->preparedParameterDrop);
        }
      };
      if (invocation.receiver) {
        addPriorStage(callInputFor(*invocation.receiver));
      }
      if (argument->designatedOrdinal) {
        // Earlier prepared owners can have higher parameter indices.
        // The verified ordinal permutation is the rollback schedule.
        std::vector<const MirInstruction *> prior(argument->designatedOrdinal -
                                                  1);
        for (const auto &operand : invocation.operands) {
          const auto *input = callInputFor(operand);
          if (input && input->designatedOrdinal &&
              input->designatedOrdinal < argument->designatedOrdinal)
            prior[input->designatedOrdinal - 1] = input;
        }
        for (const auto *input : prior)
          addPriorStage(input);
      } else {
        for (std::size_t prior = 0; prior < index; ++prior)
          addPriorStage(callInputFor(invocation.operands[prior]));
      }
      if (!context.priorPreparedDrops.empty() ||
          (detector.kind == MirInstructionKind::Construct &&
           detector.info.type.kind == SemanticType::Class &&
           argument->callInputKind == HirCallInputKind::MoveValue)) {
        return context;
      }
    }
    return std::nullopt;
  };
  for (const auto &[instructionId, instruction] : instructionsById) {
    const std::size_t invokeCount = invokedInstructions[instructionId];
    const std::optional<PreparedCallArgumentContext> argumentContext =
        preparedCallArgumentContext(*instruction);
    const bool requiresEdge =
        routesFailureEdges && requiresMirFailureControlFlow(*instruction);
    if ((requiresEdge && invokeCount != 1) ||
        (!requiresEdge && invokeCount != 0)) {
      return failure(body, owner,
                     "failure-capable operation does not have exactly one "
                     "eligible invoke edge",
                     instructionBlocks.at(instructionId), instructionId);
    }
    if (!argumentContext || invokeCount != 1) {
      continue;
    }
    const MirBlock &producer =
        body.blocks[instructionBlocks.at(instructionId) - 1];
    // A failure-capable destructor routes its own secondary failure, so one
    // reverse cleanup edge can span a chain of blocks instead of ending in the
    // immediate failure successor. Follow the normal continuation of each
    // cleanup invoke so every staged owner is counted exactly once across the
    // whole chain.
    std::vector<const MirBlock *> cleanupChain;
    std::unordered_set<MirBlockId> visitedCleanupBlocks;
    for (MirBlockId next = producer.terminator.elseTarget;
         next != 0 && next <= body.blocks.size() &&
         visitedCleanupBlocks.insert(next).second;) {
      const MirBlock &cleanupBlock = body.blocks[next - 1];
      cleanupChain.push_back(&cleanupBlock);
      if (cleanupBlock.terminator.kind != MirTerminatorKind::Invoke) {
        break;
      }
      next = cleanupBlock.terminator.target;
    }
    for (const MirDropObligationId prepared :
         argumentContext->priorPreparedDrops) {
      std::size_t cleanupCount = 0;
      for (const MirBlock *failureBlock : cleanupChain) {
        cleanupCount += static_cast<std::size_t>(std::count_if(
            failureBlock->instructions.begin(),
            failureBlock->instructions.end(),
            [&](const MirInstruction &cleanup) {
              return cleanup.kind == MirInstructionKind::Drop &&
                     cleanup.lifecycle.size() == 1 &&
                     cleanup.lifecycle.front().kind ==
                         MirLifecycleEventKind::Drop &&
                     cleanup.lifecycle.front().source == prepared &&
                     cleanup.lifecycle.front().failureCleanup;
            }));
      }
      if (cleanupCount != 1) {
        return failure(
            body, owner,
            "nested call-argument failure cleanup must drop every earlier "
            "prepared owning parameter exactly once",
            producer.id, instructionId);
      }
    }
  }

  if (const auto conflict = mir_detail::conflictingExpressionBoundaries(
          body, fullExpressionMarkers, *dominance, reuse)) {
    return failure(body, owner,
                   "full-expression boundary markers are not on mutually "
                   "exclusive control-flow paths",
                   conflict->first, conflict->second);
  }

  const auto precedingFullExpressionDrops = [&](const MirBlock &markerBlock,
                                                std::size_t markerIndex) {
    std::vector<const MirInstruction *> reversed;
    const MirBlock *cursor = &markerBlock;
    std::size_t cursorIndex = markerIndex;
    std::unordered_set<MirBlockId> visited;
    while (visited.insert(cursor->id).second) {
      while (cursorIndex != 0) {
        const MirInstruction &candidate = cursor->instructions[cursorIndex - 1];
        if (temporaryDependencyEnd(candidate)) {
          --cursorIndex;
          continue;
        }
        if (candidate.kind != MirInstructionKind::Drop) {
          std::reverse(reversed.begin(), reversed.end());
          return reversed;
        }
        reversed.push_back(&candidate);
        --cursorIndex;
      }
      const MirBlock *predecessor =
          soleInvokePredecessor(predecessors, *cursor);
      if (predecessor == nullptr) {
        break;
      }
      cursor = predecessor;
      cursorIndex = cursor->instructions.size();
    }
    std::reverse(reversed.begin(), reversed.end());
    return reversed;
  };

  // Full-expression roots are matched against concrete values by source
  // identity and against open instructions by HIR value.
  std::unordered_map<HirValueId, std::vector<const MirValue *>> valuesBySource;
  for (const MirValue &value : body.values) {
    valuesBySource[value.sourceValue].push_back(&value);
  }
  std::unordered_map<HirValueId, std::vector<const MirInstruction *>>
      rootDefinitions;
  for (const MirBlock &definitionBlock : body.blocks) {
    for (const MirInstruction &definition : definitionBlock.instructions) {
      if (definition.fullExpressionEnd == 0) {
        rootDefinitions[definition.hirValue].push_back(&definition);
      }
    }
  }
  std::unordered_map<MirInstructionId, std::size_t> fullExpressionDropCoverage;
  for (const MirBlock &block : body.blocks) {
    for (std::size_t markerIndex = 0; markerIndex < block.instructions.size();
         ++markerIndex) {
      const MirInstruction &marker = block.instructions[markerIndex];
      if (marker.fullExpressionEnd == 0) {
        continue;
      }
      const MirFullExpression &expression =
          body.fullExpressions[marker.fullExpressionEnd - 1];
      const std::vector<const MirInstruction *> drops =
          precedingFullExpressionDrops(block, markerIndex);
      std::size_t previousDrop = std::numeric_limits<std::size_t>::max();
      std::unordered_set<MirDropObligationId> pathObligations;
      for (const MirInstruction *drop : drops) {
        const MirDropObligationId obligation =
            drop->lifecycle.size() == 1 ? drop->lifecycle.front().source : 0;
        const MirDropObligation *dropDescriptor =
            body.findDropObligation(obligation);
        if (drop->kind != MirInstructionKind::Drop ||
            drop->lifecycle.size() != 1 ||
            drop->lifecycle.front().kind != MirLifecycleEventKind::Drop ||
            drop->lifecycle.front().failureCleanup ||
            dropDescriptor == nullptr ||
            dropDescriptor->fullExpression != expression.id ||
            !pathObligations.insert(obligation).second ||
            dropDescriptor->constructionOrder >= previousDrop) {
          return failure(
              body, owner,
              "full-expression drops must be contiguous and in reverse "
              "obligation order",
              block.id, drop->id);
        }
        previousDrop = dropDescriptor->constructionOrder;
        ++fullExpressionDropCoverage[drop->id];
      }
      const MirInstruction &firstBoundary =
          drops.empty() ? marker : *drops.front();
      if (marker.earlyExitFullExpressionEnd) {
        continue;
      }
      for (const HirValueId root : expression.roots) {
        bool rootBeforeBoundary = false;
        bool hasConcreteValue = false;
        if (const auto values = valuesBySource.find(root);
            values != valuesBySource.end()) {
          for (const MirValue *value : values->second) {
            hasConcreteValue = true;
            const auto definition = instructionsById.find(value->definition);
            if (definition != instructionsById.end()) {
              rootBeforeBoundary =
                  rootBeforeBoundary ||
                  strictlyPrecedes(*definition->second, firstBoundary);
            }
          }
        }
        if (const auto definitions = rootDefinitions.find(root);
            definitions != rootDefinitions.end()) {
          for (const MirInstruction *definition : definitions->second) {
            if (strictlyPrecedes(*definition, firstBoundary)) {
              rootBeforeBoundary = true;
            }
          }
        }
        const bool explicitVoidCompletion =
            !hasConcreteValue && marker.hirValue == root;
        if (!rootBeforeBoundary && !explicitVoidCompletion) {
          return failure(body, owner,
                         "full-expression drop or marker precedes one of its "
                         "roots",
                         block.id, marker.id);
        }
      }
    }
  }
  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.kind != MirInstructionKind::Drop ||
          instruction.lifecycle.size() != 1 ||
          instruction.lifecycle.front().kind != MirLifecycleEventKind::Drop ||
          instruction.lifecycle.front().failureCleanup) {
        continue;
      }
      const MirDropObligation *obligation =
          body.findDropObligation(instruction.lifecycle.front().source);
      if (obligation != nullptr && obligation->fullExpression != 0 &&
          fullExpressionDropCoverage[instruction.id] != 1) {
        return failure(body, owner,
                       "full-expression cleanup is not connected to exactly "
                       "one boundary marker",
                       block.id, instruction.id);
      }
    }
  }

  const auto appendValue = [](std::vector<MirValueId> &values,
                              MirValueId value) {
    if (value != 0 &&
        std::find(values.begin(), values.end(), value) == values.end()) {
      values.push_back(value);
    }
  };
  const auto appendPlaceValues = [&](std::vector<MirValueId> &values,
                                     MirPlaceId placeId) {
    const MirPlace *place = body.findPlace(placeId);
    if (place == nullptr) {
      return;
    }
    if (place->root == MirPlaceRootKind::Value) {
      appendValue(values, place->value);
    }
    for (const MirPlaceProjection &projection : place->projections) {
      if (projection.kind == MirProjectionKind::Index ||
          projection.kind == MirProjectionKind::RawIndex) {
        appendValue(values, projection.index);
      }
    }
  };
  const auto appendOperandValues = [&](std::vector<MirValueId> &values,
                                       const MirOperand &operand) {
    switch (operand.kind) {
    case MirOperandKind::Value:
      appendValue(values, operand.value);
      break;
    case MirOperandKind::Address:
    case MirOperandKind::Copy:
    case MirOperandKind::Move:
    case MirOperandKind::BorrowRead:
    case MirOperandKind::BorrowWrite:
      appendPlaceValues(values, operand.place);
      break;
    case MirOperandKind::Constant:
      break;
    case MirOperandKind::Loan:
      if (operand.place != 0) {
        appendPlaceValues(values, operand.place);
      }
      break;
    }
  };
  const auto verifyAvailable = [&](MirValueId valueId, MirBlockId useBlock,
                                   std::size_t useOrder,
                                   MirInstructionId instruction)
      -> std::optional<MirVerificationResult> {
    const MirValue *value = body.findValue(valueId);
    if (value == nullptr) {
      return failure(body, owner, "value use has an invalid identity", useBlock,
                     instruction);
    }
    if (value->definitionBlock == useBlock) {
      if (value->definition == 0) {
        return std::nullopt;
      }
      const auto definition = instructionOrders.find(value->definition);
      if (definition == instructionOrders.end() ||
          definition->second >= useOrder) {
        return failure(body, owner,
                       "value " + std::to_string(valueId) +
                           " is used before its definition in the same block",
                       useBlock, instruction);
      }
      return std::nullopt;
    }
    // Unreachable blocks have no forward-dominance relation to the entry and
    // cannot execute. Same-block ordering above is still checked so their
    // local representation remains coherent.
    if (!dominance->isReachable(useBlock)) {
      return std::nullopt;
    }
    if (!dominance->dominates(value->definitionBlock, useBlock)) {
      return failure(body, owner,
                     "value " + std::to_string(valueId) +
                         " is used in a block not dominated by its definition",
                     useBlock, instruction);
    }
    return std::nullopt;
  };

  for (const MirBlock &block : body.blocks) {
    for (std::size_t instructionIndex = 0;
         instructionIndex < block.instructions.size(); ++instructionIndex) {
      const MirInstruction &instruction = block.instructions[instructionIndex];
      std::vector<MirValueId> usedValues;
      if (instruction.destination) {
        appendPlaceValues(usedValues, *instruction.destination);
      }
      if (instruction.receiver) {
        appendOperandValues(usedValues, *instruction.receiver);
      }
      for (const MirOperand &operand : instruction.operands) {
        appendOperandValues(usedValues, operand);
      }
      for (const MirValueId used : usedValues) {
        if (std::optional<MirVerificationResult> invalid = verifyAvailable(
                used, block.id, instructionIndex, instruction.id)) {
          return std::move(*invalid);
        }
      }
    }

    if (block.terminator.value) {
      std::vector<MirValueId> usedValues;
      appendOperandValues(usedValues, *block.terminator.value);
      for (const MirValueId used : usedValues) {
        if (std::optional<MirVerificationResult> invalid =
                verifyAvailable(used, block.id, block.instructions.size(), 0)) {
          return std::move(*invalid);
        }
      }
    }
    const auto verifyEdgeValues = [&](const std::vector<MirOperand> &arguments)
        -> std::optional<MirVerificationResult> {
      std::vector<MirValueId> usedValues;
      for (const MirOperand &argument : arguments) {
        appendOperandValues(usedValues, argument);
      }
      for (const MirValueId used : usedValues) {
        if (std::optional<MirVerificationResult> invalid =
                verifyAvailable(used, block.id, block.instructions.size(), 0)) {
          return invalid;
        }
      }
      return std::nullopt;
    };
    if (std::optional<MirVerificationResult> invalid =
            verifyEdgeValues(block.terminator.targetArguments)) {
      return std::move(*invalid);
    }
    if (std::optional<MirVerificationResult> invalid =
            verifyEdgeValues(block.terminator.elseArguments)) {
      return std::move(*invalid);
    }
    for (const MirSwitchTarget &target : block.terminator.switchTargets) {
      if (std::optional<MirVerificationResult> invalid =
              verifyEdgeValues(target.arguments)) {
        return std::move(*invalid);
      }
    }
  }
  if (body.sourceDebug.tables)
    for (const auto &event : body.sourceDebug.tables->valueEvents) {
      const auto order = instructionOrders.find(event.point.instruction);
      if (order == instructionOrders.end())
        return failure(body, owner,
                       "source value event has no instruction order");
      if (auto invalid =
              verifyAvailable(event.value, event.point.block, order->second + 1,
                              event.point.instruction))
        return std::move(*invalid);
    }
  if (MirVerificationResult bases = verifyBaseInitializations(body, owner);
      !bases.valid()) {
    return bases;
  }
  if (MirVerificationResult allocations = verifyObjectAllocations(body, owner);
      !allocations.valid()) {
    return allocations;
  }
  if (MirVerificationResult lifecycle =
          verifyMirLifecycleFlow(body, owner, observations);
      !lifecycle.valid()) {
    return lifecycle;
  }
  if (MirVerificationResult initialization =
          verifyMirScalarInitializationFlow(body, owner, observations);
      !initialization.valid()) {
    return initialization;
  }
  if (MirVerificationResult ownership =
          verifyMirOwnershipFlow(body, owner, observations);
      !ownership.valid()) {
    return ownership;
  }
  if (MirVerificationResult ranges = verifyMirRangeIterations(body, owner);
      !ranges.valid()) {
    return ranges;
  }
  auto result =
      verifyMirLoanFlow(body, owner, {}, nullptr, nullptr, {}, observations,
                        program, analysis, reuse, functionKey);
  if (!functionKey.empty() && result.valid())
    reuse->rememberVerifiedFunction(std::move(functionKey));
  return result;
}

MirVerificationResult verifyMirBody(const MirBody &body, std::size_t owner,
                                    mir_detail::VerificationSession *reuse,
                                    const MirProgram *program) {
  return verifyMirBodyImpl(body, owner, nullptr, program, nullptr, reuse);
}

MirVerificationResult verifyMirBody(const MirBody &body, std::size_t owner,
                                    MirCarrierAnalysis &analysis,
                                    mir_detail::VerificationSession *reuse) {
  return verifyMirBodyImpl(body, owner, nullptr, &analysis.program(), &analysis,
                           reuse);
}

static mir_detail::MirExistingPlaceQueryBatch verifyMirBodyWithPlaceQueriesImpl(
    const MirBody &body, std::size_t owner,
    std::span<const mir_detail::MirExistingPlaceQuery> requests,
    std::span<const MirPlaceId> entries = {},
    const MirProgram *program = nullptr) {
  mir_detail::MirExistingPlaceQueryBatch batch;
  if (requests.empty()) {
    batch.verification = verifyMirBody(body, owner, nullptr, program);
    return batch;
  }
  for (const auto &request : requests) {
    const auto *place = body.findPlace(request.place);
    if (!place || place->id != request.place ||
        !validMirDebugPoint(body, request.point)) {
      batch.verification = failure(
          body, owner, "debug place query has a foreign place or program point",
          request.point.block, request.point.instruction);
      for (const auto &query : requests)
        batch.requested.push_back({query, MirDebugReadability::Unknown});
      return batch;
    }
  }
  MirPlaceObservationSink observations(body, requests, entries);
  batch.verification = verifyMirBodyImpl(body, owner, &observations, program);
  observations.finish(batch);
  return batch;
}

mir_detail::MirExistingPlaceQueryBatch
mir_detail::verifyMirBodyWithPlaceQueries(
    const MirBody &body, std::size_t owner,
    std::span<const MirExistingPlaceQuery> requests) {
  return verifyMirBodyWithPlaceQueriesImpl(body, owner, requests);
}

mir_detail::MirExistingPlaceQueryBatch
mir_detail::verifyMirBodyWithPlaceQueries(
    const MirProgram &program, MirBodyAddress address,
    std::span<const MirExistingPlaceQuery> requests) {
  const auto entries = debugEntryPlaces(program, address);
  if (!entries.verification.valid()) {
    MirExistingPlaceQueryBatch batch{.verification = entries.verification};
    for (const auto &request : requests)
      batch.requested.push_back({request, MirDebugReadability::Unknown});
    return batch;
  }
  const auto *body = findMirBody(program, address);
  return verifyMirBodyWithPlaceQueriesImpl(*body, address.owner, requests,
                                           entries.initialized, &program);
}

MirDebugAvailabilityBatch queryMirDebugAvailability(
    const MirProgram &program, MirBodyAddress address,
    std::span<const MirDebugAvailabilityRequest> requests) {
  MirDebugAvailabilityBatch batch;
  for (const auto &request : requests)
    batch.requested.push_back({.request = request});
  const auto *body = findMirBody(program, address);
  if (!body) {
    batch.verification.errors.push_back(
        {.bodyKind = address.kind,
         .owner = address.owner,
         .message = "source-local query has a foreign body"});
    return batch;
  }
  batch.verification = verifyMirSourceDebugStructure(*body, address.owner);
  if (!batch.verification.valid())
    return batch;
  if (requests.empty()) {
    batch.verification = verifyMirBody(*body, address.owner, nullptr, &program);
    return batch;
  }
  if (program.sourceDebugProfile() != SourceDebugProfile::LexicalV1 ||
      !body->sourceDebug.tables) {
    batch.verification =
        failure(*body, address.owner,
                "source-local query requires collected lexical facts");
    return batch;
  }
  const auto &tables = *body->sourceDebug.tables;
  const mir_detail::MirSourceAnchorIndex anchors(*body);
  const auto scopeFor = [&](HirStatementId statement, HirValueId value) {
    const auto *anchor = anchors.find(statement, value);
    return anchor ? anchor->scope : SourceScopeId{0};
  };
  struct PointFacts {
    std::size_t position;
    SourceScopeId scope;
    bool tombstone = false;
  };
  std::map<std::pair<MirBlockId, MirInstructionId>, PointFacts> pointFacts;
  std::map<MirBlockId, SourceScopeId> entryScopes;
  for (const auto &block : body->blocks) {
    auto &entryScope = entryScopes[block.id];
    for (std::size_t i = 0; i < block.instructions.size(); ++i) {
      const auto &instruction = block.instructions[i];
      const auto scope =
          scopeFor(instruction.hirStatement, instruction.hirValue);
      pointFacts.emplace(std::pair{block.id, instruction.id},
                         PointFacts{2 * i + 1, scope, instruction.tombstone});
      if (!entryScope && !instruction.tombstone)
        entryScope = scope;
    }
    pointFacts.emplace(std::pair{block.id, MirInstructionId{0}},
                       PointFacts{2 * block.instructions.size() + 1,
                                  scopeFor(block.terminator.hirStatement,
                                           block.terminator.hirValue)});
  }
  const auto position = [&](MirDebugPoint point) {
    return point.blockEntry
               ? std::size_t{0}
               : pointFacts.at({point.block, point.instruction}).position +
                     point.after;
  };
  std::map<std::pair<SourceLocalId, MirBlockId>, std::size_t> lexicalEnds;
  for (const auto &end : tables.localEnds) {
    const auto at = position(end.point);
    auto [found, inserted] =
        lexicalEnds.emplace(std::pair{end.local, end.point.block}, at);
    if (!inserted)
      found->second = std::min(found->second, at);
  }
  std::vector<mir_detail::MirExistingPlaceQuery> places;
  std::vector<std::size_t> indices;
  for (std::size_t i = 0; i < requests.size(); ++i) {
    const auto &request = requests[i];
    if (!request.local || request.local > tables.locals.size() ||
        !pointFacts.contains(
            {request.point.block, request.point.instruction}) ||
        pointFacts.at({request.point.block, request.point.instruction})
            .tombstone ||
        (request.point.blockEntry &&
         (request.point.instruction || request.point.after)) ||
        (!request.point.instruction && request.point.after)) {
      batch.verification =
          failure(*body, address.owner,
                  "source-local query has a foreign local or point",
                  request.point.block, request.point.instruction);
      return batch;
    }
    const auto &local = tables.locals[request.local - 1];
    if (local.policy == MirSourceLocalPolicy::ExistingPlace) {
      places.push_back({local.place, request.point});
      indices.push_back(i);
    }
  }
  mir_detail::MirDebugEntryPlaces entries;
  if (std::any_of(places.begin(), places.end(), [&](const auto &query) {
        const auto &place = *body->findPlace(query.place);
        return place.root == MirPlaceRootKind::This ||
               place.type.kind == SemanticType::TypePack;
      })) {
    entries = mir_detail::debugEntryPlaces(program, address);
    if (!entries.verification.valid()) {
      batch.verification = std::move(entries.verification);
      return batch;
    }
  }
  const auto observed = verifyMirBodyWithPlaceQueriesImpl(
      *body, address.owner, places, entries.initialized, &program);
  batch.verification = observed.verification;
  if (!batch.verification.valid())
    return batch;
  for (std::size_t i = 0; i < indices.size(); ++i) {
    const auto &fact = observed.requested[i];
    auto &result = batch.requested[indices[i]];
    result.place = fact.request.place;
    result.readability = fact.readability;
    result.reason = fact.reason;
  }
  for (auto &fact : batch.requested) {
    const auto &point = fact.request.point;
    const auto scope =
        point.blockEntry
            ? entryScopes.at(point.block)
            : pointFacts.at({point.block, point.instruction}).scope;
    const auto &local = tables.locals[fact.request.local - 1];
    bool visible = false;
    for (auto ancestor = scope; ancestor;
         ancestor = tables.scopes[ancestor - 1].parent)
      if (ancestor == local.declaration.scope) {
        visible = true;
        break;
      }
    const auto end = lexicalEnds.find({fact.request.local, point.block});
    const bool ended =
        end != lexicalEnds.end() && end->second <= position(point);
    if (ended || (scope && !visible)) {
      fact.readability = MirDebugReadability::Unavailable;
      fact.reason = MirDebugAvailabilityReason::OutOfScope;
    } else if (!scope &&
               !(local.declaration.parameter &&
                 local.declaration.type.kind == SemanticType::TypePack &&
                 !tables.scopes[local.declaration.scope - 1].parent) &&
               fact.readability == MirDebugReadability::DefinitelyReadable) {
      fact.readability = MirDebugReadability::Unknown;
      fact.reason = MirDebugAvailabilityReason::Unproven;
    }
  }
  std::unordered_set<SourceLocalId> requestedLocals;
  for (const auto &request : requests)
    requestedLocals.insert(request.local);
  for (const auto &end : tables.localEnds)
    if (requestedLocals.contains(end.local))
      batch.requiredStops.push_back(end);
  for (const auto &stop : observed.requiredStops)
    for (const auto id : requestedLocals)
      if (tables.locals[id - 1].place == stop.place)
        batch.requiredStops.push_back({id, stop.point});
  const auto key = [](const auto &end) {
    return std::tuple{end.local, end.point.block, end.point.instruction,
                      end.point.after, end.point.blockEntry};
  };
  std::sort(batch.requiredStops.begin(), batch.requiredStops.end(),
            [&](const auto &left, const auto &right) {
              return key(left) < key(right);
            });
  batch.requiredStops.erase(
      std::unique(batch.requiredStops.begin(), batch.requiredStops.end()),
      batch.requiredStops.end());
  return batch;
}

namespace {

enum class MirDefiniteMoveState : std::uint8_t {
  Untouched,
  Moved,
  Retained,
  Invalid,
};

void applyDefiniteMoveEvent(const MirLifecycleEvent &event,
                            MirDropObligationId obligation,
                            MirDefiniteMoveState &state) {
  if (event.source == obligation) {
    state = !event.conditional && (event.kind == MirLifecycleEventKind::Move ||
                                   event.kind == MirLifecycleEventKind::Replace)
                ? MirDefiniteMoveState::Moved
                : MirDefiniteMoveState::Retained;
  }
  if (event.target == obligation) {
    state = MirDefiniteMoveState::Retained;
  }
}

// The obligation's state after the block's instructions before
// `beforeInstruction` (zero means block end), or Untouched when none of them
// names it.
[[nodiscard]] MirDefiniteMoveState
blockDefiniteMove(const MirBlock &block, MirDropObligationId obligation,
                  MirInstructionId beforeInstruction) {
  MirDefiniteMoveState state = MirDefiniteMoveState::Untouched;
  for (const MirInstruction &instruction : block.instructions) {
    if (instruction.tombstone) {
      if (instruction.id == beforeInstruction) {
        return MirDefiniteMoveState::Invalid;
      }
      continue;
    }
    if (instruction.id == beforeInstruction) {
      return state;
    }
    for (const MirLifecycleEvent &event : instruction.lifecycle) {
      applyDefiniteMoveEvent(event, obligation, state);
    }
  }
  return beforeInstruction == 0 ? state : MirDefiniteMoveState::Invalid;
}

} // namespace

bool mirDropFollowsDefiniteMove(const MirBlock &block,
                                MirDropObligationId obligation,
                                MirInstructionId beforeInstruction) {
  return obligation != 0 &&
         blockDefiniteMove(block, obligation, beforeInstruction) ==
             MirDefiniteMoveState::Moved;
}

void MirInvokeContinuations::record(const MirBlock &block) {
  const std::vector<MirBlockId> outgoing = successors(block.terminator);
  for (const MirBlockId successor : outgoing) {
    if (successor == 0) {
      continue;
    }
    if (successor > incomingEdges.size()) {
      incomingEdges.resize(successor, 0);
      invoker.resize(successor, 0);
      successEdge.resize(successor, false);
    }
    const std::size_t index = successor - 1;
    const bool invoke = block.terminator.kind == MirTerminatorKind::Invoke;
    if (block.terminator.kind == MirTerminatorKind::ContinueFailure)
      continuing[successor].push_back(block.id);
    if (++incomingEdges[index] == 1 && invoke) {
      invoker[index] = block.id;
      successEdge[index] = block.terminator.target == successor;
    } else {
      invoker[index] = 0;
      successEdge[index] = false;
    }
  }
}

MirInvokeContinuations mirInvokeContinuations(const MirBody &body) {
  MirInvokeContinuations continuations;
  continuations.incomingEdges.assign(body.blocks.size(), 0);
  continuations.invoker.assign(body.blocks.size(), 0);
  continuations.successEdge.assign(body.blocks.size(), false);
  for (const MirBlock &block : body.blocks) {
    continuations.record(block);
  }
  return continuations;
}

bool mirDropFollowsDefiniteMove(const MirBody &body,
                                const MirInvokeContinuations &continuations,
                                const MirBlock &block,
                                MirDropObligationId obligation,
                                MirInstructionId beforeInstruction) {
  if (obligation == 0) {
    return false;
  }
  const MirDefiniteMoveState here =
      blockDefiniteMove(block, obligation, beforeInstruction);
  if (here != MirDefiniteMoveState::Untouched)
    return here == MirDefiniteMoveState::Moved;
  // An untouched invoke continuation inherits the state at the end of its
  // invoke. Lowering creates each continuation with that single edge, so the
  // answer is the same on a partial and a complete CFG. Any other block may
  // still become a merge or loop header and ends the proof. Instructions
  // apply on both edges; an invoke's success lifecycle applies only on its
  // success edge, as in lifecycle verification.
  //
  // Lowering joins the cleanup of several failures once the rest of the body
  // is complete. The entry of their shared cleanup has no other edges, and
  // inherits a state that they all have.
  std::unordered_set<MirBlockId> visited{block.id};
  std::vector<const MirBlock *> untouched{&block};
  bool moved = false;
  while (!untouched.empty()) {
    const MirBlock *current = untouched.back();
    untouched.pop_back();
    const std::size_t index = current->id - 1;
    if (current->id == body.entry || index >= continuations.invoker.size()) {
      return false;
    }
    const auto inherits = [&](MirBlockId id, bool success) {
      const MirBlock *predecessor = body.findBlock(id);
      if (predecessor == nullptr) {
        return false;
      }
      MirDefiniteMoveState state =
          blockDefiniteMove(*predecessor, obligation, 0);
      if (success) {
        for (const MirLifecycleEvent &event :
             predecessor->terminator.successLifecycle) {
          applyDefiniteMoveEvent(event, obligation, state);
        }
      }
      if (state == MirDefiniteMoveState::Untouched) {
        if (visited.insert(id).second)
          untouched.push_back(predecessor);
        return true;
      }
      moved = true;
      return state == MirDefiniteMoveState::Moved;
    };
    if (const MirBlockId invoker = continuations.invoker[index]) {
      if (!inherits(invoker, continuations.successEdge[index]))
        return false;
      continue;
    }
    const auto joined = continuations.continuing.find(current->id);
    if (joined == continuations.continuing.end() ||
        joined->second.size() != continuations.incomingEdges[index] ||
        !std::ranges::all_of(joined->second, [&](MirBlockId id) {
          return inherits(id, false);
        })) {
      return false;
    }
  }
  return moved;
}

bool isMirDeclarationOnlyFieldInitialization(
    const MirClassInstance &owner, const MirBody &body,
    const MirInstruction &instruction) {
  if (&body != &owner.fieldInitializers ||
      body.kind != MirBodyKind::FieldInitializers ||
      instruction.kind != MirInstructionKind::Initialize ||
      instruction.tombstone || !instruction.destination || instruction.result ||
      instruction.hirStatement == 0 || instruction.hirValue != 0 ||
      instruction.constructorInitializer != 0 ||
      !instruction.operands.empty() || instruction.loan ||
      !instruction.definedFailure.empty() || !instruction.lifecycle.empty() ||
      instruction.ownership || instruction.preparedParameterDrop ||
      instruction.successResultDrop || instruction.receiver ||
      instruction.operation != MirOperation::None)
    return false;
  const auto *place = body.findPlace(*instruction.destination);
  if (!place || place->root != MirPlaceRootKind::Binding ||
      !place->projections.empty() || place->type != instruction.info.type ||
      place->access != instruction.info.access ||
      instruction.info.category != ValueCategory::Place)
    return false;
  return std::any_of(owner.declaredFields.begin(), owner.declaredFields.end(),
                     [&](const auto &field) {
                       return field.field == place->binding &&
                              field.symbol == place->symbol &&
                              field.type == place->type &&
                              field.access == place->access;
                     });
}

bool mirDropFollowsDefiniteMove(const MirBody &body, const MirBlock &block,
                                MirDropObligationId obligation,
                                MirInstructionId beforeInstruction) {
  return mirDropFollowsDefiniteMove(body, mirInvokeContinuations(body), block,
                                    obligation, beforeInstruction);
}

} // namespace lang
