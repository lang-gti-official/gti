#include "gti/lowered_program_builder.h"
#include "gti/application_functions.h"
#include "gti/mir_effects.h"
#include "gti/mir_verifier.h"
#include "gti/native_region_proof.h"
#include "gti/support.h"

#include "gti/ast.h"
#include "gti/failure_metadata.h"
#include "gti/hir.h"
#include "gti/lowered_program_printer.h"
#include "gti/semantic_model.h"
#include "gti/source_graph.h"
#include "lowered_program_closure.h"
#include "lowered_program_source_debug.h"
#include "mir_source_debug.h"
#include "mir_verification_support.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace lang {
namespace {

std::optional<ConstantValue>
declarationDefault(const VariableDecl &declaration, const BindingInfo &binding,
                   const SemanticModel &semantics) {
  const auto *expression = declaration.initializer().get();
  if (!expression)
    return std::nullopt;
  if (auto value = semantics.findConstant(*expression))
    return convertConstantToType(*value, binding.type).value;
  if (const auto *qualified = exprAs<QualifiedName>(expression)) {
    if (const auto *enumerator = semantics.findEnumerator(*qualified)) {
      const auto *owner = semantics.findEnumType(enumerator->owner);
      if (owner && !owner->payload && enumerator->type == binding.type)
        if (const auto domain = constantIntegerDomain(owner->underlyingType))
          return ConstantEnum{
              enumerator->owner,
              makeConstantInteger({.negative = enumerator->value.negative,
                                   .magnitude = enumerator->value.magnitude},
                                  *domain)};
    }
  }
  // Literal defaults already have resolved types. Reuse the shared literal
  // conversion kernel; this is deliberately not another expression evaluator.
  if (const auto *literal = exprAs<LiteralExpr>(expression)) {
    auto value = evaluateConstantLiteral(literal->value(),
                                         constantIntegerDomain(binding.type));
    if (value.value)
      return convertConstantToType(*value.value, binding.type).value;
  }
  if (const auto *unary = exprAs<Unary>(expression);
      unary && unary->oper().kind == TokenKind::MINUS) {
    if (const auto *literal = exprAs<LiteralExpr>(unary->right().get())) {
      if (const auto *magnitude =
              std::get_if<std::uint64_t>(&literal->value())) {
        if (const auto domain = constantIntegerDomain(binding.type))
          return convertConstantToType(
                     makeConstantInteger(
                         {.negative = true, .magnitude = *magnitude}, *domain),
                     binding.type)
              .value;
      }
      auto value = evaluateConstantLiteral(literal->value());
      if (value.value) {
        auto negative =
            evaluateConstantUnary(TokenKind::MINUS, *value.value,
                                  constantIntegerDomain(binding.type));
        if (negative.value)
          return convertConstantToType(*negative.value, binding.type).value;
      }
    }
  }
  return std::nullopt;
}

// The lowered contract carries dispatch selections in its own identities,
// which number instances exactly as HIR does.
std::vector<LoweredVirtualDispatch>
loweredVirtualDispatch(const std::vector<HirVirtualDispatch> &selections) {
  std::vector<LoweredVirtualDispatch> result;
  result.reserve(selections.size());
  for (const auto &selection : selections)
    result.push_back({.root = selection.root,
                      .target = selection.target,
                      .rootOwner = selection.rootOwner,
                      .targetOwner = selection.targetOwner,
                      .rootPath = selection.rootPath,
                      .targetPath = selection.targetPath});
  return result;
}

using lowered_detail::addIssue;
using lowered_detail::bodyRole;
using lowered_detail::constructionSeal;
using lowered_detail::DerivedGeneratedGraph;
using lowered_detail::deriveGeneratedGraph;
using lowered_detail::findBody;
using lowered_detail::findDeclaration;

[[nodiscard]] const HirBody *debugHirBody(const HirProgram &hir,
                                          MirBodyAddress address) {
  switch (address.kind) {
  case MirBodyKind::ThreadLocalInitializer:
    for (const auto &storage : hir.threadLocalStorage())
      if (storage.symbol == address.owner)
        return &storage.initializer;
    return nullptr;
  case MirBodyKind::Module:
    return &hir.module();
  case MirBodyKind::Function:
    if (const auto *instance = hir.findFunctionInstance(address.owner))
      return &instance->body;
    break;
  case MirBodyKind::Constructor:
    if (const auto *instance = hir.findConstructorInstance(address.owner))
      return &instance->body;
    break;
  case MirBodyKind::Destructor:
    if (const auto *instance = hir.findDestructorInstance(address.owner))
      return &instance->body;
    break;
  case MirBodyKind::Lambda:
    if (const auto *instance = hir.findLambda(address.owner))
      return &instance->body;
    break;
  case MirBodyKind::FieldInitializers:
  case MirBodyKind::StaticFieldInitializers:
    if (address.owner != 0 && address.owner <= hir.classInstances().size()) {
      const auto &instance = hir.classInstances()[address.owner - 1];
      return address.kind == MirBodyKind::FieldInitializers
                 ? &instance.fieldInitializers
                 : &instance.staticFieldInitializers;
    }
    break;
  case MirBodyKind::HostedStartup:
    break;
  }
  return nullptr;
}

[[nodiscard]] std::vector<LoweredSourceLocation>
captureSourceLocations(const MirBody &mir) {
  std::vector<LoweredSourceLocation> result;
  if (!mir.sourceDebug.tables)
    return result;
  const mir_detail::MirSourceAnchorIndex anchors(mir);
  const auto source = [&](HirStatementId statement,
                          HirValueId value) -> const SourceDebugAnchor * {
    return anchors.find(statement, value, true);
  };
  for (const MirBlock &block : mir.blocks) {
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.tombstone)
        continue;
      // Ownership/failure routing and transport scaffolding do not acquire a
      // user statement merely because they retain a provenance identity.
      switch (instruction.kind) {
      case MirInstructionKind::Compute:
      case MirInstructionKind::Load:
      case MirInstructionKind::Initialize:
      case MirInstructionKind::Assign:
      case MirInstructionKind::Modify:
      case MirInstructionKind::Call:
      case MirInstructionKind::Construct:
        if (const SourceDebugAnchor *anchor =
                source(instruction.hirStatement, instruction.hirValue))
          result.push_back(
              {block.id, instruction.id, anchor->source, anchor->scope});
        break;
      default:
        break;
      }
    }
    const MirTerminator &terminator = block.terminator;
    if (terminator.kind == MirTerminatorKind::Return ||
        terminator.kind == MirTerminatorKind::Branch ||
        terminator.kind == MirTerminatorKind::Switch ||
        terminator.kind == MirTerminatorKind::Invoke) {
      if (const SourceDebugAnchor *anchor =
              source(terminator.hirStatement, terminator.hirValue))
        result.push_back({block.id, 0, anchor->source, anchor->scope});
    }
  }
  return result;
}

[[nodiscard]] LoweredBodyDefinitionKind
bodyDefinition(MirDefinitionKind definition) {
  switch (definition) {
  case MirDefinitionKind::Source:
    return LoweredBodyDefinitionKind::Source;
  case MirDefinitionKind::RuntimeBinding:
    return LoweredBodyDefinitionKind::RuntimeBinding;
  case MirDefinitionKind::Declaration:
    return LoweredBodyDefinitionKind::Declaration;
  }
  return LoweredBodyDefinitionKind::Count;
}

[[nodiscard]] const HirClassInstance *findHirClass(const HirProgram &hir,
                                                   std::size_t id) {
  return id == 0 || id > hir.classInstances().size()
             ? nullptr
             : &hir.classInstances()[id - 1];
}

[[nodiscard]] SourceSpan bodySource(const HirProgram &hir,
                                    MirBodyAddress address) {
  switch (address.kind) {
  case MirBodyKind::Module:
    return {};
  case MirBodyKind::ThreadLocalInitializer:
    for (const auto &storage : hir.threadLocalStorage())
      if (storage.symbol == address.owner && storage.source != nullptr)
        return tokenSpan(storage.source->name());
    return {};
  case MirBodyKind::FieldInitializers:
  case MirBodyKind::StaticFieldInitializers:
    if (const HirClassInstance *instance = findHirClass(hir, address.owner);
        instance != nullptr && instance->source != nullptr) {
      return tokenSpan(instance->source->name());
    }
    return {};
  case MirBodyKind::Function:
    if (const HirFunctionInstance *instance =
            hir.findFunctionInstance(address.owner);
        instance != nullptr && instance->source != nullptr) {
      return tokenSpan(instance->source->name());
    }
    return {};
  case MirBodyKind::Constructor:
    if (const HirConstructorInstance *instance =
            hir.findConstructorInstance(address.owner);
        instance != nullptr) {
      if (instance->source != nullptr)
        return tokenSpan(instance->source->name());
      if (instance->generatedDefault) {
        const auto *owner = findHirClass(hir, instance->owner);
        if (owner != nullptr && owner->source != nullptr)
          return tokenSpan(owner->source->name());
      }
    }
    return {};
  case MirBodyKind::Destructor:
    if (const HirDestructorInstance *instance =
            hir.findDestructorInstance(address.owner);
        instance != nullptr && instance->source != nullptr) {
      return tokenSpan(instance->source->tilde());
    }
    return {};
  case MirBodyKind::Lambda:
    if (const HirLambda *instance = hir.findLambda(address.owner);
        instance != nullptr && instance->source != nullptr) {
      return tokenSpan(instance->source->bracket());
    }
    return {};
  case MirBodyKind::HostedStartup:
    if (const HirFunctionInstance *instance =
            hir.findFunctionInstance(address.owner);
        instance != nullptr && instance->source != nullptr) {
      return tokenSpan(instance->source->name());
    }
    return {};
  }
  return {};
}

[[nodiscard]] std::optional<LoweredBodyIdentity>
captureBodyIdentity(const MirProgram &mir, const HirProgram &hir,
                    MirBodyAddress address) {
  const MirBody *body = findMirBody(mir, address);
  if (body == nullptr || body->kind != address.kind) {
    return std::nullopt;
  }
  LoweredBodyIdentity result{.address = address,
                             .placeDomain = body->placeDomain,
                             .source = bodySource(hir, address)};
  switch (address.kind) {
  case MirBodyKind::ThreadLocalInitializer:
    if (const auto *storage = mir.findThreadLocalStorage(address.owner);
        storage != nullptr && &storage->initializer == body) {
      result.definition = LoweredBodyDefinitionKind::Source;
      result.declaration = storage->symbol;
      return result;
    }
    return std::nullopt;
  case MirBodyKind::Module:
    return address.owner == 0 ? std::optional{std::move(result)} : std::nullopt;
  case MirBodyKind::FieldInitializers:
  case MirBodyKind::StaticFieldInitializers: {
    const MirClassInstance *instance = mir.findClassInstance(address.owner);
    if (instance == nullptr || instance->id != address.owner) {
      return std::nullopt;
    }
    result.declaration = instance->declaration;
    result.concreteOwner = instance->id;
    return result;
  }
  case MirBodyKind::Function: {
    const MirFunctionInstance *instance =
        mir.findFunctionInstance(address.owner);
    if (instance == nullptr || instance->id != address.owner) {
      return std::nullopt;
    }
    result.definition = bodyDefinition(instance->definitionKind);
    result.declaration = instance->declaration;
    result.concreteOwner = instance->owner.value_or(0);
    return result.definition == LoweredBodyDefinitionKind::Count
               ? std::nullopt
               : std::optional{std::move(result)};
  }
  case MirBodyKind::Constructor: {
    const MirConstructorInstance *instance =
        mir.findConstructorInstance(address.owner);
    const HirConstructorInstance *source =
        hir.findConstructorInstance(address.owner);
    if (instance == nullptr || source == nullptr ||
        instance->id != address.owner) {
      return std::nullopt;
    }
    result.definition = bodyDefinition(instance->definitionKind);
    result.declaration = source->declaration;
    result.concreteOwner = instance->owner;
    return result.definition == LoweredBodyDefinitionKind::Count
               ? std::nullopt
               : std::optional{std::move(result)};
  }
  case MirBodyKind::Destructor: {
    const MirDestructorInstance *instance =
        mir.findDestructorInstance(address.owner);
    if (instance == nullptr || instance->id != address.owner) {
      return std::nullopt;
    }
    result.definition = bodyDefinition(instance->definitionKind);
    result.concreteOwner = instance->owner;
    return result.definition == LoweredBodyDefinitionKind::Count
               ? std::nullopt
               : std::optional{std::move(result)};
  }
  case MirBodyKind::Lambda: {
    const MirLambdaInstance *instance = mir.findLambda(address.owner);
    if (instance == nullptr || instance->id != address.owner) {
      return std::nullopt;
    }
    result.definition = LoweredBodyDefinitionKind::Source;
    result.declaration = instance->declaration;
    return result;
  }
  case MirBodyKind::HostedStartup: {
    const std::optional<MirHostedStartupPlan> &startup =
        mir.hostedStartupPlan();
    if (!startup || address.owner != startup->entry ||
        mir.hostedStartup() != body) {
      return std::nullopt;
    }
    const MirFunctionInstance *entry = mir.findFunctionInstance(startup->entry);
    if (entry == nullptr || entry->entryKind == ProgramEntryKind::None) {
      return std::nullopt;
    }
    result.definition = LoweredBodyDefinitionKind::CompilerGenerated;
    result.declaration = entry->declaration;
    result.concreteOwner = entry->id;
    return result;
  }
  }
  return std::nullopt;
}

[[nodiscard]] std::vector<std::string> lowerNamePath(const NamePath &path) {
  std::vector<std::string> result;
  result.reserve(path.segments.size());
  for (const Token &segment : path.segments) {
    result.push_back(segment.lexeme);
  }
  return result;
}

[[nodiscard]] std::vector<LoweredGenericParameter>
lowerGenericParameters(const std::vector<GenericParameterInfo> &parameters) {
  std::vector<LoweredGenericParameter> result;
  result.reserve(parameters.size());
  for (const GenericParameterInfo &parameter : parameters) {
    result.push_back(
        {.id = parameter.id,
         .name = parameter.name.lexeme,
         .pack = parameter.pack,
         .value = parameter.value,
         .constraints = parameter.constraints,
         .constraintName = parameter.constraintName
                               ? lowerNamePath(*parameter.constraintName)
                               : std::vector<std::string>{},
         .constraintConcept = parameter.conceptId,
         .typeArgumentPath = parameter.typeArgumentPath});
  }
  return result;
}

[[nodiscard]] std::vector<LoweredConceptRequirement>
lowerRequirements(const std::vector<AppliedConceptRequirement> &requirements) {
  std::vector<LoweredConceptRequirement> result;
  result.reserve(requirements.size());
  for (const AppliedConceptRequirement &requirement : requirements) {
    LoweredConceptRequirement lowered{.conceptId = requirement.conceptId,
                                      .arguments = requirement.arguments};
    if (requirement.syntax) {
      lowered.source = tokenSpan(requirement.syntax->name.last());
      if (requirement.syntax->predicate) {
        lowered.kind = LoweredRequirementKind::Predicate;
      } else if (const auto &query = requirement.syntax->memberRequirement) {
        lowered.source = tokenSpan(query->keyword());
        lowered.requiresUnsafe = query->unsafeKeyword().has_value();
        if (query->isExpressionRequirement()) {
          lowered.kind = LoweredRequirementKind::Expression;
          lowered.expressionParameterCount = query->parameters().size();
          lowered.resultArgument = query->parameters().size();
          if (query->inferredResult()) {
            lowered.kind = LoweredRequirementKind::InferredExpression;
            if (query->borrowedFrom())
              lowered.inferredResultAccess = query->result().referenceMutability
                                                 ? AccessMode::Mutable
                                                 : AccessMode::ReadOnly;
          }
          if (const auto *loop =
                  stmtAs<RangeForStmt>(query->iteration().get())) {
            lowered.kind = LoweredRequirementKind::Iteration;
            lowered.mutableReceiver =
                loop->bindingMutability() == Mutability::Mutable &&
                loop->bindingType().reference.has_value();
          }
          if (query->borrowedFrom()) {
            for (std::size_t index = 0; index < query->bindings().size();
                 ++index)
              if (query->bindings()[index].lexeme ==
                  query->borrowedFrom()->lexeme)
                lowered.resultOriginParameter = index;
          }
        } else {
          lowered.kind = LoweredRequirementKind::Member;
          lowered.memberName = query->member().lexeme;
          lowered.mutableReceiver =
              query->receiver().referenceMutability.has_value();
        }
      }
    }
    result.push_back(std::move(lowered));
  }
  return result;
}

[[nodiscard]] std::vector<LoweredConstraintExpressionNode>
lowerRequirementExpression(
    const std::vector<AppliedConceptRequirement> &requirements) {
  const auto found =
      std::find_if(requirements.begin(), requirements.end(),
                   [](const AppliedConceptRequirement &requirement) {
                     return requirement.expression != nullptr;
                   });
  if (found == requirements.end()) {
    return {};
  }
  std::vector<LoweredConstraintExpressionNode> result;
  result.reserve(found->expression->nodes.size());
  for (const ConstraintExpressionNode &node : found->expression->nodes) {
    result.push_back({.kind = node.kind,
                      .application = node.application,
                      .left = node.left,
                      .right = node.right});
  }
  return result;
}

[[nodiscard]] std::size_t lowerRequirementRoot(
    const std::vector<AppliedConceptRequirement> &requirements) {
  const auto found =
      std::find_if(requirements.begin(), requirements.end(),
                   [](const AppliedConceptRequirement &requirement) {
                     return requirement.expression != nullptr;
                   });
  return found == requirements.end() ? ConstraintExpressionNode::invalidIndex
                                     : found->expression->root;
}

[[nodiscard]] std::vector<LoweredParameter>
lowerParameters(const std::vector<Parameter> &parameters,
                const std::vector<SemanticType> &types,
                const SemanticModel &semantics) {
  std::vector<LoweredParameter> result;
  result.reserve(parameters.size());
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    const Parameter &parameter = parameters[index];
    const BindingInfo *binding = semantics.findBinding(parameter);
    result.push_back(
        {.symbol = binding == nullptr ? 0 : binding->symbol,
         .name = parameter.name.lexeme,
         .type = index < types.size() ? types[index] : SemanticType::Unknown,
         .access = binding == nullptr ? AccessMode::ReadOnly : binding->access,
         .mutability = parameter.mutability,
         .pack = parameter.pack.has_value(),
         .hasDefault = parameter.hasDefault(),
         .explicitlyMoved = binding != nullptr && binding->explicitlyMoved,
         .source = tokenSpan(parameter.name)});
  }
  return result;
}

[[nodiscard]] std::vector<LoweredParameter>
lowerLambdaParameters(const HirLambda &lambda) {
  std::vector<LoweredParameter> result;
  if (!lambda.source) {
    // Only declared, from the record of the last build.
    for (const auto &binding : lambda.body.bindings)
      result.push_back({.symbol = binding.info.symbol,
                        .type = binding.info.type,
                        .access = binding.info.access});
    return result;
  }
  const auto &parameters = lambda.source->parameters();
  result.reserve(parameters.size());
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    const auto &parameter = parameters[index];
    const auto binding =
        std::find_if(lambda.body.bindings.begin(), lambda.body.bindings.end(),
                     [&](const HirBinding &candidate) {
                       return index < lambda.parameterBindings.size() &&
                              candidate.id == lambda.parameterBindings[index] &&
                              candidate.parameter == &parameter;
                     });
    // Preserve the lexical binding's concrete pack, including an empty pack.
    // The flattened function signature is a separate ABI contract; indexing
    // it with lexical parameter positions drops tails or invents Unknown.
    const auto *info =
        binding == lambda.body.bindings.end() ? nullptr : &binding->info;
    result.push_back({.symbol = info ? info->symbol : 0,
                      .name = parameter.name.lexeme,
                      .type = info ? info->type : SemanticType::Unknown,
                      .access = info ? info->access : AccessMode::ReadOnly,
                      .mutability = parameter.mutability,
                      .pack = parameter.pack.has_value(),
                      .hasDefault = parameter.hasDefault(),
                      .explicitlyMoved = info && info->explicitlyMoved,
                      .source = tokenSpan(parameter.name)});
  }
  return result;
}

[[nodiscard]] std::vector<LoweredCallableParameter> lowerCallableParameters(
    const std::vector<CallableParameterContract> &parameters) {
  std::vector<LoweredCallableParameter> result;
  result.reserve(parameters.size());
  for (const CallableParameterContract &parameter : parameters) {
    LoweredCallableParameter lowered{
        .parameterIndex = parameter.parameterIndex,
        .genericParameter = parameter.genericParameter,
        .callableType = parameter.callableType,
        .access = parameter.access,
        .boundary = parameter.boundary,
        .ownedTransport = parameter.ownedTransport};
    lowered.signatures.reserve(parameter.signatures.size());
    for (const CallableSignatureRequirement &signature : parameter.signatures) {
      lowered.signatures.push_back({.returnType = signature.returnType,
                                    .parameterTypes = signature.parameterTypes,
                                    .capability = signature.capability});
    }
    lowered.forwardings.reserve(parameter.forwardings.size());
    for (const CallableForwardingRequirement &forwarding :
         parameter.forwardings) {
      lowered.forwardings.push_back(
          {.function = forwarding.function,
           .parameterIndex = forwarding.parameterIndex});
    }
    result.push_back(std::move(lowered));
  }
  return result;
}

[[nodiscard]] std::optional<MirCAbiRecordLayout>
lowerCAbiLayout(const ClassTypeInfo &info, const SemanticModel &semantics) {
  if (!info.cAbiLayout) {
    return std::nullopt;
  }
  MirCAbiRecordLayout result{.sizeBytes = info.cAbiLayout->sizeBytes,
                             .abiAlignmentBytes =
                                 info.cAbiLayout->abiAlignmentBytes};
  result.fields.reserve(info.cAbiLayout->fields.size());
  for (const CAbiRecordFieldLayout &field : info.cAbiLayout->fields) {
    const BindingInfo *binding =
        field.declaration == nullptr
            ? nullptr
            : semantics.findBinding(*field.declaration);
    result.fields.push_back({.field = binding == nullptr ? 0 : binding->symbol,
                             .type = field.type,
                             .offsetBytes = field.offsetBytes,
                             .sizeBytes = field.sizeBytes,
                             .abiAlignmentBytes = field.abiAlignmentBytes});
  }
  return result;
}

[[nodiscard]] std::optional<MirUnionLayout>
lowerUnionLayout(const ClassTypeInfo &info, const SemanticModel &semantics) {
  if (!info.unionLayout) {
    return std::nullopt;
  }
  MirUnionLayout result{.sizeBytes = info.unionLayout->sizeBytes,
                        .abiAlignmentBytes =
                            info.unionLayout->abiAlignmentBytes};
  result.fields.reserve(info.unionLayout->fields.size());
  for (const UnionFieldLayout &field : info.unionLayout->fields) {
    const BindingInfo *binding =
        field.declaration == nullptr
            ? nullptr
            : semantics.findBinding(*field.declaration);
    result.fields.push_back({.field = binding == nullptr ? 0 : binding->symbol,
                             .type = field.type,
                             .sizeBytes = field.sizeBytes,
                             .abiAlignmentBytes = field.abiAlignmentBytes});
  }
  return result;
}

[[nodiscard]] AccessModifier baseAccess(const ClassDecl &declaration,
                                        std::size_t index) {
  if (index >= declaration.bases().size() ||
      !declaration.bases()[index].access) {
    return AccessModifier::Public;
  }
  return declaration.bases()[index].access->kind == TokenKind::PRIVATE
             ? AccessModifier::Private
             : AccessModifier::Public;
}

class DeclarationCollector final {
public:
  DeclarationCollector(const SemanticModel &semantics, const TargetInfo &target,
                       const HirProgram &hir)
      : semantics_(semantics), target_(target), hir_(hir) {
    // Intrinsics have no executable function instance. Their selected source
    // declaration still belongs to the sealed inventory when a reachable HIR
    // call carries its semantic control contract.
    const auto retainContracts = [&](const HirBody &body) {
      for (const auto &value : body.values)
        if (value.intrinsicCallContractProof)
          functions_.insert(
              value.intrinsicCallContractProof->contract().declaration());
    };
    retainContracts(hir.module());
    for (const HirClassInstance &instance : hir.classInstances()) {
      classes_.insert(instance.declaration);
      retainContracts(instance.fieldInitializers);
      retainContracts(instance.staticFieldInitializers);
    }
    for (const HirFunctionInstance &instance : hir.functionInstances()) {
      functions_.insert(instance.declaration);
      retainContracts(instance.body);
    }
    for (const HirConstructorInstance &instance : hir.constructorInstances()) {
      constructors_.insert(instance.declaration);
      retainContracts(instance.body);
    }
    for (const auto &instance : hir.destructorInstances())
      retainContracts(instance.body);
    for (const auto &instance : hir.lambdaInstances())
      retainContracts(instance.body);
    for (const auto &storage : hir.threadLocalStorage())
      retainContracts(storage.initializer);
  }

  [[nodiscard]] std::vector<LoweredDeclaration>
  collect(const StmtList &declarations) {
    collectList(declarations, 0, 0, {});
    return std::move(result_);
  }

private:
  void retainSourceMembers(LoweredClassDeclaration &record,
                           const StmtList &members) const {
    for (const auto &member : members) {
      if (!member)
        continue;
      if (const auto *conditional = stmtAs<ConditionalStmt>(member.get())) {
        if (const auto *active = conditional->activeBranch(target_))
          retainSourceMembers(record, *active);
      } else if (const auto *group =
                     stmtAs<MutableFieldGroupDecl>(member.get())) {
        retainSourceMembers(record, group->members());
      } else if (const auto *constructor =
                     stmtAs<ConstructorDecl>(member.get())) {
        const auto *info = semantics_.findConstructor(*constructor);
        if (info && info->kind == ConstructorKind::Ordinary &&
            info->parameterTypes.empty() && info->genericParameters.empty() &&
            info->requirements.empty() && !constructor->requiresClause() &&
            !info->constexprConstructor && !info->requiresUnsafe &&
            !info->compilerPrivate && !info->borrowParameter &&
            constructor->specifier() &&
            constructor->specifier()->kind ==
                SpecialMemberSpecifierKind::Defaulted &&
            !record.defaultedDefaultAccess)
          record.defaultedDefaultAccess = info->access;
        else
          record.declaresOtherConstructors = true;
      } else if (stmtAs<FunctionDecl>(member.get())) {
        record.declaresMemberFunctions = true;
      } else if (stmtAs<DestructorDecl>(member.get())) {
        record.declaresDestructor = true;
      } else if (!stmtAs<VariableDecl>(member.get()) &&
                 !stmtAs<AccessSpecifierDecl>(member.get()) &&
                 !stmtAs<StaticAssertDecl>(member.get()) &&
                 !stmtAs<EmptyStmt>(member.get())) {
        record.declaresNestedTypes = true;
      }
    }
  }

  [[nodiscard]] bool nonGenericClass(ClassId id) const {
    const ClassTypeInfo *owner = semantics_.findClassType(id);
    return owner != nullptr && owner->genericParameters.empty();
  }

  // A non-generic class, function, or constructor has exactly one possible
  // concrete instance. Without one, HIR discovery from the program roots did
  // not reach it, so no executable code can use it and it is not lowered.
  // Generic declarations remain: retained templates can mention them.
  [[nodiscard]] bool
  unreachableConcreteDeclaration(const Stmt &statement) const {
    if (const auto *declaration = stmtAs<ClassDecl>(&statement)) {
      const ClassTypeInfo *info = semantics_.findClassType(*declaration);
      return info != nullptr && info->genericParameters.empty() &&
             !classes_.contains(info->id);
    }
    if (const auto *declaration = stmtAs<FunctionDecl>(&statement)) {
      const FunctionInfo *info = semantics_.findFunction(*declaration);
      return info != nullptr && info->genericParameters.empty() &&
             (info->ownerClass == 0 || nonGenericClass(info->ownerClass)) &&
             !functions_.contains(info->id);
    }
    if (const auto *declaration = stmtAs<ConstructorDecl>(&statement)) {
      const ConstructorInfo *info = semantics_.findConstructor(*declaration);
      return info != nullptr && info->genericParameters.empty() &&
             nonGenericClass(info->owner) && !constructors_.contains(info->id);
    }
    return false;
  }

  void collectList(const StmtList &statements, LoweredDeclarationId parent,
                   ClassId ownerClass,
                   const std::vector<std::string> &namespaceScope,
                   bool inheritedExport = false) {
    for (const StmtPtr &statement : statements) {
      if (statement != nullptr) {
        collectStatement(*statement, parent, ownerClass, namespaceScope,
                         inheritedExport);
      }
    }
  }

  void collectStatement(const Stmt &statement, LoweredDeclarationId parent,
                        ClassId ownerClass,
                        const std::vector<std::string> &namespaceScope,
                        bool inheritedExport = false) {
    // A separate body contributes executable syntax to its semantic canonical
    // declaration, never a second backend declaration with the same identity.
    if (const auto *definition = stmtAs<FunctionDecl>(&statement)) {
      const auto *info = semantics_.findFunction(*definition);
      if (info != nullptr && info->declaration != definition)
        return;
    }
    if (const auto *conditional = stmtAs<ConditionalStmt>(&statement)) {
      if (const StmtList *active = conditional->activeBranch(target_)) {
        collectList(*active, parent, ownerClass, namespaceScope,
                    inheritedExport);
      }
      return;
    }
    if (const auto *group = stmtAs<MutableFieldGroupDecl>(&statement)) {
      collectList(group->members(), parent, ownerClass, namespaceScope,
                  inheritedExport);
      return;
    }
    if (stmtAs<StaticAssertDecl>(&statement) != nullptr ||
        unreachableConcreteDeclaration(statement)) {
      return;
    }
    if (const auto *declaration = stmtAs<EnumDecl>(&statement)) {
      const EnumTypeInfo *primary = semantics_.findEnumType(*declaration);
      for (const HirEnum &instance : hir_.enumDeclarations()) {
        if (instance.source != declaration || primary == nullptr)
          continue;
        LoweredDeclaration row;
        row.id = result_.size() + 1;
        row.parent = parent;
        row.ownerClass = ownerClass;
        row.ordinal = ++nextOrdinal_[parent];
        row.namespaceScope = namespaceScope;
        row.kind = LoweredDeclarationKind::Enum;
        row.name = declaration->name().lexeme;
        row.source = tokenSpan(declaration->name());
        row.semanticIdentity = instance.declaration;
        LoweredEnumDeclaration payload{
            .explicitlyExported =
                inheritedExport || declaration->exportKeyword().has_value(),
            .id = instance.declaration,
            .type = instance.type,
            .sourceUnit = instance.sourceUnit,
            .qualifiedName = instance.qualifiedName,
            .genericParameters =
                lowerGenericParameters(primary->genericParameters),
            .underlyingType = instance.underlyingType,
            .traits = instance.traits,
            .requiresActiveCleanup = instance.requiresActiveCleanup,
            .payload = instance.payload,
            .compilerPrivate = primary->compilerPrivate};
        for (const HirEnumerator &variant : instance.enumerators) {
          payload.enumerators.push_back(
              {.name = variant.source->name.lexeme,
               .value = variant.value,
               .variantIndex = variant.variantIndex,
               .payloadTypes = variant.payloadTypes,
               .payloadRequiresActiveCleanup =
                   variant.payloadRequiresActiveCleanup,
               .source = tokenSpan(variant.source->name)});
        }
        row.payload = std::move(payload);
        result_.push_back(std::move(row));
      }
      return;
    }

    LoweredDeclaration row;
    row.id = result_.size() + 1;
    row.parent = parent;
    row.ownerClass = ownerClass;
    row.ordinal = ++nextOrdinal_[parent];
    row.namespaceScope = namespaceScope;

    const StmtList *children = nullptr;
    std::vector<std::string> childNamespace = namespaceScope;
    ClassId childOwner = ownerClass;
    bool childExport = inheritedExport;
    if (const auto *declaration = stmtAs<NamespaceDecl>(&statement)) {
      row.kind = LoweredDeclarationKind::Namespace;
      row.name = declaration->name().lexeme;
      row.source = tokenSpan(declaration->name());
      children = &declaration->declarations();
      childNamespace.push_back(row.name);
      childExport = inheritedExport || declaration->exportKeyword().has_value();
    } else if (const auto *declaration =
                   stmtAs<NamespaceAliasDecl>(&statement)) {
      row.kind = LoweredDeclarationKind::NamespaceAlias;
      row.name = declaration->name().lexeme;
      row.source = tokenSpan(declaration->name());
      row.payload = LoweredNamespaceAliasDeclaration{
          .target = lowerNamePath(declaration->target())};
    } else if (const auto *declaration = stmtAs<TypeAliasDecl>(&statement)) {
      row.kind = LoweredDeclarationKind::TypeAlias;
      row.name = declaration->name().lexeme;
      row.source = tokenSpan(declaration->name());
      row.generic = !declaration->sourceGenericParameters().empty();
      if (const TypeAliasInfo *info = semantics_.findTypeAlias(*declaration)) {
        row.semanticIdentity = info->id;
        row.payload = LoweredTypeAliasDeclaration{
            .sourceUnit = info->sourceUnit,
            .qualifiedName = info->qualifiedName,
            .type = info->type,
            .compilerPrivate = info->compilerPrivate,
            .explicitlyExported =
                inheritedExport || declaration->exportKeyword().has_value()};
      }
    } else if (const auto *declaration = stmtAs<ClassDecl>(&statement)) {
      row.kind = LoweredDeclarationKind::Class;
      row.name = declaration->name().lexeme;
      row.source = tokenSpan(declaration->name());
      row.generic = !declaration->genericParameters().empty();
      if (const ClassTypeInfo *info = semantics_.findClassType(*declaration)) {
        row.generic = !info->genericParameters.empty();
        row.semanticIdentity = info->id;
        // Namespace scope is separate from the lexical class prefix in the
        // semantic qualified name. Nested class ownership is already retained
        // by parent/ownerClass; it must not become a namespace in a backend.
        // A namespace-qualified exact specialization can be written outside
        // that namespace; retain its resolved namespace rather than its AST
        // placement. Only lexical class owners need the enclosing prefix split.
        row.namespaceScope =
            info->enclosingClass == 0 ? info->namespaceScope : namespaceScope;
        childNamespace = row.namespaceScope;
        childOwner = info->id;
        LoweredClassDeclaration payload{
            .explicitlyExported =
                inheritedExport || declaration->exportKeyword().has_value(),
            .id = info->id,
            .sourceUnit = info->sourceUnit,
            .qualifiedName = info->qualifiedName,
            .kind = info->kind,
            .definitionFamilyPrimary = info->definitionFamilyPrimary,
            .exactSpecializationPrimary = info->exactSpecializationPrimary,
            .exactTypeArguments = info->exactTypeArguments,
            .exactValueArguments = info->exactValueArguments,
            .genericParameters =
                lowerGenericParameters(info->genericParameters),
            .genericArgumentPatterns = info->genericArgumentPatterns,
            .virtualDispatch = info->virtualDispatch,
            .traits = info->traits,
            .transferPolicy = info->transferPolicy,
            .sharePolicy = info->sharePolicy,
            .transferCondition = info->transferCondition,
            .shareCondition = info->shareCondition,
            .cAbiLayout = lowerCAbiLayout(*info, semantics_),
            .unionLayout = lowerUnionLayout(*info, semantics_),
            .compilerCapability = info->compilerCapability,
            .forwardDeclaration = declaration->isForwardDeclaration(),
            .abstract = info->abstract,
            .polymorphic = info->polymorphic,
            .cAbiRecord = info->cAbiRecord,
            .cOpaqueHandle = info->cOpaqueHandle,
            .compilerPrivate = info->compilerPrivate,
            .reflectPrivate = info->reflectPrivate,
            .computedTypeProjection = info->computedTypeProjection};
        retainSourceMembers(payload, declaration->members());
        payload.bases.reserve(info->bases.size());
        for (std::size_t index = 0; index < info->bases.size(); ++index) {
          payload.bases.push_back({.type = info->bases[index].type,
                                   .access = baseAccess(*declaration, index),
                                   .interface = info->bases[index].interface});
        }
        if (const ClassLifecycleInfo *lifecycle =
                semantics_.findClassLifecycle(*declaration)) {
          payload.defaultConstructor = lifecycle->defaultConstructor;
          payload.generatedDefaultRequiresSchedule =
              lifecycle->generatedDefaultInitializers;
          payload.copyConstructor = lifecycle->copyConstructor;
          payload.moveConstructor = lifecycle->moveConstructor;
          payload.copyAssignment = lifecycle->copyAssignment;
          payload.moveAssignment = lifecycle->moveAssignment;
          payload.destructor = lifecycle->destructor;
          payload.requiresActiveDropState = lifecycle->requiresActiveDropState;
        }
        row.payload = std::move(payload);
      }
      children = &declaration->members();
    } else if (const auto *declaration = stmtAs<FunctionDecl>(&statement)) {
      row.kind = LoweredDeclarationKind::Function;
      row.name = declaration->name().lexeme;
      row.source = tokenSpan(declaration->name());
      row.generic = !declaration->genericParameters().empty();
      if (const FunctionInfo *info = semantics_.findFunction(*declaration)) {
        row.semanticIdentity = info->id;
        row.payload = LoweredFunctionDeclaration{
            .id = info->id,
            .sourceUnit = info->sourceUnit,
            .ownerClass = info->ownerClass,
            .qualifiedName = info->qualifiedName,
            .returnType = info->returnType,
            .parameters = lowerParameters(declaration->parameters(),
                                          info->parameterTypes, semantics_),
            .genericParameters =
                lowerGenericParameters(info->genericParameters),
            .requirements = lowerRequirements(info->requirements),
            .requirementExpression =
                lowerRequirementExpression(info->requirements),
            .requirementRoot = lowerRequirementRoot(info->requirements),
            .callableParameters =
                lowerCallableParameters(info->callableParameters),
            .requiredParameterCount = info->requiredParameterCount,
            .entryKind = info->entryKind,
            .entryArgumentAppendFunction = info->entryArgumentAppendFunction,
            .receiverMutability = declaration->receiverMutability(),
            .returnMutability = declaration->returnMutability(),
            .overloadedOperator =
                declaration->operatorName()
                    ? std::optional<OverloadedOperator>{declaration
                                                            ->operatorName()
                                                            ->kind}
                    : std::nullopt,
            .definitionKind = declaration->runtimeBinding()
                                  ? MirDefinitionKind::RuntimeBinding
                              : info->bodyDeclaration()->body() != nullptr
                                  ? MirDefinitionKind::Source
                                  : MirDefinitionKind::Declaration,
            .linkage = info->linkage,
            .externalSymbol = info->externalSymbol,
            .cArrayCountParameter = info->cArrayCountParameter,
            .intrinsic = info->intrinsic,
            .returnBorrowOrigin = info->returnBorrowOrigin,
            .returnBorrowParameter = info->returnBorrowParameter,
            .returnBorrowAccess = info->returnBorrowAccess,
            .returnBorrowPlace = info->returnBorrowPlace,
            .virtualRoots = info->virtualRoots,
            .parameterPack = info->parameterPack,
            .staticMember = info->staticMember,
            .internalLinkage = info->internalLinkage,
            .constexprFunction = info->constexprFunction,
            .requiresUnsafe = info->requiresUnsafe,
            .controlContract = semantics_.functionControlContract(info->id),
            .neverReturns = info->neverReturns,
            .tracksCaller = info->tracksCaller,
            .codegenAttributes = info->codegenAttributes,
            .threadConfinedCallback = info->threadConfinedCallback,
            .cThreadOperation = info->cThreadOperation,
            .processMemoryOperation = info->processMemoryOperation,
            .virtualMethod = info->virtualMethod,
            .pureVirtual = info->pureVirtual,
            .overrideMethod = info->overrideMethod,
            // A clause of only lifetime relations (RFC 0004 `outlives`)
            // has no type-level requirement left to lower.
            .hasRequiresClause =
                declaration->requiresClause().has_value() &&
                !declaration->requiresClause()->expression.applications.empty(),
            .compilerPrivate = info->compilerPrivate,
            .explicitlyExported =
                inheritedExport || declaration->exportKeyword().has_value()};
      }
    } else if (const auto *declaration = stmtAs<ConstructorDecl>(&statement)) {
      row.kind = LoweredDeclarationKind::Constructor;
      row.name = declaration->name().lexeme;
      row.source = tokenSpan(declaration->name());
      row.generic = !declaration->genericParameters().empty();
      if (const ConstructorInfo *info =
              semantics_.findConstructor(*declaration)) {
        row.semanticIdentity = info->id;
        row.payload = LoweredConstructorDeclaration{
            .codegenAttributes = info->codegenAttributes,
            .id = info->id,
            .owner = info->owner,
            .kind = info->kind,
            .access = info->access,
            .genericParameters =
                lowerGenericParameters(info->genericParameters),
            .requirements = lowerRequirements(info->requirements),
            .requirementExpression =
                lowerRequirementExpression(info->requirements),
            .requirementRoot = lowerRequirementRoot(info->requirements),
            .parameters = lowerParameters(declaration->parameters(),
                                          info->parameterTypes, semantics_),
            .requiredParameterCount = info->requiredParameterCount,
            .borrowParameter = info->borrowParameter,
            .borrowAccess = info->borrowAccess,
            .specifier =
                declaration->specifier()
                    ? std::optional<
                          SpecialMemberSpecifierKind>{declaration->specifier()
                                                          ->kind}
                    : std::nullopt,
            // A clause of only lifetime relations (RFC 0004 `outlives`)
            // has no type-level requirement left to lower.
            .hasRequiresClause =
                declaration->requiresClause().has_value() &&
                !declaration->requiresClause()->expression.applications.empty(),
            .constexprConstructor = info->constexprConstructor,
            .requiresUnsafe = info->requiresUnsafe,
            .compilerPrivate = info->compilerPrivate};
      }
    } else if (const auto *declaration = stmtAs<DestructorDecl>(&statement)) {
      row.kind = LoweredDeclarationKind::Destructor;
      row.name = declaration->name().lexeme;
      row.source = tokenSpan(declaration->tilde());
      if (const DestructorInfo *info =
              semantics_.findDestructor(*declaration)) {
        row.semanticIdentity = info->owner;
        row.payload = LoweredDestructorDeclaration{
            .codegenAttributes = info->codegenAttributes,
            .owner = info->owner,
            .access = info->access,
            .specifier =
                declaration->specifier()
                    ? std::optional<
                          SpecialMemberSpecifierKind>{declaration->specifier()
                                                          ->kind}
                    : std::nullopt};
      }
    } else if (const auto *declaration = stmtAs<VariableDecl>(&statement)) {
      row.kind = LoweredDeclarationKind::Storage;
      row.name = declaration->name().lexeme;
      row.source = tokenSpan(declaration->name());
      if (const BindingInfo *info = semantics_.findBinding(*declaration)) {
        row.semanticIdentity = info->symbol;
        row.payload = LoweredStorageDeclaration{
            .symbol = info->symbol,
            .externalSymbol = semantics_.findForeignStorage(info->symbol)
                                  ? semantics_.findForeignStorage(info->symbol)
                                        ->externalSymbol
                                  : std::string{},
            .ownerClass = ownerClass,
            .type = info->type,
            .access = info->access,
            .traits = info->traits,
            .constant = info->constant,
            .initializerConstant =
                ownerClass ? declarationDefault(*declaration, *info, semantics_)
                           : std::nullopt,
            .mutability = declaration->mutability(),
            .staticStorage = info->staticStorage,
            .threadLocalStorage = info->threadLocal,
            .internalLinkage = info->internalLinkage,
            .constexprStorage = declaration->isConstexpr(),
            .hasInitializer = declaration->initializer() != nullptr};
      }
    } else if (const auto *declaration =
                   stmtAs<AccessSpecifierDecl>(&statement)) {
      row.kind = LoweredDeclarationKind::Access;
      row.name = declaration->keyword().lexeme;
      row.source = tokenSpan(declaration->keyword());
      row.payload = LoweredAccessDeclaration{.access = declaration->modifier()};
    } else if (const auto *declaration = stmtAs<ExternCDecl>(&statement)) {
      row.kind = LoweredDeclarationKind::LanguageLinkage;
      row.name = declaration->language().lexeme;
      row.source = tokenSpan(declaration->keyword());
      row.payload =
          LoweredLanguageLinkageDeclaration{.linkage = LanguageLinkage::C};
      children = &declaration->declarations();
    } else if (const auto *declaration = stmtAs<ConceptDecl>(&statement)) {
      row.kind = LoweredDeclarationKind::Concept;
      row.name = declaration->name().lexeme;
      row.source = tokenSpan(declaration->name());
      row.generic = !declaration->typeParameters().empty();
    } else if (const auto *declaration = stmtAs<UsingDecl>(&statement)) {
      row.kind = LoweredDeclarationKind::Empty;
      row.source = tokenSpan(declaration->keyword());
    } else if (const auto *declaration = stmtAs<EmptyStmt>(&statement)) {
      row.kind = LoweredDeclarationKind::Empty;
      row.source = tokenSpan(declaration->semicolon());
    } else {
      row.kind = LoweredDeclarationKind::Other;
    }

    result_.push_back(std::move(row));
    const LoweredDeclarationId id = result_.back().id;
    if (children != nullptr) {
      collectList(*children, id, childOwner, childNamespace, childExport);
    }
    if (stmtAs<ClassDecl>(&statement) != nullptr) {
      for (const auto &constructor : semantics_.designatedConstructors) {
        const auto *info = semantics_.findConstructor(*constructor);
        if (info != nullptr && info->owner == childOwner) {
          collectStatement(*constructor, id, childOwner, childNamespace);
        }
      }
    }
  }

  const SemanticModel &semantics_;
  const TargetInfo &target_;
  const HirProgram &hir_;
  std::unordered_set<ClassId> classes_;
  std::unordered_set<FunctionId> functions_;
  std::unordered_set<ConstructorId> constructors_;
  std::vector<LoweredDeclaration> result_;
  std::unordered_map<LoweredDeclarationId, std::size_t> nextOrdinal_;
};
[[nodiscard]] bool frontendInstancesMatch(const SemanticModel &semantics,
                                          const HirProgram &hir,
                                          const MirProgram &mir,
                                          std::string &detail) {
  const auto reject = [&](std::string message) {
    detail = std::move(message);
    return false;
  };
  if (semantics.analysisSeal() != hir.analysisSeal()) {
    return reject("semantic and HIR analyzed-program seals differ");
  }
  if (semantics.executionProfile() != hir.executionProfile() ||
      hir.executionProfile() != mir.executionProfile() ||
      semantics.programKind() != hir.programKind() ||
      hir.programKind() != mir.programKind() ||
      semantics.foreignStorageDeclarations() !=
          hir.foreignStorageDeclarations() ||
      hir.foreignStorageDeclarations() != mir.foreignStorageDeclarations() ||
      hir.embeddingPlan().has_value() != mir.embeddingPlan().has_value() ||
      semantics.placeSnapshot() != hir.module().placeDomain.snapshot ||
      hir.module().placeDomain != mir.module().placeDomain ||
      hir.classInstances().size() != mir.classInstances().size() ||
      hir.functionInstances().size() != mir.functionInstances().size() ||
      hir.nativeCallbackAdapters().size() !=
          mir.nativeCallbackAdapters().size() ||
      hir.threadTaskAdapters().size() != mir.threadTaskAdapters().size() ||
      hir.constructorInstances().size() != mir.constructorInstances().size() ||
      hir.destructorInstances().size() != mir.destructorInstances().size() ||
      hir.lambdaInstances().size() != mir.lambdaInstances().size() ||
      std::count_if(
          hir.enumDeclarations().begin(), hir.enumDeclarations().end(),
          [](const HirEnum &enumeration) { return enumeration.payload; }) !=
          static_cast<std::ptrdiff_t>(mir.payloadEnums().size())) {
    return reject("frontend profile, place domain, or instance counts differ");
  }
  if (hir.embeddingPlan() && mir.embeddingPlan()) {
    if (hir.embeddingPlan()->abiVersion != mir.embeddingPlan()->abiVersion ||
        hir.embeddingPlan()->exports.size() !=
            mir.embeddingPlan()->exports.size()) {
      return reject("embedding plan differs between HIR and MIR");
    }
    for (std::size_t index = 0; index < hir.embeddingPlan()->exports.size();
         ++index) {
      const HirEmbeddingExport &source = hir.embeddingPlan()->exports[index];
      const MirEmbeddingExport &lowered = mir.embeddingPlan()->exports[index];
      if (source.semanticFunction != lowered.declaration ||
          source.function != lowered.function ||
          source.qualifiedName != lowered.qualifiedName ||
          source.symbol != lowered.symbol ||
          source.returnType != lowered.returnType ||
          source.parameterTypes != lowered.parameterTypes ||
          source.requestSource != lowered.requestSource) {
        return reject("embedding export " + std::to_string(index + 1) +
                      " differs between HIR and MIR");
      }
    }
  }
  for (const HirEnum &source : hir.enumDeclarations()) {
    if (!source.payload) {
      continue;
    }
    const MirPayloadEnum *lowered = mir.findPayloadEnum(source.type);
    if (lowered == nullptr || source.sourceUnit != lowered->sourceUnit ||
        source.traits != lowered->traits ||
        source.requiresActiveCleanup != lowered->requiresActiveCleanup ||
        source.enumerators.size() != lowered->variants.size()) {
      return reject("payload enum " + std::to_string(source.declaration) +
                    " differs between HIR and MIR");
    }
    for (std::size_t index = 0; index < source.enumerators.size(); ++index) {
      const HirEnumerator &hirVariant = source.enumerators[index];
      const MirPayloadEnumVariant &mirVariant = lowered->variants[index];
      if (hirVariant.variantIndex != mirVariant.variantIndex ||
          hirVariant.payloadTypes != mirVariant.payloadTypes ||
          hirVariant.payloadRequiresActiveCleanup !=
              mirVariant.payloadRequiresActiveCleanup) {
        return reject("payload enum " + std::to_string(source.declaration) +
                      " variant " + std::to_string(index) +
                      " differs between HIR and MIR");
      }
    }
  }
  for (std::size_t index = 0; index < hir.classInstances().size(); ++index) {
    const HirClassInstance &source = hir.classInstances()[index];
    const MirClassInstance &lowered = mir.classInstances()[index];
    const ClassTypeInfo *info = source.source == nullptr
                                    ? nullptr
                                    : semantics.findClassType(*source.source);
    if (source.id != lowered.id || source.declaration != lowered.declaration ||
        source.type != lowered.type || source.kind != lowered.kind ||
        source.traits != lowered.traits ||
        source.generatedDefaultRequiresSchedule !=
            lowered.generatedDefaultRequiresSchedule ||
        source.cOpaqueHandle != lowered.cOpaqueHandle ||
        source.fieldInitializers.placeDomain !=
            lowered.fieldInitializers.placeDomain ||
        source.staticFieldInitializers.placeDomain !=
            lowered.staticFieldInitializers.placeDomain ||
        info == nullptr || info->id != source.declaration ||
        info->declaration != source.source ||
        info->sourceUnit != source.sourceUnit ||
        info->cOpaqueHandle != source.cOpaqueHandle) {
      return reject("class instance " + std::to_string(index + 1) + " differs");
    }
    if (source.typeAliases.size() != lowered.typeAliases.size())
      return reject("class alias inventory differs");
    for (std::size_t alias = 0; alias < source.typeAliases.size(); ++alias) {
      if (source.typeAliases[alias].declaration !=
              lowered.typeAliases[alias].declaration ||
          source.typeAliases[alias].type != lowered.typeAliases[alias].type)
        return reject("class alias identity or concrete type differs");
    }
    // A field inventory contains declarations even when this class has no
    // declaration-owned initializer for them. Establish that absence here,
    // where HIR still owns the resolved initializer identity; backend shape
    // recognition alone cannot distinguish it from an erased real value.
    for (const auto &block : lowered.fieldInitializers.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone ||
            instruction.kind != MirInstructionKind::Initialize ||
            !instruction.operands.empty())
          continue;
        const auto *statement =
            source.fieldInitializers.findStatement(instruction.hirStatement);
        const auto *place =
            instruction.destination
                ? lowered.fieldInitializers.findPlace(*instruction.destination)
                : nullptr;
        const auto field = std::find_if(
            source.fields.begin(), source.fields.end(),
            [&](const auto &candidate) {
              return statement &&
                     statement->kind == HirStatementKind::Variable &&
                     statement->binding == candidate.binding &&
                     statement->source == candidate.declaration &&
                     std::find(source.fieldInitializers.roots.begin(),
                               source.fieldInitializers.roots.end(),
                               statement->id) !=
                         source.fieldInitializers.roots.end();
            });
        const bool placeholder = isMirDeclarationOnlyFieldInitialization(
            lowered, lowered.fieldInitializers, instruction);
        if (!placeholder && field == source.fields.end())
          continue; // No new exemption for ordinary initializer-expression
                    // locals.
        if (!placeholder || field == source.fields.end() ||
            field->initializer || statement->value || !place ||
            place->binding != field->binding ||
            place->symbol != field->info.symbol ||
            place->type != field->info.type ||
            place->access != field->info.access)
          return reject(
              "field declaration-only initialization differs from HIR");
      }
  }
  for (std::size_t index = 0; index < hir.functionInstances().size(); ++index) {
    const HirFunctionInstance &source = hir.functionInstances()[index];
    const MirFunctionInstance &lowered = mir.functionInstances()[index];
    const FunctionInfo *info = source.source == nullptr
                                   ? nullptr
                                   : semantics.findFunction(*source.source);
    const MirDefinitionKind expectedDefinition =
        source.source == nullptr ||
                (source.bodyOmitted && hir.packageEntries().contains(source.id))
            ? MirDefinitionKind::Declaration
        : source.source->runtimeBinding()  ? MirDefinitionKind::RuntimeBinding
        : source.source->body() != nullptr ? MirDefinitionKind::Source
                                           : MirDefinitionKind::Declaration;
    if (source.id != lowered.id || source.declaration != lowered.declaration ||
        source.typeArguments != lowered.typeArguments ||
        source.valueArguments != lowered.valueArguments ||
        source.owner != lowered.owner ||
        source.returnType != lowered.returnType ||
        source.parameterTypes != lowered.parameterTypes ||
        source.parameterBindings != lowered.parameterBindings ||
        source.entryKind != lowered.entryKind ||
        source.entryArgumentAppendTarget != lowered.entryArgumentAppendTarget ||
        source.asyncCompletionTarget != lowered.asyncCompletionTarget ||
        source.staticMember != lowered.staticMember ||
        source.constexprFunction != lowered.constexprFunction ||
        source.requiresUnsafe != lowered.requiresUnsafe ||
        source.neverReturns != lowered.neverReturns ||
        source.tracksCaller != lowered.tracksCaller ||
        source.codegenAttributes != lowered.codegenAttributes ||
        source.threadConfinedCallback != lowered.threadConfinedCallback ||
        source.cThreadOperation != lowered.cThreadOperation ||
        (info != nullptr &&
         source.cThreadOperation != info->cThreadOperation) ||
        source.processMemoryOperation != lowered.processMemoryOperation ||
        (info != nullptr &&
         source.processMemoryOperation != info->processMemoryOperation) ||
        (info != nullptr && source.requiresUnsafe != info->requiresUnsafe) ||
        (info != nullptr && source.neverReturns != info->neverReturns) ||
        (info != nullptr && source.tracksCaller != info->tracksCaller) ||
        (info != nullptr &&
         source.codegenAttributes != info->codegenAttributes) ||
        (info != nullptr &&
         source.threadConfinedCallback != info->threadConfinedCallback) ||
        source.linkage != lowered.linkage ||
        source.externalSymbol != lowered.externalSymbol ||
        source.body.placeDomain != lowered.body.placeDomain ||
        lowered.definitionKind != expectedDefinition || info == nullptr ||
        info->id != source.declaration ||
        info->bodyDeclaration() != source.source ||
        info->sourceUnit != source.sourceUnit) {
      return reject("function instance " + std::to_string(index + 1) +
                    " differs");
    }
  }
  for (std::size_t index = 0; index < hir.constructorInstances().size();
       ++index) {
    const HirConstructorInstance &source = hir.constructorInstances()[index];
    const MirConstructorInstance &lowered = mir.constructorInstances()[index];
    const HirClassInstance *owner = findHirClass(hir, source.owner);
    if (source.generatedDefault &&
        (source.source != nullptr || source.declaration != 0 ||
         !source.parameterTypes.empty() || owner == nullptr ||
         owner->defaultConstructor != SpecialMemberStatus::Generated ||
         !source.parameterBindings.empty() || !source.body.roots.empty() ||
         (lowered.definitionKind != MirDefinitionKind::Source &&
          !mir.packageConstructor(lowered.id))))
      return reject("generated constructor instance " +
                    std::to_string(index + 1) +
                    " has an invalid structural schedule");
    // A generated constructor has no user body roots, but its selected field
    // initializers may own nested result-region statements and locals.
    // verifyHirProgramPlans independently proves their exact reachable
    // inventory; an empty-statements check would reject that verified schedule.
    if (source.id != lowered.id || source.owner != lowered.owner ||
        source.generatedDefault != lowered.generatedDefault ||
        source.codegenAttributes != lowered.codegenAttributes ||
        source.constexprConstructor != lowered.constexprConstructor ||
        source.requiresUnsafe != lowered.requiresUnsafe ||
        source.requiresUnsafe != (source.source != nullptr &&
                                  source.source->unsafeKeyword().has_value()) ||
        source.constexprConstructor !=
            (source.source != nullptr && source.source->isConstexpr()) ||
        source.typeArguments != lowered.typeArguments ||
        source.valueArguments != lowered.valueArguments ||
        source.parameterTypes != lowered.parameterTypes ||
        source.parameterBindings != lowered.parameterBindings ||
        source.body.placeDomain != lowered.body.placeDomain) {
      return reject("constructor instance " + std::to_string(index + 1) +
                    " differs");
    }
    if (source.initializers.size() != lowered.initializers.size())
      return reject("constructor initializer inventory differs from HIR");
    for (std::size_t stage = 0; stage < source.initializers.size(); ++stage) {
      const auto &input = source.initializers[stage];
      const auto &output = lowered.initializers[stage];
      if (input.kind != output.kind || input.targetType != output.targetType ||
          input.field != output.field || input.base != output.base ||
          input.constructorTarget != output.constructorTarget ||
          input.arguments != output.arguments ||
          input.explicitArgumentCount != output.explicitArgumentCount ||
          input.storesReference != output.storesReference ||
          input.borrowAccess != output.borrowAccess ||
          input.generatedDefault != output.generatedDefault ||
          input.ownedParameter != output.ownedParameter)
        return reject("constructor initializer selection differs from HIR");
    }
    // A direct forwarded reference names the semantic HIR formal, not merely
    // another same-typed binding. MIR checks its access/path/lifetime; this
    // source bridge independently binds that path to the selected argument.
    for (const auto &block : lowered.body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.kind != MirInstructionKind::InitializeBase ||
            instruction.constructorInitializer == 0 ||
            instruction.constructorInitializer > source.initializers.size())
          continue;
        const auto &initializer =
            source.initializers[instruction.constructorInitializer - 1];
        const bool referenceFamily =
            std::any_of(instruction.parameterTypes.begin(),
                        instruction.parameterTypes.end(), [](const auto &type) {
                          return type.kind == SemanticType::Reference;
                        });
        if (!referenceFamily)
          continue;
        for (std::size_t argument = 0; argument < instruction.operands.size();
             ++argument) {
          const auto &operand = instruction.operands[argument];
          const bool isReference = operand.type.kind == SemanticType::Reference;
          const auto *prepared = operand.kind == MirOperandKind::Value
                                     ? lowered.body.findValue(operand.value)
                                     : nullptr;
          const auto *inputBlock =
              prepared ? lowered.body.findBlock(prepared->definitionBlock)
                       : nullptr;
          const MirInstruction *input = nullptr;
          if (inputBlock)
            for (const auto &candidate : inputBlock->instructions)
              if (candidate.id == prepared->definition)
                input = &candidate;
          const auto *reference =
              input &&
                      input->kind == (isReference
                                          ? MirInstructionKind::CallInput
                                          : MirInstructionKind::Load) &&
                      input->operands.size() == 1
                  ? &input->operands.front()
                  : nullptr;
          const auto *place =
              reference ? lowered.body.findPlace(reference->place) : nullptr;
          const auto *value =
              argument < initializer.arguments.size()
                  ? source.body.findValue(initializer.arguments[argument])
                  : nullptr;
          if (!isReference && value && value->kind == HirValueKind::Literal) {
            if (!input || input->literal != value->literal)
              return reject("base reference-family literal differs from HIR");
            continue;
          }
          const auto binding = std::find_if(
              source.body.bindings.begin(), source.body.bindings.end(),
              [&](const auto &candidate) {
                return place && candidate.id == place->binding;
              });
          if (!value || value->kind != HirValueKind::Variable ||
              binding == source.body.bindings.end() ||
              binding->info.symbol != value->symbol ||
              std::find(source.parameterBindings.begin(),
                        source.parameterBindings.end(),
                        binding->id) == source.parameterBindings.end())
            return reject(
                "base reference input differs from its exact HIR formal");
        }
      }
  }
  for (std::size_t index = 0; index < hir.destructorInstances().size();
       ++index) {
    const HirDestructorInstance &source = hir.destructorInstances()[index];
    const MirDestructorInstance &lowered = mir.destructorInstances()[index];
    if (source.id != lowered.id || source.owner != lowered.owner ||
        source.codegenAttributes != lowered.codegenAttributes ||
        source.body.placeDomain != lowered.body.placeDomain) {
      return reject("destructor instance " + std::to_string(index + 1) +
                    " differs");
    }
  }
  for (std::size_t index = 0; index < hir.lambdaInstances().size(); ++index) {
    const HirLambda &source = hir.lambdaInstances()[index];
    const MirLambdaInstance &lowered = mir.lambdaInstances()[index];
    if (source.id != lowered.id || source.declaration != lowered.declaration ||
        source.type != lowered.type ||
        source.returnType != lowered.returnType ||
        source.parameterTypes != lowered.parameterTypes ||
        source.parameterBindings != lowered.parameterBindings ||
        source.asyncCompletionTarget != lowered.asyncCompletionTarget ||
        source.body.placeDomain != lowered.body.placeDomain) {
      return reject("lambda instance " + std::to_string(index + 1) +
                    " differs");
    }
  }
  for (std::size_t index = 0; index < hir.nativeCallbackAdapters().size();
       ++index) {
    const HirNativeCallbackAdapter &source =
        hir.nativeCallbackAdapters()[index];
    const MirNativeCallbackAdapter &lowered =
        mir.nativeCallbackAdapters()[index];
    if (source.id != lowered.id || source.target != lowered.target ||
        source.type != lowered.type ||
        source.cThreadCallback != lowered.cThreadCallback) {
      return reject("native callback adapter " + std::to_string(index + 1) +
                    " differs");
    }
  }
  for (std::size_t index = 0; index < hir.threadTaskAdapters().size();
       ++index) {
    const HirThreadTaskAdapter &source = hir.threadTaskAdapters()[index];
    const MirThreadTaskAdapter &lowered = mir.threadTaskAdapters()[index];
    const HirFunctionInstance *functionTarget =
        source.functionTarget ? hir.findFunctionInstance(*source.functionTarget)
                              : nullptr;
    const HirLambda *lambdaTarget =
        source.lambdaTarget ? hir.findLambda(*source.lambdaTarget) : nullptr;
    const SemanticType resultType =
        functionTarget != nullptr ? functionTarget->returnType
        : lambdaTarget != nullptr ? lambdaTarget->returnType
                                  : SemanticType::Unknown;
    if (source.id != lowered.id || source.taskType != lowered.taskType ||
        resultType != lowered.resultType ||
        source.spawnValue != lowered.spawnValue ||
        source.functionTarget != lowered.functionTarget ||
        source.lambdaTarget != lowered.lambdaTarget ||
        source.targetInvocation != lowered.targetInvocation ||
        source.invocation != lowered.invocation ||
        source.scoped != lowered.scoped ||
        source.scopeArgument != lowered.scopeArgument) {
      return reject("thread task adapter " + std::to_string(index + 1) +
                    " differs");
    }
  }
  return true;
}
} // namespace

std::vector<LoweredSourceValueRange>
lowered_detail::deriveSourceValueRanges(const MirBody &body) {
  std::vector<LoweredSourceValueRange> ranges;
  if (!body.sourceDebug.tables)
    return ranges;
  const auto &tables = *body.sourceDebug.tables;
  const mir_detail::MirSourceAnchorIndex anchors(body);
  std::map<std::pair<MirBlockId, MirInstructionId>, std::size_t> positions;
  using LocalBlock = std::pair<SourceLocalId, MirBlockId>;
  std::map<LocalBlock, std::vector<std::pair<std::size_t, MirDebugPoint>>>
      events;
  std::map<LocalBlock, std::pair<std::size_t, MirDebugPoint>> ends;
  using Segment = std::pair<std::size_t, std::size_t>;
  std::map<std::pair<SourceScopeId, MirBlockId>, std::vector<Segment>>
      visibility;
  for (const auto &block : body.blocks) {
    for (std::size_t i = 0; i < block.instructions.size(); ++i) {
      positions[{block.id, block.instructions[i].id}] = 2 * i + 1;
      const auto &instruction = block.instructions[i];
      const auto *anchor =
          anchors.find(instruction.hirStatement, instruction.hirValue);
      for (auto scope = anchor ? anchor->scope : 0; scope;
           scope = tables.scopes[scope - 1].parent) {
        auto &segments = visibility[{scope, block.id}];
        if (!segments.empty() && segments.back().second == i)
          segments.back().second = i + 1;
        else
          segments.emplace_back(i, i + 1);
      }
    }
    positions[{block.id, 0}] = 2 * block.instructions.size() + 1;
  }
  const auto position = [&](MirDebugPoint point) {
    return point.blockEntry
               ? std::size_t{0}
               : positions.at({point.block, point.instruction}) + point.after;
  };
  for (const auto &event : tables.valueEvents)
    events[{event.local, event.point.block}].emplace_back(position(event.point),
                                                          event.point);
  for (auto &[key, points] : events)
    std::sort(points.begin(), points.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });
  for (const auto &stop : tables.localEnds) {
    const auto key = LocalBlock{stop.local, stop.point.block};
    const auto at = position(stop.point);
    if (const auto found = ends.find(key);
        found == ends.end() || at < found->second.first)
      ends[key] = {at, stop.point};
  }
  // Index contiguous scope membership once, then clip each event by its next
  // value and lexical endpoint without rescanning the body or all declarations.
  for (const auto &event : tables.valueEvents) {
    const auto &block = *body.findBlock(event.point.block);
    const auto &local = tables.locals[event.local - 1];
    const auto index = (position(event.point) - 2) / 2;
    const auto &segments = visibility[{local.declaration.scope, block.id}];
    auto segment = std::upper_bound(segments.begin(), segments.end(), index,
                                    [](std::size_t index, const auto &segment) {
                                      return index < segment.first;
                                    });
    if (segment == segments.begin() || index >= std::prev(segment)->second)
      continue;
    const auto last = std::prev(segment)->second;
    MirDebugPoint end{
        block.id,
        last == block.instructions.size() ? 0 : block.instructions[last].id,
        false};
    const auto scopeEnd = end;
    const auto key = LocalBlock{event.local, block.id};
    if (const auto stop = ends.find(key); stop != ends.end()) {
      if (stop->second.first <= position(event.point))
        continue;
      if (stop->second.first < position(end))
        end = stop->second.second;
    }
    const auto &points = events.at(key);
    const auto next = std::upper_bound(
        points.begin(), points.end(), position(event.point),
        [](std::size_t at, const auto &point) { return at < point.first; });
    if (next != points.end() && next->first < position(end))
      end = next->second;
    if (position(event.point) < position(end)) {
      const auto &type = local.declaration.type;
      const bool scalar =
          constantIntegerDomain(type).has_value() ||
          type == SemanticType::Bool || type == SemanticType::Char ||
          type == SemanticType::Float || type == SemanticType::Double;
      const auto stop = ends.find(key);
      // An after-instruction end and the next before-instruction boundary
      // denote the same execution position, including the return boundary.
      const bool finalScopeBoundary =
          end == scopeEnd ||
          (end.after && position(end) + 1 == position(scopeEnd));
      const bool lexicalScopeEnd =
          scalar && body.blocks.size() == 1 &&
          block.terminator.kind == MirTerminatorKind::Return &&
          finalScopeBoundary && last == segments.back().second &&
          stop != ends.end() && position(end) <= stop->second.first;
      ranges.push_back(
          {event.local, event.value, event.point, end, lexicalScopeEnd});
    }
  }
  return ranges;
}

namespace {
MirDebugAvailabilityBatch
debugAvailability(const MirProgram &program, MirBodyAddress address,
                  std::span<const MirDebugAvailabilityRequest> requests,
                  const NativeRegionProof *proof) {
  return proof ? proof->queryDebugAvailability(program, address, requests)
               : queryMirDebugAvailability(program, address, requests);
}
} // namespace

std::vector<LoweredSourceFragmentRange> lowered_detail::deriveSourceFragments(
    const MirProgram &program, MirBodyAddress address,
    std::span<const LoweredSourceRange> readable) {
  std::vector<LoweredSourceFragmentRange> result;
  const auto *body = findMirBody(program, address);
  if (!body || !body->sourceDebug.tables || readable.empty())
    return result;
  const auto &tables = *body->sourceDebug.tables;
  std::map<MirPlaceId, SourceLocalId> fields;
  for (const auto &local : tables.locals) {
    const auto *root = body->findPlace(local.place);
    if (!local.declaration.receiver ||
        local.policy != MirSourceLocalPolicy::ExistingPlace || !root ||
        !root->key)
      continue;
    for (const auto &place : body->places) {
      if (place.root != MirPlaceRootKind::This || !place.key ||
          place.projections.size() != 1 ||
          place.projections.front().kind != MirProjectionKind::Field ||
          !isMirScalarValueType(&program, place.type))
        continue;
      const auto relation = placeRelation(*root->key, *place.key);
      if (relation.compatibleDomain &&
          relation.relation == PlaceRelation::LeftStrictPrefix)
        fields.emplace(place.id, local.declaration.id);
    }
  }
  if (fields.empty())
    return result;
  std::map<std::pair<MirBlockId, MirInstructionId>, std::size_t> positions;
  std::map<std::pair<SourceLocalId, MirBlockId>,
           std::vector<const LoweredSourceRange *>>
      ranges;
  for (const auto &range : readable)
    ranges[{range.local, range.begin.block}].push_back(&range);
  for (const auto &block : body->blocks) {
    for (std::size_t i = 0; i < block.instructions.size(); ++i)
      positions[{block.id, block.instructions[i].id}] = 2 * i + 1;
    positions[{block.id, 0}] = 2 * block.instructions.size() + 1;
  }
  const auto position = [&](MirDebugPoint point) {
    return point.blockEntry
               ? std::size_t{0}
               : positions.at({point.block, point.instruction}) + point.after;
  };
  const auto retain = [&](LoweredSourceFragmentRange candidate) {
    for (const auto *range : ranges[{candidate.local, candidate.begin.block}]) {
      auto fragment = candidate;
      if (position(range->begin) > position(fragment.begin))
        fragment.begin = range->begin;
      if (position(range->end) < position(fragment.end))
        fragment.end = range->end;
      if (position(fragment.begin) < position(fragment.end))
        result.push_back(fragment);
    }
  };
  for (const auto &block : body->blocks) {
    // No value is carried over a CFG edge. Readable ranges already enforce
    // canonical lifetime/loan cuts; memory effects independently retire cached
    // field contents, including across a temporarily unreadable interval.
    std::map<std::pair<SourceLocalId, SymbolId>, LoweredSourceFragmentRange>
        active;
    const auto close = [&](MirDebugPoint end) {
      for (auto &[key, fragment] : active) {
        fragment.end = end;
        retain(fragment);
      }
      active.clear();
    };
    for (const auto &instruction : block.instructions) {
      if (instruction.tombstone)
        continue;
      const MirDebugPoint after{block.id, instruction.id, true};
      const auto effect = effects(program, *body, instruction);
      bool writes = effect.writesPlace;
      // A direct scalar local store cannot change a caller-owned receiver.
      // Reference, projected, user-code and unknown-memory writes stay cuts.
      if (writes && instruction.destination &&
          (instruction.kind == MirInstructionKind::Initialize ||
           (instruction.kind == MirInstructionKind::Assign &&
            instruction.operation == MirOperation::Assign))) {
        const auto *destination = body->findPlace(*instruction.destination);
        if (destination && destination->root == MirPlaceRootKind::Binding &&
            destination->projections.empty() &&
            !destination->initiallyAvailable &&
            isMirScalarValueType(&program, destination->type))
          writes = false;
      }
      if (writes || effect.writesUnknownMemory || effect.invokesUserCode ||
          effect.maySynchronize)
        close(after);
      if (instruction.kind != MirInstructionKind::Load || !instruction.result ||
          instruction.operands.size() != 1 ||
          instruction.operands.front().kind != MirOperandKind::Copy)
        continue;
      const auto found = fields.find(instruction.operands.front().place);
      if (found == fields.end())
        continue;
      const auto *place = body->findPlace(found->first);
      const auto *value = body->findValue(*instruction.result);
      if (!value || value->definition != instruction.id ||
          value->info.type != place->type)
        continue;
      const auto key =
          std::pair{found->second, place->projections.front().field};
      if (auto old = active.find(key); old != active.end()) {
        old->second.end = after;
        retain(old->second);
      }
      active[key] = {found->second, place->id, value->id, after, {}};
    }
    close({block.id, 0, false});
  }
  return result;
}

std::vector<LoweredSourceParameterFragment>
lowered_detail::deriveSourceParameterFragments(const MirProgram &program,
                                               MirBodyAddress address,
                                               const NativeRegionProof *proof) {
  std::vector<LoweredSourceParameterFragment> fragments;
  const auto *body = findMirBody(program, address);
  if (!body || !body->sourceDebug.tables)
    return fragments;
  const auto &locals = body->sourceDebug.tables->locals;
  struct Candidate {
    const MirSourceLocal *local;
    std::size_t first;
    std::size_t last;
  };
  std::vector<Candidate> candidates;
  std::vector<MirDebugAvailabilityRequest> requests;
  for (const auto &local : locals) {
    const auto *place = body->findPlace(local.place);
    if (!local.declaration.parameter || !place ||
        place->root != MirPlaceRootKind::Binding ||
        place->type.kind != SemanticType::TypePack || !place->type.concretePack)
      continue;
    for (const auto &block : body->blocks) {
      const auto first = requests.size();
      requests.push_back({local.declaration.id, {block.id, 0, false, true}});
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone)
          continue;
        requests.push_back(
            {local.declaration.id, {block.id, instruction.id, false}});
        requests.push_back(
            {local.declaration.id, {block.id, instruction.id, true}});
      }
      requests.push_back({local.declaration.id, {block.id, 0, false}});
      candidates.push_back({&local, first, requests.size()});
    }
  }
  if (requests.empty())
    return fragments;
  const auto observed = debugAvailability(program, address, requests, proof);
  if (!observed.verification.valid() ||
      observed.requested.size() != requests.size())
    return fragments;
  const auto key = [](SourceLocalId local, MirDebugPoint point) {
    return std::tuple{local, point.block, point.instruction, point.after,
                      point.blockEntry};
  };
  std::set<decltype(key(0, {}))> stops;
  for (const auto &stop : observed.requiredStops)
    stops.insert(key(stop.local, stop.point));
  // Formal packs have body-root lexical identity, independent of whether an
  // instruction has a source anchor. Observe every boundary, preserving all
  // lexical, ownership and borrow cuts rather than inferring continuity from
  // nearby source statements or LLVM representation.
  for (const auto &candidate : candidates) {
    std::optional<MirDebugPoint> begin;
    const auto &local = *candidate.local;
    const auto emit = [&](MirDebugPoint end) {
      for (std::size_t element = 0;
           element < local.declaration.type.arguments.size(); ++element)
        fragments.push_back(
            {local.declaration.id, local.place, element, *begin, end});
    };
    for (auto i = candidate.first; i < candidate.last; ++i) {
      const auto &fact = observed.requested[i];
      const auto point = fact.request.point;
      const bool readable =
          fact.readability == MirDebugReadability::DefinitelyReadable &&
          !stops.contains(key(local.declaration.id, point));
      if (begin && (!readable || i + 1 == candidate.last)) {
        emit(point);
        begin.reset();
      }
      if (!begin && readable && i + 1 != candidate.last)
        begin = point;
    }
  }
  return fragments;
}

std::optional<std::vector<LoweredSourceRange>>
lowered_detail::deriveSourceRanges(const MirProgram &program,
                                   MirBodyAddress address,
                                   const NativeRegionProof *proof) {
  const auto *body = findMirBody(program, address);
  if (!body)
    return std::nullopt;
  std::vector<LoweredSourceRange> ranges;
  if (!body->sourceDebug.tables)
    return ranges;
  const auto &tables = *body->sourceDebug.tables;
  const mir_detail::MirSourceAnchorIndex anchors(*body);
  struct Candidate {
    SourceLocalId local;
    MirDebugPoint begin;
    MirDebugPoint end;
  };
  std::vector<Candidate> candidates;
  std::vector<MirDebugAvailabilityRequest> requests;
  std::map<std::pair<MirBlockId, MirInstructionId>, std::size_t> positions;
  std::unordered_map<SourceScopeId, std::vector<const MirSourceLocal *>> locals;
  for (const auto &local : tables.locals)
    if (local.policy == MirSourceLocalPolicy::ExistingPlace)
      locals[local.declaration.scope].push_back(&local);
  for (const auto &block : body->blocks) {
    const auto before = [&](std::size_t index) -> MirDebugPoint {
      return {block.id, index < block.instructions.size()
                            ? block.instructions[index].id
                            : 0};
    };
    std::vector<SourceScopeId> scopes(block.instructions.size());
    std::unordered_map<MirPlaceId, std::vector<std::size_t>> writes;
    for (std::size_t i = 0; i < block.instructions.size(); ++i) {
      const auto &instruction = block.instructions[i];
      positions[{block.id, instruction.id}] = 2 * i + 1;
      if (instruction.tombstone)
        continue;
      // Only source operations can extend a visible segment. Cleanup and
      // transport glue may retain old provenance after a lexical exit.
      switch (instruction.kind) {
      case MirInstructionKind::Compute:
      case MirInstructionKind::Load:
      case MirInstructionKind::Initialize:
      case MirInstructionKind::Assign:
      case MirInstructionKind::Modify:
      case MirInstructionKind::Call:
      case MirInstructionKind::Construct:
        if (const auto *anchor = anchors.find(instruction.hirStatement,
                                              instruction.hirValue, true))
          scopes[i] = anchor->scope;
        break;
      default:
        break;
      }
      if (instruction.destination &&
          (instruction.kind == MirInstructionKind::Initialize ||
           instruction.kind == MirInstructionKind::Assign))
        writes[*instruction.destination].push_back(i);
    }
    positions[{block.id, 0}] = 2 * block.instructions.size() + 1;
    for (std::size_t first = 0; first < scopes.size();) {
      std::size_t last = first + 1;
      while (last < scopes.size() && scopes[last] == scopes[first])
        ++last;
      std::size_t ancestors = 0;
      for (auto scope = scopes[first]; scope;) {
        if (scope > tables.scopes.size() || ++ancestors > tables.scopes.size())
          return std::nullopt;
        if (const auto found = locals.find(scope); found != locals.end())
          for (const auto *local : found->second) {
            const auto add = [&](MirDebugPoint begin) {
              candidates.push_back(
                  {local->declaration.id, begin, before(last)});
              requests.push_back({local->declaration.id, begin});
            };
            add(before(first));
            if (const auto definitions = writes.find(local->place);
                definitions != writes.end())
              for (auto at = std::lower_bound(definitions->second.begin(),
                                              definitions->second.end(), first);
                   at != definitions->second.end() && *at < last; ++at) {
                auto point = before(*at);
                point.after = true;
                add(point);
              }
          }
        scope = tables.scopes[scope - 1].parent;
      }
      first = last;
    }
  }
  const auto observed = debugAvailability(program, address, requests, proof);
  if (!observed.verification.valid() ||
      observed.requested.size() != candidates.size())
    return std::nullopt;
  const auto position = [&](MirDebugPoint point) {
    if (point.blockEntry)
      return std::size_t{0};
    return positions.at({point.block, point.instruction}) +
           static_cast<std::size_t>(point.after);
  };
  using LocalBlock = std::pair<SourceLocalId, MirBlockId>;
  std::map<LocalBlock, std::vector<MirDebugPoint>> stops;
  for (const auto &stop : observed.requiredStops)
    stops[{stop.local, stop.point.block}].push_back(stop.point);
  for (auto &[key, points] : stops)
    std::sort(points.begin(), points.end(), [&](auto left, auto right) {
      return position(left) < position(right);
    });
  std::map<LocalBlock, std::size_t> covered;
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    const auto &fact = observed.requested[i];
    if (fact.readability != MirDebugReadability::DefinitelyReadable)
      continue;
    const auto &candidate = candidates[i];
    const LocalBlock key{candidate.local, candidate.begin.block};
    const auto begin = position(candidate.begin);
    if (const auto found = covered.find(key);
        found != covered.end() && begin < found->second)
      continue;
    auto end = candidate.end;
    if (const auto found = stops.find(key); found != stops.end()) {
      const auto stop =
          std::upper_bound(found->second.begin(), found->second.end(), begin,
                           [&](std::size_t value, auto point) {
                             return value < position(point);
                           });
      if (stop != found->second.end() && position(*stop) < position(end))
        end = *stop;
    }
    if (begin < position(end)) {
      ranges.push_back({candidate.local, fact.place, candidate.begin, end});
      covered[key] = position(end);
    }
  }
  if (body->asyncResume) {
    // MIR tells whether a local is initialized, not whether an async frame
    // still keeps it. Keep the parts of each range where it does.
    std::set<MirPlaceId> places;
    for (const auto &range : ranges)
      places.insert(range.place);
    const auto lost = mirAsyncLostStorage(program, address, places);
    std::vector<LoweredSourceRange> kept;
    for (const auto &range : ranges) {
      const auto row = lost.find({range.place, range.begin.block});
      if (row == lost.end()) {
        kept.push_back(range);
        continue;
      }
      const auto &block = *body->findBlock(range.begin.block);
      const auto count = block.instructions.size();
      const auto boundary = [&](std::size_t index) -> MirDebugPoint {
        return {block.id, index < count ? block.instructions[index].id : 0};
      };
      std::optional<MirDebugPoint> begin;
      const auto close = [&](MirDebugPoint end) {
        if (begin && position(*begin) < position(end))
          kept.push_back({range.local, range.place, *begin, end});
        begin.reset();
      };
      // Positions are 2i + 1 before instruction i and 2i + 2 after it.
      for (std::size_t index = position(range.begin) / 2;
           index <= count && 2 * index + 1 < position(range.end); ++index) {
        if (row->second[index])
          close(boundary(index == 0 ? 0 : index - 1));
        else if (!begin)
          begin = index == position(range.begin) / 2 ? range.begin
                                                     : boundary(index);
      }
      close(range.end);
    }
    ranges = std::move(kept);
  }
  return ranges;
}

LoweredProgramBuild LoweredProgramBuilder::build(
    const Program &program, const SemanticModel &semantics,
    const HirProgram &hir, const MirProgram &sourceMir,
    const MirProgram &optimizedMir,
    const std::vector<MirTransformRecord> &transformations,
    const TargetInfo &target, LoweredProgramVerifiedInputs verified,
    std::shared_ptr<const NativeRegionProof> nativeProof) const {
  return buildImpl(program, semantics, hir, sourceMir, optimizedMir,
                   transformations, target, verified, nullptr,
                   std::move(nativeProof));
}

LoweredProgramBuild LoweredProgramBuilder::build(
    const Program &program, const SemanticModel &semantics,
    const HirProgram &hir, const MirProgram &sourceMir,
    MirProgram &&optimizedMir,
    const std::vector<MirTransformRecord> &transformations,
    const TargetInfo &target, LoweredProgramVerifiedInputs verified,
    std::shared_ptr<const NativeRegionProof> nativeProof) const {
  return buildImpl(program, semantics, hir, sourceMir, optimizedMir,
                   transformations, target, verified, &optimizedMir,
                   std::move(nativeProof));
}

LoweredProgramBuild LoweredProgramBuilder::buildImpl(
    const Program &program, const SemanticModel &semantics,
    const HirProgram &hir, const MirProgram &sourceMir,
    const MirProgram &optimizedMir,
    const std::vector<MirTransformRecord> &transformations,
    const TargetInfo &target, LoweredProgramVerifiedInputs verified,
    MirProgram *ownedMir,
    std::shared_ptr<const NativeRegionProof> nativeProof) const {
  LoweredProgramBuild build;
  if ((sourceMir.requiresNativeBorrowProof() ||
       optimizedMir.requiresNativeBorrowProof()) &&
      !nativeProof) {
    addIssue(build.issues, LoweredProgramIssueKind::InvalidSourceMir,
             "lowered program requires native borrow proof authority");
    return build;
  }
  if (nativeProof && sourceMir != nativeProof->sourceMir()) {
    addIssue(build.issues, LoweredProgramIssueKind::InvalidSourceMir,
             "native proof does not match lowered-program source MIR");
    return build;
  }
  if (!target.supported()) {
    addIssue(build.issues, LoweredProgramIssueKind::UnsupportedTarget,
             "lowered program requires a supported target data layout");
  }
  if (!semantics.analysisSeal().matchesTarget(target) ||
      !semantics.analysisSeal().matchesProgram(program, target)) {
    addIssue(build.issues, LoweredProgramIssueKind::FrontendMismatch,
             "supplied Program or target differs from the semantic analysis "
             "seal");
  }
  const HirProgramPlanVerificationResult hirPlans = [&] {
    const PhaseTimeScope timeScope("lowered-verify-hir-plans");
    return verifyHirProgramPlans(semantics, hir);
  }();
  if (!hirPlans.valid()) {
    addIssue(build.issues, LoweredProgramIssueKind::FrontendMismatch,
             hirPlans.errors.empty() ? "semantic and HIR program plans differ"
                                     : hirPlans.errors.front());
  }
  if (sourceMir.sourceDebugProfile() != hir.sourceDebugProfile() ||
      optimizedMir.sourceDebugProfile() != sourceMir.sourceDebugProfile())
    addIssue(build.issues, LoweredProgramIssueKind::FrontendMismatch,
             "MIR source-debug profile differs from its frontend request");
  for (const auto address : enumerateMirBodyAddresses(sourceMir)) {
    const auto *sourceBody = debugHirBody(hir, address);
    const auto *mirBody = findMirBody(sourceMir, address);
    if (sourceBody && mirBody &&
        !mir_detail::sourceDebugMatchesHir(*sourceBody, *mirBody))
      addIssue(build.issues, LoweredProgramIssueKind::FrontendMismatch,
               "source MIR debug facts differ from exact accepted HIR facts");
  }
  const MirVerificationResult sourceVerification = [&] {
    if (verified.sourceMirVerified)
      return MirVerificationResult{};
    if (nativeProof)
      return nativeProof->verifySource();
    const PhaseTimeScope timeScope("lowered-verify-source-mir");
    return verifyMirProgram(sourceMir);
  }();
  if (!sourceMir.valid() || !sourceVerification.valid()) {
    addIssue(build.issues, LoweredProgramIssueKind::InvalidSourceMir,
             sourceVerification.errors.empty()
                 ? "source MIR is not marked valid"
                 : sourceVerification.errors.front().message);
  }
  // Verification depends only on program content, and an unoptimized
  // program is identical to its source.
  const MirVerificationResult optimizedVerification = [&] {
    const PhaseTimeScope timeScope("lowered-verify-optimized-mir");
    if (verified.optimizedMirVerified)
      return MirVerificationResult{};
    if (nativeProof) {
      auto checked =
          nativeProof->verifyOptimized(optimizedMir, transformations);
      for (auto &error : checked.errors)
        error.message = "native proof lineage failed: " + error.message;
      return checked;
    }
    return optimizedMir == sourceMir ? sourceVerification
                                     : verifyMirProgram(optimizedMir);
  }();
  if (!optimizedMir.valid() || !optimizedVerification.valid()) {
    addIssue(build.issues, LoweredProgramIssueKind::InvalidOptimizedMir,
             optimizedVerification.errors.empty()
                 ? "optimized MIR is not marked valid"
                 : optimizedVerification.errors.front().message);
  }
  const FailureMetadataVerificationResult failureVerification = [&] {
    const PhaseTimeScope timeScope("lowered-verify-failure-metadata");
    return verifyFailureMetadata(optimizedMir.failureMetadata());
  }();
  if (!failureVerification.valid()) {
    addIssue(build.issues, LoweredProgramIssueKind::InvalidFailureMetadata,
             failureVerification.errors.empty()
                 ? "optimized MIR failure metadata is invalid"
                 : failureVerification.errors.front());
  }
  const MirVerificationResult optimization = [&] {
    if (nativeProof)
      return optimizedVerification;
    if (verified.optimizationCoherenceVerified &&
        sourceMir.sourceDebugProfile() == SourceDebugProfile::None)
      return MirVerificationResult{};
    const PhaseTimeScope timeScope("lowered-verify-optimization-coherence");
    return mir_detail::verifyVerifiedMirOptimizationCoherence(
        sourceMir, optimizedMir, transformations, sourceVerification.valid(),
        optimizedVerification.valid());
  }();
  if (!optimization.valid()) {
    addIssue(build.issues, LoweredProgramIssueKind::InvalidOptimization,
             optimization.errors.empty()
                 ? "optimized MIR differs from the source MIR contract"
                 : optimization.errors.front().message);
  }
  std::string frontendMismatch;
  const bool frontendMatches = [&] {
    const PhaseTimeScope timeScope("lowered-verify-frontend-instances");
    return frontendInstancesMatch(semantics, hir, sourceMir, frontendMismatch);
  }();
  if (!frontendMatches) {
    addIssue(build.issues, LoweredProgramIssueKind::FrontendMismatch,
             std::move(frontendMismatch));
  }
  if (!build.issues.empty()) {
    return build;
  }

  LoweredProgram lowered;
  lowered.nativeProof_ = std::move(nativeProof);
  if (lowered.nativeProof_)
    lowered.nativeTransformations_ = transformations;
  lowered.target_ = target;
  lowered.identities_ = persistentInstanceIdentities(semantics, hir);
  // Recompute after discovery. Editor-only omissions have no record, and
  // ambiguous concrete identities may never select a native definition.
  std::optional<PackageInstanceKeys> packageKeys;
  const auto recordedAccesses = [](const CheckedPackageEntries &record,
                                   const std::string &symbol) {
    const auto row = record.accesses.find(symbol);
    return row == record.accesses.end() ? 0 : row->second.size();
  };
  for (const auto &[id, entry] : hir.packageEntries()) {
    const auto &record = entry.record;
    if (!record || !hir.findFunctionInstance(id) ||
        !sourceMir.findFunctionInstance(id)) {
      addIssue(build.issues, LoweredProgramIssueKind::FrontendMismatch,
               "checked package entry outside the reachable program");
      return build;
    }
    const auto &f = hir.functionInstances()[id - 1];
    if (!packageKeys)
      packageKeys.emplace(semantics, hir,
                          sourceMir.omitsApplicationDefinitions());
    auto symbol = record->application
                      ? applicationContract(*packageKeys, f)
                      : packageKeys->symbol(record->scope, f.id);
    std::map<std::string, bool> rebound;
    if (!record->application)
      for (const auto &row : entry.storage) {
        const auto root = row.symbol;
        if (!root) {
          rebound.emplace(packageAnyStorage, true);
          continue;
        }
        const auto found = entry.storageNames.find(root);
        const auto name =
            found == entry.storageNames.end() ? std::string() : found->second;
        if (name.empty() || !record->symbols.contains(name) ||
            !rebound.emplace(name, row.access == AccessMode::Mutable).second ||
            (lowered.compiledModuleStorage_.contains(root) &&
             lowered.compiledModuleStorage_.at(root) != name)) {
          addIssue(build.issues, LoweredProgramIssueKind::FrontendMismatch,
                   "unbound checked package storage");
          return build;
        }
        lowered.compiledModuleStorage_.emplace(root, name);
      }
    auto effects = record->storage.find(symbol);
    if ((record->application
             ? recordedAccesses(*record, symbol) != entry.storage.size()
         : effects == record->storage.end() ? !entry.storage.empty()
                                            : effects->second != rebound) ||
        !f.bodyOmitted || !f.body.roots.empty() ||
        !sourceMir.checkedPackageDefinition(id) ||
        !optimizedMir.checkedPackageDefinition(id) ||
        sourceMir.checkedPackageDefinitions().at(id) != entry.storage ||
        optimizedMir.checkedPackageDefinitions().at(id) != entry.storage ||
        sourceMir.importedWithoutAmbientStorage(id) != entry.storage.empty() ||
        optimizedMir.importedWithoutAmbientStorage(id) !=
            entry.storage.empty() ||
        lowered.identities_.functions.at(f.id - 1).empty() || symbol.empty() ||
        !record->symbols.contains(symbol) ||
        entry.mayRaise == record->unfailing.contains(symbol) ||
        sourceMir.functionInstances().at(f.id - 1).mayRaiseDefinedFailure !=
            entry.mayRaise) {
      addIssue(build.issues, LoweredProgramIssueKind::FrontendMismatch,
               "inconsistent checked package instance");
      return build;
    }
    lowered.packageEntries_.emplace(f.id, record->application
                                              ? record->definitions.at(symbol)
                                              : std::move(symbol));
  }
  const auto bindLifecycle = [&](MirBodyKind kind, const auto &rows,
                                 auto symbolOf, const auto &instances,
                                 const auto &identities, auto bound,
                                 auto &output) {
    for (const auto &[id, entry] : rows) {
      if (!packageKeys)
        packageKeys.emplace(semantics, hir,
                            sourceMir.omitsApplicationDefinitions());
      if (!id || id > instances.size() || id > identities.size() ||
          !entry.record ||
          (!entry.storage.empty() && !entry.record->application))
        return false;
      const auto storage = [&](const MirProgram &program) {
        const auto row = program.lifecycleStorage().find({kind, id});
        return row == program.lifecycleStorage().end()
                   ? entry.storage.empty()
                   : row->second == entry.storage;
      };
      const auto &instance = instances[id - 1];
      auto symbol = symbolOf(*packageKeys, entry.record->scope, id);
      if (symbol.empty() || !entry.record->symbols.contains(symbol) ||
          entry.mayRaise == entry.record->unfailing.contains(symbol) ||
          identities[id - 1].empty() || !instance.bodyOmitted ||
          !instance.body.roots.empty() || !storage(sourceMir) ||
          !storage(optimizedMir) ||
          recordedAccesses(*entry.record, symbol) != entry.storage.size() ||
          !bound(sourceMir, id, entry.mayRaise) ||
          !bound(optimizedMir, id, entry.mayRaise))
        return false;
      output.emplace(id, entry.record->application
                             ? entry.record->definitions.at(symbol)
                             : std::move(symbol));
    }
    return true;
  };
  if (!bindLifecycle(
          MirBodyKind::Constructor, hir.packageConstructors(),
          [](auto &keys, const auto &scope, auto id) {
            return keys.constructor(scope, id);
          },
          hir.constructorInstances(), lowered.identities_.constructors,
          [](const MirProgram &program, auto id, bool mayRaise) {
            const auto *instance = program.findConstructorInstance(id);
            return instance && program.packageConstructor(id) &&
                   instance->mayRaiseDefinedFailure == mayRaise &&
                   instance->definitionKind == MirDefinitionKind::Declaration;
          },
          lowered.packageConstructors_) ||
      !bindLifecycle(
          MirBodyKind::Destructor, hir.packageDestructors(),
          [](auto &keys, const auto &scope, auto id) {
            return keys.destructor(scope, id);
          },
          hir.destructorInstances(), lowered.identities_.destructors,
          [](const MirProgram &program, auto id, bool mayRaise) {
            const auto *instance = program.findDestructorInstance(id);
            return instance && program.packageDestructor(id) &&
                   instance->mayRaiseDefinedFailure == mayRaise &&
                   instance->definitionKind == MirDefinitionKind::Declaration;
          },
          lowered.packageDestructors_) ||
      !bindLifecycle(
          MirBodyKind::Lambda, hir.packageLambdas(),
          [](auto &keys, const auto &, auto id) { return keys.lambda(id); },
          hir.lambdaInstances(), lowered.identities_.lambdas,
          [](const MirProgram &program, auto id, bool mayRaise) {
            const auto *instance = program.findLambda(id);
            return instance && program.packageLambda(id) &&
                   instance->mayRaise() == mayRaise &&
                   instance->definitionKind == MirDefinitionKind::Declaration;
          },
          lowered.packageLambdas_)) {
    addIssue(build.issues, LoweredProgramIssueKind::FrontendMismatch,
             "inconsistent checked package constructor or destructor");
    return build;
  }
  lowered.programKind_ = optimizedMir.programKind();
  if (const std::optional<MirEmbeddingPlan> &embedding =
          optimizedMir.embeddingPlan()) {
    LoweredEmbeddingPlan plan{.abiVersion = embedding->abiVersion};
    plan.exports.reserve(embedding->exports.size());
    for (const MirEmbeddingExport &selected : embedding->exports) {
      plan.exports.push_back({.declaration = selected.declaration,
                              .function = selected.function,
                              .qualifiedName = selected.qualifiedName,
                              .symbol = selected.symbol,
                              .returnType = selected.returnType,
                              .parameterTypes = selected.parameterTypes,
                              .requestSource = selected.requestSource});
    }
    lowered.embeddingPlan_ = std::move(plan);
  }
  const PhaseTimeScope collectScope("lowered-collect");
  lowered.declarations_ = DeclarationCollector(semantics, target, hir)
                              .collect(program.declarations());
  for (LoweredDeclaration &declaration : lowered.declarations_) {
    auto *enumeration =
        std::get_if<LoweredEnumDeclaration>(&declaration.payload);
    if (enumeration == nullptr || !enumeration->payload) {
      continue;
    }
    const auto hirEnumeration = std::find_if(
        hir.enumDeclarations().begin(), hir.enumDeclarations().end(),
        [&](const HirEnum &candidate) {
          return candidate.type == enumeration->type;
        });
    const MirPayloadEnum *mirEnumeration =
        optimizedMir.findPayloadEnum(enumeration->type);
    if (hirEnumeration == hir.enumDeclarations().end() ||
        mirEnumeration == nullptr ||
        hirEnumeration->enumerators.size() != enumeration->enumerators.size() ||
        mirEnumeration->variants.size() != enumeration->enumerators.size()) {
      addIssue(build.issues, LoweredProgramIssueKind::FrontendMismatch,
               "payload enum lacks matching HIR/MIR lifecycle authority");
      continue;
    }
    enumeration->traits = mirEnumeration->traits;
    enumeration->requiresActiveCleanup = mirEnumeration->requiresActiveCleanup;
    for (std::size_t index = 0; index < enumeration->enumerators.size();
         ++index) {
      enumeration->enumerators[index].payloadRequiresActiveCleanup =
          mirEnumeration->variants[index].payloadRequiresActiveCleanup;
    }
  }

  lowered.symbols_.reserve(semantics.database().symbols().size() +
                           hir.instanceSymbols().size());
  const auto retainSymbol = [&](const SymbolRecord &symbol) {
    lowered.symbols_.push_back(
        {.id = symbol.id,
         .kind = symbol.kind,
         .name = symbol.name,
         .qualifiedName = symbol.qualifiedName,
         .sourceUnit = symbol.sourceUnit,
         .nameSource = symbol.nameSpan,
         .declarationSource = symbol.declarationSpan,
         .definitionSource = symbol.definitionSpan,
         .type = symbol.type,
         .traits = symbol.traits,
         .access = symbol.access,
         .mutableBinding = symbol.mutableBinding,
         .defaultLibrary = symbol.defaultLibrary,
         .staticMember = symbol.staticMember,
         .internalLinkage = symbol.internalLinkage,
         .generated = symbol.generated,
         .compilerPrivate = symbol.compilerPrivate,
         .instanceDependentType = symbol.instanceDependentType});
  };
  for (const SymbolRecord &symbol : semantics.database().symbols()) {
    // Source unit 0 marks an identity reserved by late demand; it names no
    // declaration.
    if (symbol.sourceUnit != 0 && !semantics.isRecordedStatic(symbol.id) &&
        !(symbol.kind == SymbolKind::LocalVariable &&
          symbol.type == SemanticType::Unknown &&
          semantics.isUnreachedPreambleRecoveryLocal(symbol.id)))
      retainSymbol(symbol);
  }
  for (const SymbolRecord &symbol : hir.instanceSymbols()) {
    retainSymbol(symbol);
  }

  lowered.classInstances_.reserve(hir.classInstances().size());
  for (const HirClassInstance &instance : hir.classInstances()) {
    lowered.classInstances_.push_back(
        {.id = instance.id,
         .sourceUnit = instance.sourceUnit,
         .declaration = instance.declaration,
         .typeArguments = instance.typeArguments,
         .valueArguments = instance.valueArguments,
         .virtualDispatch = loweredVirtualDispatch(instance.virtualDispatch),
         .source = instance.source == nullptr
                       ? SourceSpan{}
                       : tokenSpan(instance.source->name())});
  }
  lowered.functionInstances_.reserve(hir.functionInstances().size());
  for (const HirFunctionInstance &instance : hir.functionInstances()) {
    lowered.functionInstances_.push_back(
        {.id = instance.id,
         .sourceUnit = instance.sourceUnit,
         .declaration = instance.declaration,
         .owner = instance.owner,
         .typeArguments = instance.typeArguments,
         .valueArguments = instance.valueArguments,
         .instantiationSource = instance.instantiationSite,
         .source = instance.source == nullptr
                       ? SourceSpan{}
                       : tokenSpan(instance.source->name())});
  }
  lowered.constructorInstances_.reserve(hir.constructorInstances().size());
  for (const HirConstructorInstance &instance : hir.constructorInstances()) {
    const auto *sourceConstructor =
        sourceMir.findConstructorInstance(instance.id);
    lowered.constructorInstances_.push_back(
        {.id = instance.id,
         .sourceUnit = instance.sourceUnit,
         .declaration = instance.declaration,
         .owner = instance.owner,
         .typeArguments = instance.typeArguments,
         .valueArguments = instance.valueArguments,
         .parameterTypes = instance.parameterTypes,
         .dispatchState = sourceConstructor ? sourceConstructor->dispatchState
                                            : std::nullopt,
         .instantiationSource = instance.instantiationSite,
         .source = instance.source == nullptr
                       ? SourceSpan{}
                       : tokenSpan(instance.source->name())});
  }
  lowered.destructorInstances_.reserve(hir.destructorInstances().size());
  for (const HirDestructorInstance &instance : hir.destructorInstances()) {
    lowered.destructorInstances_.push_back(
        {.id = instance.id,
         .sourceUnit = instance.sourceUnit,
         .owner = instance.owner,
         .source = instance.source == nullptr
                       ? SourceSpan{}
                       : tokenSpan(instance.source->tilde())});
  }
  lowered.lambdaInstances_.reserve(hir.lambdaInstances().size());
  for (const HirLambda &instance : hir.lambdaInstances()) {
    LoweredLambdaInstance loweredLambda{
        .id = instance.id,
        .declaration = instance.declaration,
        .type = instance.type,
        .returnType = instance.returnType,
        .parameters = lowerLambdaParameters(instance),
        .traits = instance.traits,
        .source = instance.source == nullptr
                      ? SourceSpan{}
                      : tokenSpan(instance.source->bracket())};
    loweredLambda.captures.reserve(instance.captures.size());
    for (std::size_t index = 0; index < instance.captures.size(); ++index) {
      const LambdaCaptureInfo &capture = instance.captures[index];
      loweredLambda.captures.push_back(
          {.symbol = capture.bindingSymbol,
           .name = capture.capture.lexeme,
           .type = capture.type,
           .traits = capture.traits,
           .mode = capture.mode,
           .requiresActiveCleanup =
               index < instance.captureRequiresActiveCleanup.size() &&
               instance.captureRequiresActiveCleanup[index]});
    }
    lowered.lambdaInstances_.push_back(std::move(loweredLambda));
  }

  for (const MirBodyAddress address : enumerateMirBodyAddresses(optimizedMir)) {
    const std::optional<LoweredBodyIdentity> identity =
        captureBodyIdentity(optimizedMir, hir, address);
    if (!identity) {
      addIssue(build.issues, LoweredProgramIssueKind::InvalidBodyInventory,
               "optimized MIR body lacks a stable lowered identity", address);
      continue;
    }
    lowered.bodies_.push_back(
        {.identity = *identity, .role = bodyRole(optimizedMir, *identity)});
    auto &debug = lowered.bodies_.back().sourceDebug;
    const auto &mir = *findMirBody(optimizedMir, address);
    debug.collection = mir.sourceDebug.collection;
    if (mir.sourceDebug.tables) {
      debug.tables = std::make_unique<LoweredSourceDebugTables>();
      debug.tables->domain = mir.placeDomain;
      debug.tables->scopes = mir.sourceDebug.tables->scopes;
      debug.tables->locals = mir.sourceDebug.tables->locals;
      debug.tables->locations = captureSourceLocations(mir);
      debug.tables->valueRanges = lowered_detail::deriveSourceValueRanges(mir);
      if (auto ranges = lowered_detail::deriveSourceRanges(
              optimizedMir, address, lowered.nativeProof_.get())) {
        debug.tables->ranges = std::move(*ranges);
        debug.tables->fragments = lowered_detail::deriveSourceFragments(
            optimizedMir, address, debug.tables->ranges);
        debug.tables->parameterFragments =
            lowered_detail::deriveSourceParameterFragments(
                optimizedMir, address, lowered.nativeProof_.get());
      } else
        addIssue(build.issues, LoweredProgramIssueKind::InvalidBodyInventory,
                 "source-local ranges require valid current MIR availability",
                 address);
    }
  }

  DerivedGeneratedGraph graph = deriveGeneratedGraph(
      optimizedMir, lowered.declarations_, lowered.constructorInstances_);
  lowered.generatedItems_ = std::move(graph.items);
  for (auto &[address, roots] : graph.bodyRoots) {
    if (LoweredBody *body = findBody(lowered.bodies_, address)) {
      body->requiredGeneratedItems = std::move(roots);
    }
  }
  for (auto &[declaration, roots] : graph.declarationRoots) {
    if (LoweredDeclaration *row =
            findDeclaration(lowered.declarations_, declaration)) {
      row->requiredGeneratedItems = std::move(roots);
    }
  }
  if (!build.issues.empty()) {
    return build;
  }

  if (ownedMir)
    lowered.mir_ = std::move(*ownedMir);
  else
    lowered.mir_ = optimizedMir;
  lowered.indexDeclarations();
  // Checking the program again tests the compiler, not the source, with either
  // borrow checker.
  if (loweredProgramSealValidation()) {
    const PhaseTimeScope timeScope("lowered-verify-contents");
    build.issues = lowered_detail::verifyLoweredProgramContents(lowered);
  }
  if (build.issues.empty()) {
    // Checking a seal immediately after computing it from the same value would
    // print the whole program a second time without testing anything.
    if (loweredProgramSealValidation()) {
      lowered.constructionSeal_ = constructionSeal(lowered);
    }
    build.program.emplace(std::move(lowered));
  }
  return build;
}
} // namespace lang
