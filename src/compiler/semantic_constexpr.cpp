#include "semantic_analyzer_impl.h"

#include "failure_metadata_session.h"
#include "gti/hir.h"
#include "gti/mir_constant_evaluator.h"
#include "gti/mir_verification_cache.h"
#include "gti/staged_dependency_cache.h"
#include "mir_staged_program_codec.h"
#include "mir_verification_session.h"
#include "staged_dependency_results.h"
#include "staged_mir_program.h"
#include "staged_region_check.h"
#include "verified_macro_unit.h"
#include <cstdio>
#include <cstdlib>

#include <algorithm>
#include <chrono>
#include <functional>
#include <llvm/ADT/ScopeExit.h>
#include <map>
#include <random>
#include <ranges>
#include <span>

namespace lang {
namespace {
// An ordinal in a constant (field, class or enum) must still identify the
// same declaration in this program. Bind to an immutable source location as
// well as the ordinal. Never persist interpreter objects or addresses.
struct DependencyBindings {
  const SemanticModel &model;
  const StagedDependencyCache &cache;
  std::string identity;
  // Whether an edit can change what one of them runs.
  bool editable = false;

  bool bind(SourceUnitId unit, std::size_t offset, std::size_t id) {
    if (!cache.fixed(unit))
      return false;
    editable |= !cache.uneditable(unit);
    identity += std::to_string(unit) + ":" + std::to_string(offset) + ":" +
                std::to_string(id) + ";";
    return true;
  }

  bool enumeration(EnumId id) {
    const auto *info = model.findEnumType(id);
    return info && info->declaration &&
           bind(info->sourceUnit, info->declaration->name().position, id);
  }

  static bool concrete(const CompileTimeValue &v) {
    return v.kind == CompileTimeValue::UInt64 && !v.expression;
  }
  bool type(const SemanticType &t) {
    if (t.kind == SemanticType::Unknown ||
        (t.genericParameterId &&
         !(t.kind == SemanticType::TypePack && t.concretePack)) ||
        t.arrayLengthParameterId || t.projectionConcept || t.functionId ||
        t.lambdaId || t.kind == SemanticType::TypeName ||
        t.kind == SemanticType::TypeParameter ||
        (t.kind == SemanticType::TypePack && !t.concretePack) ||
        !std::ranges::all_of(t.valueArguments, concrete))
      return false;
    if (t.kind == SemanticType::Class) {
      const auto *info = model.findClassType(t.classId);
      if (!info || !info->declaration ||
          !bind(info->sourceUnit, info->declaration->name().position,
                t.classId))
        return false;
    } else if (t.kind == SemanticType::Enum && !enumeration(t.enumId)) {
      return false;
    }
    return std::ranges::all_of(t.arguments,
                               [&](const auto &arg) { return type(arg); });
  }

  bool value(const ConstantValue &v) {
    if (const auto *e = std::get_if<ConstantEnum>(&v))
      return enumeration(e->enumId);
    const auto *a = std::get_if<ConstantAggregateValue>(&v);
    if (!a)
      return true;
    if (!a->value || !a->value->exactType || a->value->staticAddress)
      return false;
    const auto &n = *a->value;
    if ((n.kind != ConstantAggregateKind::Array &&
         n.kind != ConstantAggregateKind::Object &&
         n.kind != ConstantAggregateKind::PayloadEnum) ||
        !type(*n.exactType))
      return false;
    for (const auto &field : n.fields) {
      const auto *symbol = model.database().findSymbol(field.symbol);
      if (!symbol || symbol->generated || symbol->expansion ||
          !bind(symbol->sourceUnit, symbol->nameSpan.start, field.symbol) ||
          !value(field.value))
        return false;
    }
    return std::ranges::all_of(n.elements,
                               [&](const auto &e) { return value(e); });
  }
};

// A selected signature may have a concrete outer kind while its layout or
// specialization still depends on a generic value. Keep this broader query
// separate from the type-parameter-only predicate used by type resolution.
bool hasUnresolvedImmediateInput(const SemanticType &type) {
  return type.kind == SemanticType::TypeParameter ||
         (type.kind == SemanticType::TypePack && !type.concretePack) ||
         type.arrayLengthParameterId != 0 ||
         std::any_of(type.valueArguments.begin(), type.valueArguments.end(),
                     [](const CompileTimeValue &value) {
                       return value.kind == CompileTimeValue::Parameter;
                     }) ||
         std::any_of(type.arguments.begin(), type.arguments.end(),
                     hasUnresolvedImmediateInput);
}

// A staging request borrows its already-owned arguments. Failed effect
// journals are uncommon; do not allocate an owning key merely to check an
// empty journal on every ordinary constant-evaluation call.
struct StagedInstanceKeyView {
  InstanceAnalysisKind kind = InstanceAnalysisKind::Function;
  std::size_t declaration = 0;
  std::span<const SemanticType> ownerTypes;
  std::span<const CompileTimeValue> ownerValues;
  std::span<const SemanticType> types;
  std::span<const CompileTimeValue> values;
};

InstanceAnalysisKey ownedStagedInstanceKey(const StagedInstanceKeyView &view) {
  return {.kind = view.kind,
          .declaration = view.declaration,
          .classTypes = {view.ownerTypes.begin(), view.ownerTypes.end()},
          .classValues = {view.ownerValues.begin(), view.ownerValues.end()},
          .types = {view.types.begin(), view.types.end()},
          .values = {view.values.begin(), view.values.end()}};
}

struct StagedHash {
  std::size_t value = 0;
  void add(std::size_t next) {
    value ^= next + std::size_t{0x9e3779b9} + (value << 6) + (value >> 2);
  }
  void type(const SemanticType &type) {
    add(type.kind);
    add(type.classId);
    add(type.enumId);
    add(type.genericParameterId);
    add(type.functionId);
    add(type.arrayLength);
    add(type.arguments.size());
    for (const auto &argument : type.arguments)
      this->type(argument);
    add(type.valueArguments.size());
    for (const auto &argument : type.valueArguments)
      add(argument.value);
  }
  void constant(const ConstantValue &value) {
    add(value.index());
    if (const auto *integer = std::get_if<ConstantInteger>(&value)) {
      add(integer->magnitude);
      add(integer->negative);
    } else if (const auto *text = constantText(value)) {
      add(std::hash<std::string_view>{}(*text));
    } else if (const auto *flag = std::get_if<bool>(&value)) {
      add(*flag);
    } else if (const auto *enumerator = std::get_if<ConstantEnum>(&value)) {
      add(enumerator->enumId);
      add(enumerator->value.magnitude);
    } else if (const auto *aggregate =
                   std::get_if<ConstantAggregateValue>(&value);
               aggregate != nullptr && aggregate->value != nullptr) {
      add(static_cast<std::size_t>(aggregate->value->kind));
      add(aggregate->value->identity);
      add(aggregate->value->variant);
      if (aggregate->value->packedBytes)
        add(std::hash<std::string>{}(*aggregate->value->packedBytes));
      if (const auto &address = aggregate->value->staticAddress) {
        add(address->symbol);
        for (const auto &projection : address->path) {
          add(projection.field);
          add(projection.index);
        }
        add(address->arrayOffset.has_value());
        add(address->arrayOffset.value_or(0));
      }
      for (const auto &element : aggregate->value->elements)
        constant(element);
      for (const auto &field : aggregate->value->fields) {
        add(field.symbol);
        constant(field.value);
      }
    }
  }
};

// Read-only traits do not require a fork. Allocate the isolated analysis
// snapshot only if ordinary HIR discovery actually requests an instance.
class StagedInstanceProvider final : public SemanticInstanceProvider {
public:
  // Staging never completes a primary body mid-lowering: it records the
  // need, and the enclosing attempt completes the body and repeats.
  std::function<void(const FunctionDecl &)> needPrimaryBody;
  // The open scope through which the lowering reads the enclosing analyzer's
  // model, if it does.
  const StagedModelReading *reading = nullptr;
  bool analyzeDemandedPrimaryBody(const FunctionDecl &body) override {
    if (needPrimaryBody)
      needPrimaryBody(body);
    return false;
  }
  using ValidateResult = std::function<void(const StagedInstanceKeyView &,
                                            SemanticInstanceAnalysis &)>;
  using InstanceRequest =
      std::function<SemanticInstanceAnalysis(SemanticInstanceProvider &)>;
  using Analyze = std::function<SemanticInstanceAnalysis(
      const StagedInstanceKeyView &, const InstanceRequest &)>;
  StagedInstanceProvider(const SemanticInstanceProvider &facts, Analyze analyze,
                         ValidateResult validate)
      : facts(facts), analyze(std::move(analyze)),
        validate(std::move(validate)) {}
  std::size_t genericInstanceLimit() const override {
    return facts.genericInstanceLimit();
  }
  // These facts come from the enclosing analyzer, which reads its own model.
  SemanticTypeTraits traitsFor(const SemanticType &type) const override {
    const StagedModelReading::Suspended own(reading);
    return facts.traitsFor(type);
  }
  bool requiresActiveCleanupFor(const SemanticType &type) const override {
    const StagedModelReading::Suspended own(reading);
    return facts.requiresActiveCleanupFor(type);
  }
  std::optional<EnumTypeInfo>
  enumTypeFor(const SemanticType &type) const override {
    const StagedModelReading::Suspended own(reading);
    return facts.enumTypeFor(type);
  }
  bool lifecycleBoundBorrowCarrierFor(const SemanticType &type) const override {
    const StagedModelReading::Suspended own(reading);
    return facts.lifecycleBoundBorrowCarrierFor(type);
  }
  SemanticType computedType(SemanticType type) const override {
    const StagedModelReading::Suspended own(reading);
    return facts.computedType(std::move(type));
  }
  SemanticInstanceAnalysis analyzeFunctionInstance(
      FunctionId id, const std::vector<SemanticType> &ownerTypes,
      const std::vector<CompileTimeValue> &ownerValues,
      const std::vector<SemanticType> &types,
      const std::vector<CompileTimeValue> &values) override {
    const StagedInstanceKeyView key{.kind = InstanceAnalysisKind::Function,
                                    .declaration = id,
                                    .ownerTypes = ownerTypes,
                                    .ownerValues = ownerValues,
                                    .types = types,
                                    .values = values};
    auto result = analyze(key, [&](SemanticInstanceProvider &worker) {
      return worker.analyzeFunctionInstance(id, ownerTypes, ownerValues, types,
                                            values);
    });
    validate(key, result);
    return result;
  }
  SemanticInstanceAnalysis analyzeConstructorInstance(
      ConstructorId id, const std::vector<SemanticType> &ownerTypes,
      const std::vector<CompileTimeValue> &ownerValues,
      const std::vector<SemanticType> &types,
      const std::vector<CompileTimeValue> &values) override {
    const StagedInstanceKeyView key{.kind = InstanceAnalysisKind::Constructor,
                                    .declaration = id,
                                    .ownerTypes = ownerTypes,
                                    .ownerValues = ownerValues,
                                    .types = types,
                                    .values = values};
    auto result = analyze(key, [&](SemanticInstanceProvider &worker) {
      return worker.analyzeConstructorInstance(id, ownerTypes, ownerValues,
                                               types, values);
    });
    validate(key, result);
    return result;
  }
  SemanticInstanceAnalysis analyzeDestructorInstance(
      ClassId id, const std::vector<SemanticType> &types,
      const std::vector<CompileTimeValue> &values) override {
    const StagedInstanceKeyView key{.kind = InstanceAnalysisKind::Destructor,
                                    .declaration = id,
                                    .ownerTypes = types,
                                    .ownerValues = values};
    auto result = analyze(key, [&](SemanticInstanceProvider &worker) {
      return worker.analyzeDestructorInstance(id, types, values);
    });
    validate(key, result);
    return result;
  }
  SemanticInstanceAnalysis analyzeClassFieldInitializers(
      ClassId id, const std::vector<SemanticType> &types,
      const std::vector<CompileTimeValue> &values) override {
    const StagedInstanceKeyView key{
        .kind = InstanceAnalysisKind::ClassFieldInitializers,
        .declaration = id,
        .ownerTypes = types,
        .ownerValues = values};
    auto result = analyze(key, [&](SemanticInstanceProvider &worker) {
      return worker.analyzeClassFieldInitializers(id, types, values);
    });
    validate(key, result);
    return result;
  }

private:
  const SemanticInstanceProvider &facts;
  Analyze analyze;
  ValidateResult validate;
};
} // namespace

// A staged worker is rebuilt whenever its visible declaration/body inventory
// changes. Keep only deltas whose effects are entirely in their returned
// model, and validate their recorded base reads again at each use.
struct SemanticVisitor::Impl::StagedInstanceMemo {
  static constexpr std::size_t maximumEntries = 256;
  static constexpr std::size_t maximumBytes = 16U * 1024U * 1024U;
  struct Entry {
    SemanticModel model;
    std::size_t bytes = 0;
    std::size_t lastUse = 0;
  };
  std::unordered_map<InstanceAnalysisKey, Entry, InstanceAnalysisKeyHash> rows;
  std::size_t bytes = 0;
  std::size_t clock = 0;

  Entry *find(const InstanceAnalysisKey &key) {
    const auto found = rows.find(key);
    if (found == rows.end())
      return nullptr;
    found->second.lastUse = ++clock;
    return &found->second;
  }

  void remember(InstanceAnalysisKey key, SemanticModel model) {
    const std::size_t cost = model.estimatedInstanceBytes() + sizeof(Entry) +
                             sizeof(InstanceAnalysisKey);
    if (cost > maximumBytes)
      return;
    if (auto old = rows.find(key); old != rows.end()) {
      bytes -= old->second.bytes;
      rows.erase(old);
    }
    while (!rows.empty() &&
           (rows.size() >= maximumEntries || bytes > maximumBytes - cost)) {
      const auto oldest = std::min_element(
          rows.begin(), rows.end(), [](const auto &left, const auto &right) {
            return left.second.lastUse < right.second.lastUse;
          });
      bytes -= oldest->second.bytes;
      rows.erase(oldest);
    }
    bytes += cost;
    rows.emplace(std::move(key), Entry{std::move(model), cost, ++clock});
  }
};

auto SemanticVisitor::Impl::insideImmediateFunction() const -> bool {
  if (currentProgramEffectOwner.kind == ProgramEffectOwnerKind::Function) {
    const auto *enclosing =
        semanticModel.findFunction(currentProgramEffectOwner.id);
    return enclosing && enclosing->bodyDeclaration()->isConsteval();
  }
  if (currentProgramEffectOwner.kind == ProgramEffectOwnerKind::Constructor) {
    const auto *enclosing = programConstructor(currentProgramEffectOwner.id);
    return enclosing && enclosing->declaration &&
           enclosing->declaration->isConsteval();
  }
  return false;
}

auto SemanticVisitor::Impl::immediateConstructionDependent(
    const ResolvedConstructionInfo &construction) const -> bool {
  bool dependent = hasUnresolvedImmediateInput(construction.constructedType);
  for (const auto &type : construction.parameterTypes)
    dependent |= hasUnresolvedImmediateInput(type);
  for (const auto &type : construction.typeArguments)
    dependent |= hasUnresolvedImmediateInput(type);
  for (const auto &value : construction.valueArguments)
    dependent |= value.kind == CompileTimeValue::Parameter;
  return dependent;
}

auto SemanticVisitor::Impl::reportImmediateEvaluationFailure(
    const Token &site, const Token &declaration,
    const ConstexprEvaluation &result) -> void {
  report(site, "Consteval invocation must be evaluated during compilation.",
         "GTI-S2057");
  auto &diagnostic = diagnostics.back();
  const bool panicked = result.failure == ConstantEvaluationFailure::Panicked;
  if (!result.detail.empty() && !panicked)
    diagnostic.hints.push_back(result.detail);
  switch (result.failure) {
  case ConstantEvaluationFailure::ResourceLimit:
    diagnostic.hints.emplace_back(
        result.limitHint.empty()
            ? "Immediate evaluation exceeded the shared step or call-depth "
              "limit."
            : result.limitHint);
    break;
  case ConstantEvaluationFailure::DivisionByZero:
  case ConstantEvaluationFailure::ModuloByZero:
    diagnostic.hints.emplace_back(
        "Constant evaluation encountered a zero divisor.");
    break;
  case ConstantEvaluationFailure::IntegerOverflow:
    diagnostic.hints.emplace_back(
        "Constant evaluation overflowed the checked integer domain.");
    break;
  case ConstantEvaluationFailure::ConversionOutOfRange:
    diagnostic.hints.emplace_back(
        "The constant conversion is outside the target type's range.");
    break;
  case ConstantEvaluationFailure::RuntimeOnlyCall:
    diagnostic.hints.emplace_back(runtimeOnlyCallHint);
    break;
  default:
    break;
  }
  diagnostic.related.push_back(
      {tokenSpan(result.location),
       panicked ? compileTimePanicText(result.detail)
       : result.failure == ConstantEvaluationFailure::RuntimeOnlyCall
           ? "This call cannot run during compilation."
       : result.failure == ConstantEvaluationFailure::NonConstantReference
           ? "This expression depends on a runtime value."
           : "Constant evaluation failed at this operation."});
  diagnostic.related.push_back(
      {tokenSpan(declaration), "Immediate declaration is here."});
  result.trace.appendTo(diagnostic);
}

// Immediate invocations are a semantic requirement. The existing staged
// executor owns execution; only its persistable result crosses into runtime IR.
auto SemanticVisitor::Impl::enforceImmediateInvocation(const Expr &expression,
                                                       bool contextual)
    -> void {
  const FunctionDecl *function = nullptr;
  const ConstructorDecl *constructor = nullptr;
  FunctionId selectedFunction = 0;
  bool dependent = false;
  SemanticType invocationType = SemanticType::Unknown;
  if (const auto *call = exprAs<Call>(&expression)) {
    if (const auto *resolved = semanticModel.findCall(*call)) {
      const auto *info = semanticModel.findFunction(resolved->function);
      function = info ? info->bodyDeclaration() : resolved->declaration;
      selectedFunction = resolved->function;
      invocationType = resolved->returnType;
      dependent = hasUnresolvedImmediateInput(resolved->returnType) ||
                  hasUnresolvedImmediateInput(resolved->dispatchOwner);
      for (const auto &type : resolved->parameterTypes)
        dependent |= hasUnresolvedImmediateInput(type);
      for (const auto &type : resolved->typeArguments)
        dependent |= hasUnresolvedImmediateInput(type);
      for (const auto &value : resolved->valueArguments)
        dependent |= value.kind == CompileTimeValue::Parameter;
    }
  }
  if (const auto *resolved = semanticModel.findOperator(expression)) {
    const auto *info = semanticModel.findFunction(resolved->function);
    function = info ? info->bodyDeclaration() : resolved->declaration;
    selectedFunction = resolved->function;
    invocationType = resolved->returnType;
    dependent |= hasUnresolvedImmediateInput(resolved->returnType) ||
                 hasUnresolvedImmediateInput(resolved->dispatchOwner);
    for (const auto &type : resolved->parameterTypes)
      dependent |= hasUnresolvedImmediateInput(type);
  }
  const auto *construction =
      contextual ? semanticModel.findContextualConstruction(expression)
                 : semanticModel.findConstruction(expression);
  if (const auto *resolved = construction) {
    constructor = resolved->declaration;
    dependent |= immediateConstructionDependent(*resolved);
  }
  const auto *conversion =
      contextual ? semanticModel.findContextualConversion(expression) : nullptr;
  if (conversion) {
    const auto *info = semanticModel.findFunction(conversion->function);
    function = info ? info->bodyDeclaration() : conversion->declaration;
    selectedFunction = conversion->function;
    invocationType = conversion->returnType;
    dependent |= hasUnresolvedImmediateInput(conversion->returnType) ||
                 hasUnresolvedImmediateInput(conversion->dispatchOwner);
    for (const auto &type : conversion->parameterTypes)
      dependent |= hasUnresolvedImmediateInput(type);
  }
  if (!(function && function->isConsteval()) &&
      !(constructor && constructor->isConsteval()))
    return;

  if (insideImmediateFunction())
    return;
  if (dependent)
    return; // Concrete semantic reanalysis owns dependent invocation checks.

  const auto type = conversion ? conversion->returnType
                    : contextual && construction
                        ? construction->constructedType
                        : semanticModel.typeOf(expression);
  const bool voidStatement =
      type == SemanticType::Void && function != nullptr &&
      constructor == nullptr && !contextual && selectedFunction != 0 &&
      macroStatementContext != nullptr &&
      macroStatementContext->expression().get() == &expression;
  const Token site = expressionToken(expression);
  ConstexprInterpreter context = makeConstexprInterpreter();
  context.requireMir = true;
  context.recordValues = false;
  context.allowVoidCompletion = voidStatement;
  context.immediateRoot = &expression;
  ConstexprEvaluation result;
  bool hasAddress = false;
  if (type == SemanticType::Void && !voidStatement) {
    result = constexprFailure(
        site, ConstantEvaluationFailure::UnsupportedType,
        "An immediate void call must be a standalone expression statement.");
  } else if (invocationType.kind == SemanticType::Reference ||
             (type != SemanticType::Void &&
              (!isSupportedConstexprType(type, false, nullptr, false,
                                         &hasAddress) ||
               hasAddress))) {
    result = constexprFailure(
        site, ConstantEvaluationFailure::UnsupportedType,
        "An immediate invocation must publish a supported value, without "
        "stored references or active cleanup.");
  } else if (conversion) {
    const ResolvedCallInfo call{.function = conversion->function,
                                .declaration = conversion->declaration,
                                .returnType = conversion->returnType,
                                .parameterTypes = conversion->parameterTypes,
                                .dispatch = conversion->dispatch,
                                .dispatchOwner = conversion->dispatchOwner,
                                .receiverMode = conversion->receiverMode};
    result =
        evaluateConstexprCall(expression, call, &expression, {}, site, context);
  } else if (construction &&
             (contextual || (!exprAs<Call>(&expression) &&
                             !exprAs<DirectInitializer>(&expression)))) {
    // A contextual initializer, including exact nullptr construction, is the
    // constructor's sole explicit argument as well as its result source node.
    // Evaluate that underlying operand once rather than treating the node as
    // an ordinary constructor-call syntax with its own argument list.
    result = evaluateConstexprConstruction(&expression, *construction, {}, site,
                                           context, &expression);
  } else {
    result = evaluateConstexprExpression(expression, context);
  }
  if (result.genericDependency)
    return; // Argument values can depend on generics with concrete signatures.
  if (!result.value && !result.voidCompletion) {
    describeLimitExhaustion(result, context);
    reportImmediateEvaluationFailure(
        site, constructor ? constructor->name() : function->name(), result);
    return;
  }
  if (result.voidCompletion) {
    semanticModel.recordImmediateVoidCompletion(*macroStatementContext,
                                                expression, selectedFunction);
    semanticModel.recordDefinedFailure(expression, {});
    discardImmediateProgramEffects(expression);
    return;
  }
  semanticModel.recordImmediateInvocation(
      expression, {.info = expressionInfo(type), .value = *result.value});
  semanticModel.recordDefinedFailure(expression, {});
  discardImmediateProgramEffects(expression);
}

SemanticVisitor::Impl::SemanticCatalog::SemanticCatalog(
    const SemanticCatalog &other) {
  *this = other;
}

namespace {
template <class Catalog, class Candidate>
auto ownedCallableRecord(const Catalog &catalog, const Candidate &candidate)
    -> decltype(candidate.declarationRecord) {
  if (candidate.declarationRecord == nullptr)
    return candidate.declarationRecord;
  const auto &index = catalog.callables().bySyntax;
  const auto owned = index.find(candidate.declarationRecord->syntax);
  if (owned == index.end())
    throw std::logic_error(
        "copied callable candidate lacks an owned declaration");
  return owned->second;
}
} // namespace

auto SemanticVisitor::Impl::SemanticCatalog::rebindsCallables(
    const Symbol &symbol) const -> bool {
  return std::any_of(symbol.overloads.begin(), symbol.overloads.end(),
                     [&](const auto &candidate) {
                       return ownedCallableRecord(*this, candidate) !=
                              candidate.declarationRecord;
                     }) ||
         (sealed && symbol.overloads.freezable());
}

auto SemanticVisitor::Impl::SemanticCatalog::rebindCallables(
    Symbol &symbol) const -> void {
  // A sealed worker usually has the source's very same records. Editing
  // even one already-bound frozen overload set would copy every signature.
  if (std::any_of(symbol.overloads.begin(), symbol.overloads.end(),
                  [&](const auto &candidate) {
                    return ownedCallableRecord(*this, candidate) !=
                           candidate.declarationRecord;
                  })) {
    for (auto &candidate : symbol.overloads.edit())
      candidate.declarationRecord = ownedCallableRecord(*this, candidate);
  }
  if (sealed)
    symbol.overloads.freeze();
}

template <typename Visit>
void SemanticVisitor::Impl::SemanticCatalog::forEachSymbol(Visit visit) {
  namespaceSymbols.forEachValue(visit);
  for (auto &[_, symbols] : internalNamespaceSymbols)
    symbols.forEachValue(visit);
  for (auto &[_, symbols] : visibleNamespaceSymbols)
    symbols.forEachValue(visit);
  for (auto &owner : classes)
    for (auto &[_, member] : owner.members)
      visit(member.symbol);
  for (auto &conformance : conformances)
    for (auto &operation : conformance.operations)
      visit(operation);
  for (auto &owner : enums)
    for (auto &[_, enumerator] : owner.enumerators)
      visit(enumerator.symbol);
}

std::size_t SemanticVisitor::Impl::SemanticCatalog::TypeHash::operator()(
    const SemanticType &type) const {
  StagedHash hash;
  hash.type(type);
  return hash.value;
}

void SemanticVisitor::Impl::SemanticCatalog::seal() {
  assert(!sealed);
  forEachSymbol([](Symbol &symbol) { symbol.overloads.freeze(); });
  // A constructor or signature can require a concurrent profile only if
  // this exact catalog contains one of the guarded runtime capabilities.
  hasThreadGatedClass =
      std::any_of(classes.begin(), classes.end(), [](const ClassInfo &owner) {
        return owner.requiresConcurrentProfile();
      });
  sealedShape = std::make_shared<const std::vector<std::size_t>>(shape());
  typeFacts = std::make_shared<typename decltype(typeFacts)::element_type>();
  sealed = true;
}

auto SemanticVisitor::Impl::SemanticCatalog::rebindCallables() -> void {
  forEachSymbol([&](Symbol &symbol) { rebindCallables(symbol); });
}

auto SemanticVisitor::Impl::ValueFlowState::rebindCallables(
    const SemanticCatalog &catalog,
    const std::function<bool(const DeclarationIndex<Symbol> &)> &settled)
    -> void {
  const auto rebind = [&](Symbol &symbol) { catalog.rebindCallables(symbol); };
  const auto rebindScopes = [&](ScopeStack &stack) {
    for (auto &scope : stack)
      for (auto &[_, symbol] : scope)
        rebind(symbol);
  };
  rebindScopes(scopes);
  for (auto &context : controlFlow) {
    for (auto &state : context.breakStates)
      rebindScopes(state);
    for (auto &state : context.continueStates)
      rebindScopes(state);
  }
  // Edit only the symbols that change, so namespace indexes still shared
  // with a suspended analyzer stay shared.
  const auto changes = [&](const Symbol &symbol) {
    return catalog.rebindsCallables(symbol);
  };
  const auto rebindIndex = [&](DeclarationIndex<Symbol> &symbols) {
    if (!settled || !settled(symbols))
      symbols.editValuesIf(changes, rebind);
  };
  rebindIndex(namespaceSymbols);
  for (auto &[_, symbols] : internalNamespaceSymbols)
    rebindIndex(symbols);
  for (auto &[_, symbols] : visibleNamespaceSymbols)
    rebindIndex(symbols);
  for (auto &[_, symbol] : staticFieldSymbols)
    rebind(symbol);
}

auto SemanticVisitor::Impl::SemanticCatalog::operator=(
    const SemanticCatalog &other) -> SemanticCatalog & {
  if (this != &other)
    *this = other.clone(CallableCopy::Independent);
  return *this;
}

auto SemanticVisitor::Impl::SemanticCatalog::clone(CallableCopy mode) const
    -> SemanticCatalog {
  SemanticCatalog copy;
  copy.namespaces = namespaces;
  copy.ambiguousPublications = ambiguousPublications;
  copy.namespaceToolingSymbols = namespaceToolingSymbols;
  copy.namespaceAliases = namespaceAliases;
  copy.namespaceUsingDeclarations = namespaceUsingDeclarations;
  copy.compilerPrivateNamespaceSymbol = compilerPrivateNamespaceSymbol;
  copy.typeAliasIds = typeAliasIds;
  copy.typeAliases = typeAliases;
  copy.conceptIds = conceptIds;
  copy.concepts = concepts;
  copy.namespaceSymbols = namespaceSymbols;
  copy.internalNamespaceSymbols = internalNamespaceSymbols;
  copy.classIds = classIds;
  copy.enumIds = enumIds;
  copy.visibleNamespaces = visibleNamespaces;
  copy.visibleNamespaceAliases = visibleNamespaceAliases;
  copy.visibleTypeAliasIds = visibleTypeAliasIds;
  copy.visibleConceptIds = visibleConceptIds;
  copy.visibleNamespaceSymbols = visibleNamespaceSymbols;
  copy.visibleClassIds = visibleClassIds;
  copy.visibleEnumIds = visibleEnumIds;
  copy.classDeclIds = classDeclIds;
  copy.conceptDeclIds = conceptDeclIds;
  copy.functionGenericParameters = functionGenericParameters;
  copy.definitionOwnerGenericParameters = definitionOwnerGenericParameters;
  copy.constraintPredicateDeclarations = constraintPredicateDeclarations;
  const bool share = mode == CallableCopy::ShareSealed && sealed;
  if (share) {
    copy.callableRegistry = callableRegistry;
  } else {
    for (const auto &declaration : callables().records)
      (void)copy.registerCallable(*declaration);
  }
  copy.constructorGenericParameters = constructorGenericParameters;
  copy.rootNativeStorageSymbols = rootNativeStorageSymbols;
  copy.globalBorrowStorage = globalBorrowStorage;
  copy.genericConstraints = genericConstraints;
  copy.genericConstraintConcepts = genericConstraintConcepts;
  copy.compilerTypeClasses = compilerTypeClasses;
  copy.classes = classes;
  copy.exactClassSpecializations = exactClassSpecializations;
  copy.conformances = conformances;
  copy.enums = enums;
  copy.predeclaredVariables = predeclaredVariables;
  copy.mutableFieldGroupOrigins = mutableFieldGroupOrigins;
  copy.recursiveLayoutFields = recursiveLayoutFields;
  copy.nextGenericParameterId = nextGenericParameterId;
  copy.nextConstructorId = nextConstructorId;
  copy.nextDefaultArgumentEffectOwner = nextDefaultArgumentEffectOwner;
  copy.nextFunctionId = nextFunctionId;
  copy.sealed = sealed;
  copy.hasThreadGatedClass = hasThreadGatedClass;
  if (sealedShape)
    copy.sealedShape =
        share ? sealedShape
              : std::make_shared<const std::vector<std::size_t>>(*sealedShape);
  if (share)
    copy.typeFacts = typeFacts;
  if (!share)
    copy.rebindCallables();
  return copy;
}

auto SemanticVisitor::Impl::SemanticCatalog::snapshotForInstanceAnalysis() const
    -> SemanticCatalog {
  assertUnchangedSinceSeal();
  SemanticCatalog copy = clone(CallableCopy::ShareSealed);
  if (!copy.sealed)
    copy.seal();
  return copy;
}

auto SemanticVisitor::Impl::StagedConstantResults::environment(
    std::vector<std::uintptr_t> identity) -> std::size_t {
  return environments.try_emplace(std::move(identity), environments.size() + 1)
      .first->second;
}

auto SemanticVisitor::Impl::StagedConstantResults::hash(const Key &key)
    -> std::size_t {
  StagedHash hash;
  hash.add(key.function);
  hash.add(key.constructor);
  hash.add(std::hash<const void *>{}(key.declaration));
  hash.type(key.constructedType);
  for (const auto &type : key.typeArguments)
    hash.type(type);
  for (const auto &value : key.valueArguments)
    hash.add(value.value);
  for (const auto &type : key.parameterTypes)
    hash.type(type);
  hash.add(key.defaultArguments.size());
  hash.add(key.designatedArguments.size());
  hash.add(static_cast<std::size_t>(key.kind));
  hash.add(key.generatedDefault);
  hash.add(key.directInitialization);
  // The substitution maps are unordered; combine their entries commutatively.
  std::size_t substitution = 0;
  for (const auto &[parameter, type] : key.substitution.types) {
    StagedHash entry;
    entry.add(parameter);
    entry.type(type);
    substitution += entry.value;
  }
  for (const auto &[parameter, value] : key.substitution.values) {
    StagedHash entry;
    entry.add(parameter);
    entry.add(value.value);
    substitution += entry.value;
  }
  hash.add(substitution);
  for (const auto &argument : key.arguments)
    hash.constant(argument);
  if (key.receiver)
    hash.constant(*key.receiver);
  hash.add(key.environment);
  return hash.value;
}

auto SemanticVisitor::Impl::StagedConstantResults::same(const Key &left,
                                                        const Key &right)
    -> bool {
  return left.function == right.function &&
         left.constructor == right.constructor &&
         left.declaration == right.declaration &&
         left.environment == right.environment && left.kind == right.kind &&
         left.generatedDefault == right.generatedDefault &&
         left.directInitialization == right.directInitialization &&
         left.constructedType == right.constructedType &&
         left.typeArguments == right.typeArguments &&
         left.valueArguments == right.valueArguments &&
         left.parameterTypes == right.parameterTypes &&
         left.defaultArguments == right.defaultArguments &&
         left.designatedArguments == right.designatedArguments &&
         left.substitution.types == right.substitution.types &&
         left.substitution.values == right.substitution.values &&
         left.arguments == right.arguments && left.receiver == right.receiver;
}

auto SemanticVisitor::Impl::StagedConstantResults::find(const Key &key) const
    -> const Result * {
  if (!enabled)
    return nullptr;
  const auto bucket = results.find(hash(key));
  if (bucket == results.end())
    return nullptr;
  const auto found =
      std::find_if(bucket->second.begin(), bucket->second.end(),
                   [&](const Result &result) { return same(result.key, key); });
  return found == bucket->second.end() ? nullptr : &*found;
}

auto SemanticVisitor::Impl::StagedConstantResults::record(Result result)
    -> void {
  if (!enabled)
    return;
  auto &bucket = results[hash(result.key)];
  const auto found =
      std::find_if(bucket.begin(), bucket.end(), [&](const Result &existing) {
        return same(existing.key, result.key);
      });
  if (found != bucket.end()) {
    // A deeper success proves the shallower ones too.
    if (result.depth > found->depth) {
      found->depth = result.depth;
      found->ceilings = result.ceilings;
    }
    return;
  }
  if (size >= capacity)
    return;
  bucket.push_back(std::move(result));
  ++size;
}

namespace {
// Admission charges allocated IR capacity, including signature-only instances,
// body tables, instructions and literal text. This is a retention estimate,
// not allocator telemetry: nested type/proof nodes can be shared.
template <typename... T>
std::size_t tableBytes(const std::vector<T> &...tables) {
  return ((tables.capacity() * sizeof(T)) + ...);
}

std::size_t textBytes(const std::optional<Literal> &value) {
  const auto *text = value ? std::get_if<std::string>(&*value) : nullptr;
  return text ? text->capacity() : 0;
}

std::size_t bodyBytes(const MirBody &body) {
  std::size_t bytes =
      tableBytes(body.blocks, body.places, body.loans, body.fullExpressions,
                 body.cleanupBoundaries, body.dropObligations,
                 body.failureRecords, body.programConstantSubstitutions,
                 body.rangeIterations, body.values, body.valueUses);
  for (const auto &uses : body.valueUses)
    bytes += tableBytes(uses);
  for (const auto &block : body.blocks) {
    bytes += tableBytes(block.parameters, block.instructions);
    for (const auto &instruction : block.instructions)
      bytes += tableBytes(instruction.operands, instruction.parameterTypes) +
               textBytes(instruction.literal);
  }
  return bytes;
}

std::size_t programBytes(const MirProgram &program) {
  const auto bodies = [](const auto &instances) {
    std::size_t bytes = tableBytes(instances);
    for (const auto &instance : instances) {
      bytes += bodyBytes(instance.body);
      if constexpr (requires { instance.parameterBindings; })
        bytes +=
            tableBytes(instance.parameterTypes, instance.parameterBindings);
      if constexpr (requires { instance.typeArguments; })
        bytes += tableBytes(instance.typeArguments, instance.valueArguments);
    }
    return bytes;
  };
  std::size_t bytes =
      bodyBytes(program.module()) + bodies(program.functionInstances()) +
      bodies(program.constructorInstances()) +
      bodies(program.destructorInstances()) +
      bodies(program.lambdaInstances()) +
      tableBytes(program.classInstances(), program.foreignStorageDeclarations(),
                 program.nativeCallbackAdapters(), program.threadTaskAdapters(),
                 program.threadLocalStorage());
  for (const auto &instance : program.classInstances()) {
    bytes +=
        tableBytes(instance.fields, instance.bases, instance.virtualDispatch);
  }
  for (const auto &storage : program.threadLocalStorage())
    bytes += bodyBytes(storage.initializer);
  return bytes;
}
// The locator already covers canonical types, owners and source domains.
// Record the capability declarations separately as the bridge to the private
// graph's numbering. Never accept a class just because its number matches.
using ProducerSyntaxBindings = std::vector<mir_detail::ProducerSyntax>;
std::optional<ProducerSyntaxBindings>
producerSyntax(const SourceGraph &graph, const SemanticModel &model,
               const VerifiedMacroUnit::SyntaxTypes &types) {
  ProducerSyntaxBindings result;
  std::unordered_set<ClassId> used;
  for (std::size_t i = 0; i < types.size(); ++i) {
    const auto &type = types[i];
    if (type.kind == SemanticType::Unknown &&
        i >= static_cast<std::size_t>(SyntaxCategory::MacroPackage)) {
      result.emplace_back();
      continue;
    }
    if (type.kind != SemanticType::Class || !type.classId ||
        !used.insert(type.classId).second)
      return {};
    const auto *info = model.findClassType(type.classId);
    if (!info || !info->declaration || info->id != type.classId ||
        info->syntaxKind != static_cast<CompileTimeSyntaxKind>(i + 1) ||
        !graph.isCompilerTrusted(info->sourceUnit))
      return {};
    const auto &token = info->declaration->name();
    if (token.generated || token.expansion || token.source.text().empty())
      return {};
    result.push_back(
        {info->id, token.source.text(), token.position, info->qualifiedName});
  }
  return result;
}

// Check the live capabilities just as extraction does. Translate only the
// expected class numbers into the program's domain, then open() must still
// compare every complete type. Evaluators use the verified unit's own types.
std::optional<VerifiedMacroUnit::SyntaxTypes>
producerSyntaxInArchive(const SourceGraph &graph, const SemanticModel &model,
                        const VerifiedMacroUnit::SyntaxTypes &types,
                        const ProducerSyntaxBindings &saved) {
  auto live = producerSyntax(graph, model, types);
  if (!live || live->size() != saved.size())
    return {};
  auto result = types;
  std::unordered_set<ClassId> used;
  for (std::size_t i = 0; i < saved.size(); ++i) {
    const auto &a = (*live)[i];
    const auto &b = saved[i];
    if (a.source != b.source || a.name != b.name || a.offset != b.offset ||
        bool(a.id) != bool(b.id) || (b.id && !used.insert(b.id).second))
      return {};
    result[i].classId = b.id;
  }
  return result;
}

// A proof can demand concrete definitions, but must never import the order
// in which this caller's unrelated bodies happened to finish. Remember the
// exact functions whose availability HIR tested, plus consultation records
// for bounded analysis. Missing identity evidence suppresses publication.
std::optional<mir_detail::ProducerValidation>
producerValidation(const SemanticModel &model, const HirProgram &hir,
                   const MirProgram &mir,
                   const std::vector<FunctionId> &consulted,
                   const std::vector<FunctionId> &completed,
                   const std::vector<ConstructorId> &constructors) {
  mir_detail::ProducerValidation result;
  std::set<FunctionId> used;
  for (const auto &instance : hir.functionInstances())
    if (instance.declaration)
      used.insert(instance.declaration);
  // The codec reissues intrinsic control contracts from the live model.
  // Their declaration numbers must still name the very same intrinsic.
  std::set<FunctionId> controls;
  for (const auto address : enumerateMirBodyAddresses(mir)) {
    const auto *body = findMirBody(mir, address);
    if (!body)
      return {};
    for (const auto &block : body->blocks)
      for (const auto &op : block.instructions)
        if (op.intrinsicCallContract)
          controls.insert(op.intrinsicCallContract->declaration());
  }
  std::set<FunctionId> all = used;
  all.insert(controls.begin(), controls.end());
  all.insert(consulted.begin(), consulted.end());
  const std::unordered_set<FunctionId> ready(completed.begin(),
                                             completed.end());
  for (const auto id : all) {
    const auto *info = model.findFunction(id);
    if (!info || !info->declaration)
      return {};
    const auto &name = info->declaration->name();
    if (name.generated || name.expansion || name.source.text().empty())
      return {};
    result.functions.push_back(
        {id, name.source.text(), name.position, info->qualifiedName,
         used.contains(id) && ready.contains(id), info->requiresCThreadRuntime,
         controls.contains(id)});
  }
  for (const auto &instance : hir.constructorInstances())
    if (instance.declaration && !instance.generatedDefault &&
        instance.constexprConstructor) {
      if (!instance.source || instance.source->name().source.text().empty() ||
          instance.source->name().generated ||
          instance.source->name().expansion ||
          std::ranges::find(constructors, instance.declaration) ==
              constructors.end())
        return {};
      const auto &name = instance.source->name();
      result.constructors.push_back({name.source.text(), name.position});
    }
  return result;
}

} // namespace

struct SemanticVisitor::Impl::StagedConstantResults::Closure {
  // The result key without arguments or receiver.
  Key key;
  // After verification only diagnostic locations still require HIR. Preserve
  // the first matching ID (including sparse IDs) and the original expression
  // pointers. The request owns source syntax; keep synthetic owners here.
  struct Locations {
    struct Value {
      HirValueId id;
      const Expr *source;
    };
    struct Statement {
      HirStatementId id;
      std::optional<HirValueId> condition, value;
    };
    std::vector<Value> values;
    std::vector<Statement> statements;

    explicit Locations(const HirBody &body,
                       std::vector<std::shared_ptr<const void>> &owners) {
      values.reserve(body.values.size());
      for (const auto &v : body.values)
        values.push_back({v.id, v.source});
      statements.reserve(body.statements.size());
      for (const auto &s : body.statements) {
        // The generated cursor calls have a separate syntax owner, outside
        // the program's sourceStatementOwners, in each consuming range.
        if (s.rangeIteration && s.rangeIteration->consumingLowering)
          owners.push_back(s.rangeIteration->consumingLowering);
        statements.push_back({s.id, s.condition, s.value});
      }
    }
  };

  std::vector<std::shared_ptr<const void>> sourceOwners;
  std::vector<Locations> functions, constructors, destructors;

  // A procedural closure keeps no HIR locations: its verified unit maps
  // its own instructions to source.
  Closure() = default;
  explicit Closure(const HirProgram &hir)
      : sourceOwners(hir.sourceStatementOwners()) {
    const auto collect = [this](const auto &instances, auto &locations) {
      locations.reserve(instances.size());
      for (const auto &instance : instances)
        locations.emplace_back(instance.body, sourceOwners);
    };
    collect(hir.functionInstances(), functions);
    collect(hir.constructorInstances(), constructors);
    collect(hir.destructorInstances(), destructors);
  }

  const Locations *locations(MirBodyAddress address) const {
    const auto get = [&](const auto &bodies) -> const Locations * {
      return address.owner && address.owner <= bodies.size()
                 ? &bodies[address.owner - 1]
                 : nullptr;
    };
    switch (address.kind) {
    case MirBodyKind::Function:
      return get(functions);
    case MirBodyKind::Constructor:
      return get(constructors);
    case MirBodyKind::Destructor:
      return get(destructors);
    default:
      return nullptr;
    }
  }

  std::unique_ptr<const StagedMirProgram> staged;
  // What ConstantUses keeps of it. Null where nothing asks.
  std::shared_ptr<const ConstantRuns> runs;
  std::shared_ptr<const VerifiedMacroUnit> macro;
  const MirProgram &program() const {
    return macro ? macro->program() : staged->program();
  }
  MirBodyAddress root;
  bool requiresMir = false;
  // Steps lowering consumed (nested staged constants of concrete reanalysis)
  // and the staging depth it succeeded at; a reuse is valid only where both
  // still fit, exactly like a replayed result.
  std::size_t steps = 0;
  std::size_t depth = 0;
  ConstexprWorkBudget::Headroom ceilings;
  // The pending constexpr definitions it calls, sorted: HIR lowered them as
  // declarations, so the closure is stale once any of them is complete.
  std::vector<FunctionId> pendingCallees;
  std::vector<Diagnostic> warnings;
  bool nativeObjectLayout = false;
  std::size_t estimatedBytes = 0;
  double preparationCostPerByte = 0;
  // Separate lifetime from the bounded result/ordinary constant LRU. The
  // journal installs this entry only when the body attempt commits.
  struct Producer {
    mir_detail::ProducerKey key;
    mir_detail::ProducerRecord record;
    // The original coordinates must stay with the proof if a new host
    // observation is saved. A moved sibling needs a private, live view.
    mir_detail::ProducerLocations locations;
    std::optional<mir_detail::ProducerValidation> relocated;
    const mir_detail::ProducerValidation &facts() const {
      return relocated ? *relocated : record.evidence;
    }
    bool bindLocations(const mir_detail::ProducerPositions &current) {
      if (!locations.bind(record.positions, &current))
        return false;
      if (locations.empty())
        return true;
      relocated = record.evidence;
      return locations.move(*relocated);
    }
    // Only the caller-facing uses are translated. A sealed program and its
    // native plan keep one internally consistent, private ID space.
    std::unordered_map<FunctionId, FunctionId> bindings;
    FunctionId live(FunctionId id) const {
      if (bindings.empty())
        return id;
      auto it = bindings.find(id);
      return it == bindings.end() ? 0 : it->second;
    }
    bool published = false;
    bool editorOnly = false;
    bool commandSource = false;
    bool handedOff = false;
  };
  std::shared_ptr<Producer> producer;
  // What preparing it added to this build's caches; null unless macro proofs
  // are saved.
  std::shared_ptr<const StagedEffects> effects;

  void measureRetention(std::chrono::steady_clock::duration preparation) {
    const auto &mir = program();
    estimatedBytes =
        sizeof(*this) + (effects ? effects->retainedBytes() : 0) +
        (macro ? macro->retainedBytes() : sizeof(*staged)) + programBytes(mir) +
        tableBytes(
            sourceOwners, functions, constructors, destructors,
            mir.payloadEnums(), mir.integralEnums(),
            mir.failureMetadata().sites(), mir.failureMetadata().assignments(),
            pendingCallees, warnings, key.typeArguments, key.valueArguments,
            key.parameterTypes, key.defaultArguments, key.designatedArguments);
    for (const auto *bodies : {&functions, &constructors, &destructors})
      for (const auto &body : *bodies)
        estimatedBytes += tableBytes(body.values, body.statements);
    if (const auto *startup = mir.hostedStartup())
      estimatedBytes += bodyBytes(*startup);
    // Wall time is only a cache replacement hint. Logical work charged to
    // an invocation lives in steps and is independent of this measurement.
    preparationCostPerByte =
        std::max(
            1.0,
            std::chrono::duration<double, std::micro>(preparation).count()) /
        static_cast<double>(estimatedBytes);
  }
};

auto SemanticVisitor::Impl::StagedConstantResults::findClosure(
    const Key &key, std::size_t depth, std::size_t remainingSteps,
    const std::vector<FunctionId> &completed)
    -> std::shared_ptr<const Closure> {
  if (!enabled)
    return nullptr;
  const auto [first, last] = closures.equal_range(hash(key));
  for (auto it = first; it != last; ++it) {
    auto &entry = it->second;
    const auto &closure = entry.closure;
    // A callee completed since lowering would execute as a declaration.
    const auto stale = [&] {
      return std::ranges::any_of(
          closure->pendingCallees, [&](FunctionId callee) {
            return std::ranges::find(completed, callee) != completed.end();
          });
    };
    if (same(closure->key, key) && closure->depth >= depth &&
        closure->steps <= remainingSteps && !stale()) {
      entry.uses = std::min(entry.uses + 1, 4U);
      entry.priority =
          evictionAge + entry.uses * closure->preparationCostPerByte;
      return closure;
    }
  }
  return nullptr;
}

auto SemanticVisitor::Impl::StagedConstantResults::reserveClosure(
    std::shared_ptr<const Closure> closure)
    -> std::shared_ptr<ClosureReservation> {
  const auto bytes = closure->estimatedBytes;
  auto held = pendingClosures.reserve(std::move(closure), bytes);
  if (!held)
    return nullptr;
  // Pending writes and published entries share both limits. Pending work is
  // invisible and non-evictable. A fresh implementation can displace cold
  // published work even when the cache was full before verification.
  const auto hasReused = [&](std::size_t excess) {
    return std::ranges::any_of(closures, [excess](const auto &row) {
      const auto &entry = row.second;
      return entry.uses > 1 && entry.closure->estimatedBytes >= excess;
    });
  };
  while (!pendingClosures.fitsPublished(closures.size(), closureBytes,
                                        hasReused)) {
    const auto victim = std::min_element(
        closures.begin(), closures.end(), [](const auto &a, const auto &b) {
          return a.second.priority < b.second.priority;
        });
    evictionAge = victim->second.priority;
    const auto &old = *victim->second.closure;
    closureBytes -= old.estimatedBytes;
    closures.erase(victim);
  }
  return held;
}

auto SemanticVisitor::Impl::StagedConstantResults::recordClosure(
    ClosureReservation &reservation) -> void {
  auto closure = reservation.take();
  if (!closure)
    return;
  const auto keyHash = hash(closure->key);
  const auto [first, last] = closures.equal_range(keyHash);
  unsigned uses = 1;
  for (auto it = first; it != last; ++it) {
    const auto &entry = it->second;
    if (same(entry.closure->key, closure->key)) {
      // A deeper lowering proves the shallower ones too, unless it lacks a
      // body this one has (see Closure::pendingCallees).
      if (entry.closure->depth >= closure->depth &&
          std::ranges::includes(closure->pendingCallees,
                                entry.closure->pendingCallees))
        return;
      uses = entry.uses;
      closureBytes -= entry.closure->estimatedBytes;
      closures.erase(it);
      break;
    }
  }
  // GreedyDual-Size: age newly published work from the last eviction. A
  // cache hit refreshes its priority by the measured preparation cost.
  closureBytes += closure->estimatedBytes;
  const double priority = evictionAge + uses * closure->preparationCostPerByte;
  closures.emplace(keyHash, ClosureEntry{std::move(closure), priority, uses});
}

auto SemanticVisitor::Impl::StagedConstantResults::reusable(
    const ConstantValue &value) -> bool {
  const auto *aggregate = std::get_if<ConstantAggregateValue>(&value);
  if (aggregate == nullptr || aggregate->value == nullptr)
    return true;
  const ConstantAggregate &node = *aggregate->value;
  return node.kind != ConstantAggregateKind::TransientOwner &&
         node.kind != ConstantAggregateKind::TransientSyntax &&
         std::all_of(node.elements.begin(), node.elements.end(), reusable) &&
         std::all_of(node.fields.begin(), node.fields.end(),
                     [](const auto &field) { return reusable(field.value); });
}

auto SemanticVisitor::Impl::stagedConstantKey(
    const std::variant<const FunctionDecl *, ResolvedConstructionInfo>
        &selected,
    const FunctionInfo *function, const std::vector<ConstantValue> &arguments,
    const GenericSubstitution &substitution,
    const std::optional<ConstantValue> &receiver,
    std::vector<FunctionId> completed, std::vector<ConstructorId> constructors)
    -> std::optional<StagedConstantResults::Key> {
  if (!std::all_of(arguments.begin(), arguments.end(),
                   StagedConstantResults::reusable) ||
      (receiver && !StagedConstantResults::reusable(*receiver)))
    return std::nullopt;
  // What the evaluation may execute: the definitions and constructors its
  // worker copies (those declared before this point) and those HIR lowers.
  std::vector<std::uintptr_t> identity{concreteReanalysis() ? 1U : 0U};
  const auto append = [&](std::vector<std::uintptr_t> values) {
    std::sort(values.begin(), values.end());
    identity.push_back(values.size());
    identity.insert(identity.end(), values.begin(), values.end());
  };
  std::vector<std::uintptr_t> values;
  for (const FunctionDecl *definition : constexprDefinitionsAnalyzed)
    if (declaredBeforeCurrent(definition))
      values.push_back(reinterpret_cast<std::uintptr_t>(definition));
  for (const FunctionDecl *definition : pendingConstexprDefinitions())
    if (declaredBeforeCurrent(definition))
      values.push_back(reinterpret_cast<std::uintptr_t>(definition));
  append(std::move(values));
  values = {};
  for (const auto *definition : constexprConstructorsAnalyzed)
    if (declaredBeforeCurrent(definition))
      values.push_back(reinterpret_cast<std::uintptr_t>(definition));
  append(std::move(values));
  append({completed.begin(), completed.end()});
  append({constructors.begin(), constructors.end()});
  StagedConstantResults::Key key{
      .substitution = substitution,
      .arguments = arguments,
      .receiver = receiver,
      .environment =
          requestSession.stagedConstants->environment(std::move(identity))};
  if (const auto *construction =
          std::get_if<ResolvedConstructionInfo>(&selected)) {
    key.constructor = construction->constructor;
    key.declaration = construction->declaration;
    key.constructedType = construction->constructedType;
    key.typeArguments = construction->typeArguments;
    key.valueArguments = construction->valueArguments;
    key.parameterTypes = construction->parameterTypes;
    key.defaultArguments = construction->defaultArguments;
    key.designatedArguments = construction->designatedArguments;
    key.kind = construction->kind;
    key.generatedDefault = construction->generatedDefault;
    key.directInitialization = construction->directInitialization;
  } else {
    key.function = function->id;
  }
  return key;
}

void SemanticVisitor::Impl::configureEditedBodyProofs(Impl &worker) const {
  if (proceduralVerificationCache &&
      proceduralVerificationCache->editorProducers) {
    // The foreground body query runs concurrently with the full analysis.
    // Its speculative model may consume verified records, but cannot
    // publish into the snapshot or share mutable verification state.
    class ReadOnly final : public StagedMacroStore {
      std::shared_ptr<const StagedMacroStore> table;

    public:
      explicit ReadOnly(std::shared_ptr<const StagedMacroStore> table)
          : table(std::move(table)) {}
      std::optional<std::string> read(std::string_view key) const override {
        return table->read(key);
      }
      void write(std::string_view, std::string_view) const override {}
    };
    auto facts = std::make_shared<MirVerificationCache>();
    facts->speculative = true;
    facts->editorProducers = std::make_shared<ReadOnly>(
        proceduralVerificationCache->editorProducers);
    if (auto store = proceduralVerificationCache->sharedStagedMacroStore())
      facts->setStagedMacroStore(std::make_shared<ReadOnly>(std::move(store)));
    worker.proceduralVerificationCache = std::move(facts);
    worker.reuseConstantEvaluations = reuseConstantEvaluations;
  }
}

auto SemanticVisitor::Impl::appendStagedWarnings(
    const std::vector<Diagnostic> &warnings) -> void {
  for (const Diagnostic &warning : warnings) {
    if (std::none_of(diagnostics.begin(), diagnostics.end(),
                     [&](const Diagnostic &existing) {
                       return existing.code == warning.code &&
                              existing.primary == warning.primary &&
                              existing.message == warning.message;
                     })) {
      diagnostics.push_back(warning);
    }
  }
}

namespace {
// The diagnostic that explains a native refusal may be on the declaration
// of an associated constant or field. Save source spans during extraction,
// before the program's private ordinals cease to name the caller's model.
std::vector<SourceSpan> producerDeclarations(const SemanticModel &model,
                                             const VerifiedMacroUnit &unit) {
  std::vector<SourceSpan> declarations;
  const auto add = [&](const Stmt *declaration) {
    if (declaration && declaration->extent())
      declarations.push_back(*declaration->extent());
  };
  const auto &program = unit.program();
  for (const auto &instance : program.functionInstances())
    if (const auto *info = model.findFunction(instance.declaration)) {
      add(info->declaration);
      add(info->definition);
    }
  for (const auto &instance : program.classInstances())
    for (const auto &field : instance.declaredFields)
      add(model.variableDeclaration(field.symbol));
  const auto constants = [&](const auto &instances) {
    std::unordered_set<SymbolId> seen;
    for (const auto &instance : instances)
      for (const auto &place : instance.body.places)
        if (place.root == MirPlaceRootKind::Symbol &&
            seen.insert(place.symbol).second)
          add(model.variableDeclaration(place.symbol));
  };
  constants(program.functionInstances());
  constants(program.constructorInstances());
  constants(program.destructorInstances());
  return declarations;
}

bool errorReportedIn(const std::vector<SourceSpan> &declarations,
                     const std::vector<Diagnostic> &diagnostics) {
  return std::ranges::any_of(diagnostics, [&](const Diagnostic &error) {
    return error.severity == DiagnosticSeverity::Error &&
           std::ranges::any_of(declarations, [&](const auto &extent) {
             return error.primary.source == extent.source &&
                    error.primary.start >= extent.start &&
                    error.primary.start < extent.end;
           });
  });
}
} // namespace

bool SemanticVisitor::Impl::openConstantInputs(
    const GenericSubstitution &substitution) const {
  const auto openType = [](const SemanticType &type) {
    return hasUnresolvedImmediateInput(type);
  };
  const auto openValue = [](const CompileTimeValue &value) {
    return value.kind == CompileTimeValue::Parameter;
  };
  return std::ranges::any_of(substitution.types, openType,
                             [](const auto &named) -> const SemanticType & {
                               return named.second;
                             }) ||
         std::ranges::any_of(substitution.values, openValue,
                             [](const auto &named) -> const CompileTimeValue & {
                               return named.second;
                             }) ||
         std::ranges::any_of(
             typeParameterScopes,
             [&](const auto &scope) {
               return std::ranges::any_of(scope, [&](const auto &named) {
                 return openType(
                     substituteType(named.second, instanceTypeSubstitution));
               });
             }) ||
         std::ranges::any_of(valueParameterScopes, [&](const auto &scope) {
           return std::ranges::any_of(scope, [&](const auto &named) {
             return openValue(named.second) &&
                    !instanceValueSubstitution.contains(
                        named.second.parameterId);
           });
         });
}

auto SemanticVisitor::Impl::stagedWorkerFor(
    const std::shared_ptr<ConstexprWorkBudget> &work, bool dispensable)
    -> Impl & {
  std::size_t definitions = 0;
  for (const FunctionDecl *definition : constexprDefinitionsAnalyzed)
    definitions += declaredBeforeCurrent(definition) ? 1 : 0;
  std::size_t constructors = 0;
  for (const auto *definition : constexprConstructorsAnalyzed)
    constructors += declaredBeforeCurrent(definition) ? 1 : 0;
  const bool reanalysis = concreteReanalysis();
  const std::uint64_t bodyRevision =
      requestSession.bodyContext
          ? requestSession.bodyContext->compileTimeRevision()
          : 0;
  StagedWorker &worker = stagedWorker;
  if (worker.impl == nullptr || worker.reanalysis != reanalysis ||
      worker.declarationOrder != currentDeclarationOrder ||
      worker.definitions != definitions ||
      worker.constructors != constructors ||
      worker.bodyRevision != bodyRevision) {
    const PhaseTimeScope workerScope("constexpr-staged-worker");
    worker.impl = std::make_unique<Impl>(target, sourceGraph, false,
                                         workMetrics, sources, rawPointerAudit,
                                         false, TrustedBodyAnalysis::Complete,
                                         sourceDebugProfile, compileLimits);
    worker.impl->readsRecords = readsRecords;
    worker.impl->nativeBorrowCheck = nativeConstants();
    auto idle = takeIdleQueryCatalog();
    const PhaseTimeScope catalogScope(idle ? "constexpr-staged-catalog-reuse"
                                           : "constexpr-staged-catalog-copy");
    worker.impl->catalog =
        idle ? std::move(*idle) : catalog.snapshotForInstanceAnalysis();
    worker.impl->macroLookup = macroLookup;
    worker.impl->macroLookupBase = macroLookupBase;
    worker.impl->nextExpansion = nextExpansion;
    // The current analyzer resumes between uses of this worker. Only
    // indexes already borrowed from a suspended ancestor may stay shared.
    const bool sameSeal =
        catalog.sealed && valueFlow.namespaceSeal == catalog.sealedShape &&
        worker.impl->catalog.sealedShape == catalog.sealedShape &&
        &worker.impl->catalog.callables() == &catalog.callables();
    if (sameSeal)
      worker.impl->valueFlow.assignSharingNamespaces(
          valueFlow, ValueFlowState::NamespaceSharing::ExistingLoansOnly);
    else
      worker.impl->valueFlow = valueFlow;
    worker.impl->valueFlow.rebindCallables(
        worker.impl->catalog,
        [sameSeal](const DeclarationIndex<Symbol> &) { return sameSeal; });
    for (const FunctionDecl *definition : constexprDefinitionsAnalyzed) {
      if (declaredBeforeCurrent(definition))
        worker.impl->constexprDefinitionsAnalyzed.insert(definition);
    }
    for (const auto *definition : constexprConstructorsAnalyzed) {
      if (declaredBeforeCurrent(definition))
        worker.impl->constexprConstructorsAnalyzed.insert(definition);
    }
    worker.impl->genericDefaultConstants = genericDefaultConstants;
    worker.impl->defaultArgumentSyntax = defaultArgumentSyntax;
    worker.impl->defaultArgumentDependencies = defaultArgumentDependencies;
    worker.reanalysis = reanalysis;
    worker.declarationOrder = currentDeclarationOrder;
    worker.definitions = definitions;
    worker.constructors = constructors;
    worker.bodyRevision = bodyRevision;
    worker.instanceMemo = std::make_shared<StagedInstanceMemo>();
  }
  worker.impl->requestSession.constexprWork = work;
  worker.impl->requestSession.dispensableQuestion =
      dispensable || requestSession.dispensableQuestion;
  worker.impl->requestSession.bodyContext = requestSession.bodyContext;
  worker.impl->requestSession.stagedConstants = requestSession.stagedConstants;
  // Concrete constant bodies also demand source access summaries. Share
  // their request-local cycle/depth accounting, not mutable body state.
  worker.impl->requestSession.rawResultQueries =
      requestSession.rawResultQueries;
  // This worker can reanalyse an instance whose reanalysis is open here or
  // further up; it must see that one owns the instance's assertions.
  worker.impl->requestSession.openReanalyses = openReanalyses();
  worker.impl->requestSession.layoutAssertionWork =
      requestSession.layoutAssertionWork;
  worker.impl->nextLambdaId = nextLambdaId;
  return *worker.impl;
}

namespace {

// Whether a lowered staged closure needs the verified MIR execution profile
// rather than the compatibility interpreter's admitted subset: payload enums,
// destructors, mutation through references or receivers, void results,
// active cleanup and transient result values. A property of the closure, so
// it is computed once when the closure is lowered.
bool stagedClosureRequiresMir(const MirProgram &program) {
  const auto mutableLoans = [](const MirBody &body) {
    return std::any_of(
        body.loans.begin(), body.loans.end(),
        [](const auto &loan) { return loan.access == AccessMode::Mutable; });
  };
  const auto opaque =
      std::find_if(program.classInstances().begin(),
                   program.classInstances().end(), [](const auto &instance) {
                     return instance.compilerCapability ==
                            CompilerCapabilityTypeKind::ErasedObject;
                   });
  const auto resultValues = [&](const MirBody &body) {
    const auto resultType = [&](const auto &self,
                                const SemanticType &type) -> bool {
      return type.kind == SemanticType::UniqueOwner ||
             type.kind == SemanticType::TypePack ||
             (opaque != program.classInstances().end() &&
              type == opaque->type) ||
             ((type.kind == SemanticType::Array ||
               type.kind == SemanticType::Reference) &&
              type.arguments.size() == 1 && self(self, type.arguments[0]));
    };
    return resultType(resultType, body.returnType) ||
           std::any_of(body.places.begin(), body.places.end(),
                       [&](const auto &place) {
                         return resultType(resultType, place.type);
                       }) ||
           std::any_of(body.values.begin(), body.values.end(),
                       [&](const auto &value) {
                         return resultType(resultType, value.info.type);
                       });
  };
  // The compatibility walker does not model a payload enum's active
  // alternative, so a body holding one requires the MIR profile. A type that
  // only names an enum, such as a reflected payload-field metaobject, does not.
  const auto payloadValues = [&](const MirBody &body) {
    const auto payload = [&](const SemanticType &type) {
      return type.kind == SemanticType::Enum &&
             program.findPayloadEnum(type) != nullptr;
    };
    return payload(body.returnType) ||
           std::any_of(
               body.places.begin(), body.places.end(),
               [&](const auto &place) { return payload(place.type); }) ||
           std::any_of(
               body.values.begin(), body.values.end(),
               [&](const auto &value) { return payload(value.info.type); });
  };
  return std::any_of(program.functionInstances().begin(),
                     program.functionInstances().end(),
                     [&](const auto &function) {
                       return payloadValues(function.body);
                     }) ||
         std::any_of(program.constructorInstances().begin(),
                     program.constructorInstances().end(),
                     [&](const auto &constructor) {
                       return payloadValues(constructor.body);
                     }) ||
         !program.destructorInstances().empty() ||
         std::any_of(
             program.functionInstances().begin(),
             program.functionInstances().end(),
             [&](const auto &function) {
               const auto mutableReference = [](const SemanticType &type) {
                 return type.kind == SemanticType::Reference &&
                        type.referenceAccess == AccessMode::Mutable;
               };
               return function.constexprFunction &&
                      function.definitionKind == MirDefinitionKind::Source &&
                      (function.receiverMutability !=
                           ReceiverMutability::ReadOnly ||
                       function.returnType == SemanticType::Void ||
                       mutableReference(function.returnType) ||
                       std::any_of(function.parameterTypes.begin(),
                                   function.parameterTypes.end(),
                                   mutableReference) ||
                       mutableLoans(function.body) ||
                       resultValues(function.body) ||
                       std::any_of(function.body.dropObligations.begin(),
                                   function.body.dropObligations.end(),
                                   [](const auto &drop) {
                                     return drop.dropType.requiresActiveCleanup;
                                   }));
             }) ||
         std::any_of(
             program.constructorInstances().begin(),
             program.constructorInstances().end(),
             [&](const auto &constructor) {
               if (mutableLoans(constructor.body) ||
                   resultValues(constructor.body) ||
                   std::any_of(constructor.parameterTypes.begin(),
                               constructor.parameterTypes.end(),
                               [](const auto &type) {
                                 return type.kind == SemanticType::Reference;
                               }))
                 return true;
               for (const auto &block : constructor.body.blocks) {
                 for (const auto &instruction : block.instructions) {
                   if ((instruction.kind == MirInstructionKind::Assign ||
                        instruction.kind == MirInstructionKind::Modify) &&
                       instruction.destination) {
                     const auto *place =
                         constructor.body.findPlace(*instruction.destination);
                     if (place && place->root == MirPlaceRootKind::This)
                       return true;
                   }
                 }
               }
               return false;
             });
}

} // namespace

void SemanticVisitor::Impl::noteConstantUses(const ConstantRuns &runs,
                                             const Token &callSite) {
  const auto &uses = requestSession.stagedConstants
                         ? requestSession.stagedConstants->uses
                         : constantUses;
  if (!uses || !sourceGraph)
    return;
  const auto place = [](const Token &name) {
    return std::pair(std::string(name.source.text()), name.position);
  };
  std::optional<ConstantUses::Place> at;
  const auto note = [&](auto &rows, ConstantUses::Place used) {
    const auto *unit =
        std::as_const(*sourceGraph)
            .findUnit(sourceGraph->sourceUnitForPath(used.first));
    if (!unit || !sourceGraph->isEditable(*unit))
      return;
    if (!at) {
      const Token *around = currentFunctionDeclaration
                                ? &currentFunctionDeclaration->name()
                            : currentConstructorDeclaration
                                ? &currentConstructorDeclaration->name()
                                : nullptr;
      at = place(callSite);
      if (callSite.generated ||
          (around && around->source.text() != callSite.source.text()))
        at = around ? place(*around)
                    : std::pair(std::string(callSite.source.text()),
                                std::size_t{0});
    }
    rows.emplace(*at, std::move(used));
  };
  for (const auto *function : runs.functions)
    if (function->isConstexpr() && !function->name().generated)
      note(uses->functions, place(function->name()));
  for (const auto &line : runs.lines)
    note(uses->lines, line);
}

void SemanticVisitor::Impl::noteOutOfOrder(const FunctionDecl *callee) const {
  const auto &uses = requestSession.stagedConstants
                         ? requestSession.stagedConstants->uses
                         : constantUses;
  // One whose body can still come has another attempt.
  const auto &bodies = requestSession.bodyContext;
  if (uses && callee && !(bodies && bodies->pending(callee)))
    uses->outOfOrder = true;
}

// What the lifetime check asks about the declarations while the analysis still
// runs. Schemes of declarations that are not complete yet must not stay, so
// each check has its own. What it looks up is no demand for a body.
class SemanticVisitor::Impl::StagedRegionSchemes final
    : public RegionSchemeProvider {
public:
  // `expression` is the function that stands for the constant's expression.
  StagedRegionSchemes(Impl &impl, const SemanticModel &staging,
                      const FunctionInfo *expression)
      : impl(impl), staging(staging), own(impl.semanticModel, nullptr),
        lent(staging, nullptr),
        schemes(std::exchange(impl.regionSchemes, nullptr)),
        before(std::exchange(impl.stagedExpressionScheme, nullptr)) {
    if (!expression)
      return;
    // It has no parameters, and its value has to last as long as the program.
    scheme.owner = {SchemeOwner::Kind::Function, expression->id};
    scheme.regions.push_back({.kind = SchemeRegionKind::Static});
    RegionTypes result = impl.freshRegionType(
        expression->returnType, [] { return staticSchemeRegion; });
    scheme.incomplete = std::move(result.incomplete);
    if (result.types.size() == 1)
      scheme.result = std::move(result.types.front());
    else if (!scheme.incomplete)
      scheme.incomplete = "the type of the constant is unknown";
    impl.stagedExpressionScheme = &scheme;
  }
  ~StagedRegionSchemes() override {
    impl.stagedExpressionScheme = before;
    impl.regionSchemes = std::move(schemes);
  }
  StagedRegionSchemes(const StagedRegionSchemes &) = delete;
  StagedRegionSchemes &operator=(const StagedRegionSchemes &) = delete;

  std::optional<RegionStorageDeclaration>
  storageDeclaration(SymbolId symbol) const override {
    return impl.storageDeclaration(symbol);
  }
  std::optional<std::string>
  storageMemberIdentity(SymbolId symbol) const override {
    return impl.storageMemberIdentity(symbol);
  }
  PersistentInstanceIdentities
  instanceIdentities(const HirProgram &program) const override {
    return persistentInstanceIdentities(staging, program);
  }
  const RegionScheme &regionScheme(const SchemeOwner &owner) override {
    return impl.regionScheme(owner);
  }
  RegionTypes
  substituteRegionTypes(const std::vector<RegionType> &types,
                        const RegionSubstitution &substitution,
                        const std::unordered_set<SchemeRegion> &repeated,
                        const RegionSource &fresh) override {
    return impl.substituteRegionTypes(types, substitution, repeated, fresh);
  }
  RegionTypes freshRegionType(const SemanticType &type,
                              const RegionSource &fresh) override {
    return impl.freshRegionType(type, fresh);
  }
  RegionTypes instanceRegionType(const SemanticType &type,
                                 const RegionSource &fresh) override {
    return impl.instanceRegionType(type, fresh);
  }
  const RegionScheme &lambdaScheme(const SemanticType &type) override {
    return impl.lambdaScheme(type);
  }
  WrittenLocal writtenLocalType(const SchemeOwner &body,
                                const VariableDecl &local,
                                const RegionSource &fresh) override {
    return impl.writtenLocalType(body, local, fresh);
  }
  WrittenRegions writtenRegions(const SchemeOwner &body, const Expr &expression,
                                const RegionSource &fresh) override {
    return impl.writtenRegions(body, expression, fresh);
  }
  std::optional<std::vector<std::optional<WrittenLocal>>>
  typeDefaults(const SchemeOwner &function,
               const RegionSource &fresh) override {
    return impl.typeDefaults(function, fresh);
  }
  std::vector<SchemeOwner> intrinsicDeclarations(IntrinsicKind kind) override {
    return impl.intrinsicDeclarations(kind);
  }
  std::vector<const Stmt *> declarations() override {
    return impl.regionDeclarations();
  }

private:
  Impl &impl;
  const SemanticModel &staging;
  const FunctionDemandScope own;
  const FunctionDemandScope lent;
  std::shared_ptr<RegionSchemes> schemes;
  const RegionScheme *const before;
  RegionScheme scheme;
};

const MacroProofAccess *SemanticVisitor::Impl::storedMacroProofs() const {
  return nativeConstants() ? nullptr : macroProofAccess();
}

// A staged evaluation that needed a pending body (looked up, needed by its
// closure, or reached as a runtime-only constexpr callee) is an attempt: the
// body is completed and the evaluation repeated where that is possible.
auto SemanticVisitor::Impl::executeStagedConstexpr(
    const std::variant<const FunctionDecl *, ResolvedConstructionInfo>
        &selected,
    const std::vector<ConstantValue> &arguments,
    const GenericSubstitution &substitution,
    const std::optional<ConstantValue> &receiver, const Token &callSite,
    ConstexprInterpreter &context, const Expr *expressionRoot)
    -> std::optional<ConstexprEvaluation> {
  // Also where it is not run as verified MIR. A macro says in no record what
  // its own program uses.
  if (const auto *function = std::get_if<const FunctionDecl *>(&selected);
      function && *function && !context.procedural)
    noteConstantUses({.functions = {*function}}, callSite);
  // The evaluation charges its interpreter's budget, which is not always the
  // request's (see AttemptCheckpoint): a repeat starts from what the first
  // attempt found.
  std::optional<
      std::pair<std::size_t, std::optional<ConstexprWorkBudget::Exhaustion>>>
      budgetAtStart;
  std::uint64_t needsAtStart = 0;
  auto result = withBodyDemands([&] {
    if (requestSession.bodyContext)
      needsAtStart = requestSession.bodyContext->needSerial();
    // The request's own budget is restored by the attempt's checkpoint.
    if (context.work != nullptr &&
        context.work != requestSession.constexprWork) {
      if (budgetAtStart) {
        context.work->steps = budgetAtStart->first;
        context.work->exhaustion = budgetAtStart->second;
      } else {
        budgetAtStart.emplace(context.work->steps, context.work->exhaustion);
      }
    }
    return executeStagedConstexprOnce(selected, arguments, substitution,
                                      receiver, callSite, context,
                                      expressionRoot);
  });
  if (!nativeConstants())
    return result;
  bool refused = result && context.lifetimeRefused;
  // Without a result the caller may interpret the body from its source. The
  // lifetime check has to accept the body first, as for any other execution.
  if (!result && !context.stagedProgramAccepted) {
    result =
        context.stagingRejection
            ? std::move(*context.stagingRejection)
            : constexprFailure(
                  callSite, ConstantEvaluationFailure::UnsupportedExpression,
                  "The code that this constant runs could not be lowered, "
                  "so its lifetimes were not checked.");
    // So is a limit that was met before anything ran. The constant might not
    // take that path.
    refused = true;
  }
  // The open question that this constant helps to answer is asked again for
  // each concrete type, and so is the constant if it depends on that type.
  const bool askedAgain =
      requestSession.dispensableQuestion && openConstantInputs(substitution);
  if (refused && !context.dispensable && !askedAgain) {
    ConstexprInterpreter::Refused refusal{.location = result->location,
                                          .detail = result->detail,
                                          .errors =
                                              std::move(context.lifetimeErrors),
                                          .callSite = callSite};
    if (requestSession.bodyContext)
      refusal.missing = requestSession.bodyContext->neededSince(needsAtStart);
    if (context.expressionRoot)
      context.refused.push_back(std::move(refusal));
    else
      noteConstantRefusal(refusal);
  }
  return result;
}

auto SemanticVisitor::Impl::noteConstantRefusal(
    const ConstexprInterpreter::Refused &refused) -> void {
  const auto results = requestSession.stagedConstants;
  if (!results)
    throw std::logic_error("a refused constant without a request");
  const auto sameLine = [](const SourceSpan &left, const SourceSpan &right) {
    return left.source == right.source && left.line == right.line;
  };
  const auto record = [&](Diagnostic diagnostic, std::string reason,
                          bool proven, bool library) {
    // Where the user's code asks for the constant.
    for (const auto *site = results->site; site; site = site->outer) {
      const Token asks = expressionToken(*site->expression);
      const SourceSpan place = diagnostic.primary;
      if (asks.lexeme.empty() || isCompilerTrustedRequester(asks) ||
          sameLine(tokenSpan(asks), place))
        continue;
      if (library) {
        diagnostic.primary = tokenSpan(asks);
        diagnostic.related.push_back(
            {place, "The constant is in this library code."});
      } else {
        diagnostic.related.push_back(
            {tokenSpan(asks), "The constant is needed here."});
      }
      break;
    }
    ++results->refusalSerial;
    auto keep = [results, refusal = StagedConstantResults::Refusal{
                              .diagnostic = std::move(diagnostic),
                              .reason = std::move(reason),
                              .proven = proven,
                              .missing = refused.missing}] {
      const auto known =
          std::ranges::find_if(results->refusals, [&](const auto &other) {
            return other.same(refusal);
          });
      if (known == results->refusals.end())
        results->refusals.push_back(refusal);
      else
        known->missing.insert(known->missing.end(), refusal.missing.begin(),
                              refusal.missing.end());
    };
    if (requestSession.bodyContext)
      requestSession.bodyContext->keep(std::move(keep));
    else
      keep();
  };
  const Token &where =
      refused.location.lexeme.empty() ? refused.callSite : refused.location;
  if (refused.errors.empty()) {
    auto diagnostic =
        makeDiagnostic(DiagnosticId::RegionProofIncomplete, tokenSpan(where),
                       {"the code that a constant runs"});
    if (!refused.detail.empty())
      diagnostic.message += " " + refused.detail;
    std::string reason =
        refused.detail.empty() ? diagnostic.message : refused.detail;
    record(std::move(diagnostic), std::move(reason), false,
           isCompilerTrustedRequester(where));
  }
  for (const Diagnostic &error : refused.errors)
    if (error.severity == DiagnosticSeverity::Error) {
      Token at = where;
      at.source = error.primary.source;
      at.position = error.primary.start;
      record(error, error.message, true, isCompilerTrustedRequester(at));
    }
}

bool SemanticVisitor::Impl::StagedConstantResults::Refusal::reportedBy(
    std::span<const Diagnostic> errors) const {
  const auto says = [&](const Diagnostic &error) {
    if (proven)
      return error.code == diagnostic.code && error.message == reason;
    const auto has = [&](const std::string &text) {
      return text.find(reason) != std::string::npos;
    };
    return has(error.message) || std::ranges::any_of(error.hints, has) ||
           std::ranges::any_of(error.related, has, &RelatedDiagnostic::message);
  };
  const auto near = [&](const SourceSpan &span) {
    const auto same = [&](const SourceSpan &place) {
      return place.source == span.source && place.line == span.line;
    };
    return same(diagnostic.primary) ||
           std::ranges::any_of(diagnostic.related, same,
                               &RelatedDiagnostic::span);
  };
  return std::ranges::any_of(errors, [&](const Diagnostic &error) {
    return error.severity == DiagnosticSeverity::Error && says(error) &&
           (near(error.primary) ||
            std::ranges::any_of(error.related, near, &RelatedDiagnostic::span));
  });
}

auto SemanticVisitor::Impl::constantRefusals(
    std::span<const Diagnostic> reported, std::size_t first) const
    -> std::vector<Diagnostic> {
  std::vector<Diagnostic> open;
  if (!requestSession.stagedConstants)
    return open;
  const auto &refusals = requestSession.stagedConstants->refusals;
  for (std::size_t index = first; index < refusals.size(); ++index)
    if (!refusals[index].reportedBy(reported) &&
        !refusals[index].reportedBy(open))
      open.push_back(refusals[index].diagnostic);
  return open;
}

std::vector<const FunctionDecl *>
SemanticVisitor::Impl::bodiesMissingInConstants() const {
  std::vector<const FunctionDecl *> bodies;
  if (const auto &constants = requestSession.stagedConstants)
    for (const auto &refusal : constants->refusals)
      bodies.insert(bodies.end(), refusal.missing.begin(),
                    refusal.missing.end());
  return bodies;
}

auto SemanticVisitor::Impl::settleConstantRefusals() -> void {
  for (Diagnostic &refusal : constantRefusals(diagnostics))
    diagnostics.push_back(std::move(refusal));
}

auto SemanticVisitor::Impl::executeStagedConstexprOnce(
    const std::variant<const FunctionDecl *, ResolvedConstructionInfo>
        &selected,
    const std::vector<ConstantValue> &arguments,
    const GenericSubstitution &substitution,
    const std::optional<ConstantValue> &receiver, const Token &callSite,
    ConstexprInterpreter &context, const Expr *expressionRoot)
    -> std::optional<ConstexprEvaluation> {
  // A repeated attempt, or a later call through this context, states its own.
  context.stagingRejection.reset();
  context.stagedProgramAccepted = false;
  context.lifetimeRefused = false;
  context.lifetimeErrors.clear();
  if (sourceGraph == nullptr || sources == nullptr) {
    return std::nullopt;
  }
  // Nested required constants use the canonical completed catalog, never the
  // caller's partially analyzed instance delta, whatever kind of instance is
  // being reanalysed. Each worker still owns its scopes and semantic delta;
  // only the bounded work account is shared.
  const SemanticModel &canonicalModel = constexprStagingModel();
  const auto *function = std::get_if<const FunctionDecl *>(&selected);
  const auto *construction = std::get_if<ResolvedConstructionInfo>(&selected);
  if (function && *function)
    (void)requireBody(*function);
  noteConstexprAvailabilityObserved();

  std::optional<FunctionDecl> expressionEntry;
  // A model that nothing but its demand sink observes is read in place and
  // lent the entry: a copy of a whole program's facts costs far more than the
  // evaluation. The partial delta of an open reanalysis is small, and reading
  // it can mark its base and journal, so its reader keeps a private copy.
  std::optional<SemanticModel> expressionModel;
  std::optional<SemanticModel::LentFunction> expressionFunction;
  if (expressionRoot) {
    // Keep the already checked expression at its original lexical and
    // ownership context. Only the private staged entry and its outer
    // full-expression boundary are new.
    auto name = callSite;
    name.kind = TokenKind::IDENTIFIER;
    name.lexeme = "$constexpr-expression";
    name.generated = true;
    auto keyword = callSite;
    keyword.kind = TokenKind::CONSTEXPR;
    auto statement = std::make_shared<ReturnStmt>(callSite, nullptr);
    expressionEntry.emplace(
        TypeRef(name), name, std::vector<GenericParameter>{},
        std::vector<Parameter>{},
        std::make_unique<BlockStmt>(StmtList{statement}), std::nullopt,
        ReceiverMutability::ReadOnly, Mutability::Immutable, std::nullopt,
        std::nullopt, std::nullopt, std::nullopt, std::nullopt,
        LanguageLinkage::Gti, keyword);
    const auto type =
        constexprType(semanticModel.typeOf(*expressionRoot), context);
    // A published borrow must pass the ordinary MIR proof of a static
    // result. The executor additionally proves the backing datum is constexpr.
    const bool staticResult =
        (type.kind == SemanticType::Class || type.kind == SemanticType::Enum) &&
        containsBorrowedState(type);
    FunctionInfo entryInfo{.id = nextFunctionId,
                           .sourceUnit = currentSourceUnit,
                           .declaration = &*expressionEntry,
                           .qualifiedName = name.lexeme,
                           .returnType = type,
                           .constexprFunction = true,
                           .returnBorrowOrigin = staticResult
                                                     ? BorrowOriginKind::Global
                                                     : BorrowOriginKind::None};
    if (semanticModel.onlyDemandObservesReads()) {
      expressionFunction.emplace(SemanticModel::LentFunction{
          .info = std::move(entryInfo),
          .statement = statement.get(),
          .fullExpressions = {
              {.order = semanticModel.fullExpressions().size() + 1,
               .statement = statement.get(),
               .roots = {expressionRoot}}}});
    } else {
      expressionModel.emplace(semanticModel);
      if (workMetrics)
        ++workMetrics->constexprStagedModelCopies;
      expressionModel->setFunctionDemandSink(nullptr);
      expressionModel->setCallJournal(nullptr);
      expressionModel->record(*expressionEntry, std::move(entryInfo));
      expressionModel->recordAnalyzedFunctionBody(*expressionEntry);
      expressionModel->recordFullExpression(*statement, *expressionRoot);
    }
  }
  const SemanticModel &stagingModel = expressionModel  ? *expressionModel
                                      : expressionRoot ? semanticModel
                                                       : canonicalModel;
  // Open around every direct read of `stagingModel`. It is inert unless this
  // evaluation lends the analyzer's own model an entry.
  const SemanticModel *const lendingModel =
      expressionFunction ? &semanticModel : nullptr;
  const SemanticModel::LentFunction *const lentEntry =
      expressionFunction ? &*expressionFunction : nullptr;
  const auto *info =
      expressionFunction      ? &expressionFunction->info
      : expressionEntry       ? stagingModel.findFunction(*expressionEntry)
      : function && *function ? stagingModel.findFunction(**function)
                              : nullptr;
  // A private procedural declaration in another file of the same logical
  // module is available through membership once its body demand completes.
  // This exception is confined to the selected macro root. Ordinary constexpr
  // calls keep their lexical declaration order.
  const bool moduleMacro =
      context.procedural && function && *function &&
      (*function)->isProceduralMacro() && info && sourceGraph &&
      currentSourceUnit != info->sourceUnit &&
      sourceGraph->sameModule(currentSourceUnit, info->sourceUnit);
  if ((function && !expressionRoot &&
       (info == nullptr || !constexprDefinitionsAnalyzed.contains(*function) ||
        (!moduleMacro && !declaredBeforeCurrent(*function)))) ||
      (construction && !construction->generatedDefault &&
       (!constexprConstructorsAnalyzed.contains(construction->declaration) ||
        !declaredBeforeCurrent(construction->declaration)))) {
    if (function)
      noteOutOfOrder(*function);
    return std::nullopt;
  }
  const std::size_t enclosingDepth = context.work->stagingDepth;
  const void *const stagedTarget =
      expressionRoot ? static_cast<const void *>(expressionRoot)
      : function     ? static_cast<const void *>(*function)
                     : static_cast<const void *>(construction->declaration);
  const auto stagedAlready = [&](const auto &open) {
    return open.declaration == stagedTarget;
  };
  // An expression of an instance has one value. Asked for while the same
  // instance is still evaluating it, it can never be found.
  if (expressionRoot && reanalysisKey &&
      std::ranges::any_of(context.work->stagingChain, [&](const auto &open) {
        return stagedAlready(open) && open.instance == *reanalysisKey;
      }))
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedExpression,
        "This expression is needed to evaluate itself, so its constant "
        "definition is recursive.");
  if (context.work->stagingChain.size() >= stagedNestingLimit) {
    context.work->headroom.stages = 0;
    // A fixed implementation limit, not a CompileLimits entry: no limit to
    // attribute and no configuration hint (see stagedNestingLimit).
    recordLimitExhaustion(context, nullptr);
    const std::string name =
        function ? info->qualifiedName
                 : (construction->declaration != nullptr
                        ? construction->declaration->name().lexeme
                        : typeSpelling(construction->constructedType));
    const bool cyclic =
        std::ranges::any_of(context.work->stagingChain, stagedAlready);
    return constexprFailure(
        callSite, ConstantEvaluationFailure::ResourceLimit,
        "Nested constexpr staging depth (" +
            std::to_string(stagedNestingLimit) + ") exceeded" +
            (cyclic ? ": '" + name +
                          "' is staged again while its own staging is in "
                          "progress, so its constant definition is recursive "
                          "or cyclic through compile-time staging."
                    : " while staging '" + name +
                          "'; this fixed implementation limit is separate "
                          "from the call-depth limit."));
  }
  if (enclosingDepth + context.callDepth >= compileLimits.constexprDepth) {
    context.work->headroom.calls = 0;
    recordLimitExhaustion(context, &CompileLimits::constexprDepth);
    return constexprFailure(
        callSite, ConstantEvaluationFailure::ResourceLimit,
        "Nested constexpr staging exceeded the compiler call-depth limit.");
  }
  struct StagingDepthGuard {
    ConstexprWorkBudget &work;
    std::size_t saved;
    ConstexprWorkBudget::Headroom parent;
    ~StagingDepthGuard() {
      work.stagingDepth = saved;
      work.stagingChain.pop_back();
      parent.restrictTo(work.headroom);
      work.headroom = parent;
    }
  } depthGuard{*context.work, enclosingDepth, context.work->headroom};
  context.work->stagingDepth += context.callDepth + 1;
  context.work->stagingChain.push_back(
      {stagedTarget,
       reanalysisKey ? std::optional(*reanalysisKey) : std::nullopt});
  const auto nesting = context.work->stagingChain.size();
  auto &headroom = context.work->headroom;
  headroom = {compileLimits.constexprDepth - context.work->stagingDepth,
              stagedNestingLimit - nesting};
  const auto ceilings = [&]() -> ConstexprWorkBudget::Headroom {
    return {context.work->stagingDepth - 1 + headroom.calls,
            nesting + headroom.stages};
  };
  const auto &verificationCache =
      requestSession.stagedConstants
          ? requestSession.stagedConstants->proceduralVerificationCache
          : proceduralVerificationCache;
  const auto cache =
      verificationCache ? verificationCache->stagedDependencies : nullptr;
  const auto *proofHost = context.procedural && reuseConstantEvaluations
                              ? storedMacroProofs()
                              : nullptr;
  // While macro proofs are saved: the nested evaluations a producer leaves
  // resident are named, and those of a restored producer are recognized.
  const auto command = verificationCache && reuseConstantEvaluations
                           ? verificationCache->commandProducers
                           : nullptr;
  const bool savesProofs =
      reuseConstantEvaluations && (storedMacroProofs() || command);
  const auto &priorConstants = requestSession.stagedConstants;
  const bool namesResidents = savesProofs && priorConstants &&
                              priorConstants->enabled &&
                              (!priorConstants->preparing.empty() ||
                               !priorConstants->restored.residents.empty());
  const bool trackVisibility =
      (cache && !context.procedural && !expressionRoot && !enclosingDepth &&
       !concreteReanalysis());
  std::vector<FunctionId> visibleFunctions;
  std::vector<ConstructorId> visibleConstructors;
  std::vector<FunctionId> completed;
  std::vector<ConstructorId> constructors;
  for (const auto *declaration : constexprConstructorsAnalyzed) {
    if (const auto *candidate = stagingModel.findConstructor(*declaration)) {
      constructors.push_back(candidate->id);
      if ((trackVisibility || namesResidents) &&
          declaredBeforeCurrent(declaration))
        visibleConstructors.push_back(candidate->id);
    }
  }
  // Building keys reads every definition's record; that is not a demand.
  std::vector<FunctionId> keyCompleted;
  const bool trackPendingMacro = context.procedural && !expressionRoot;
  std::unordered_map<FunctionId, const FunctionDecl *> pendingMacroDefinitions;
  {
    const FunctionDemandScope pauseStaging(stagingModel, nullptr);
    const FunctionDemandScope pauseCanonical(semanticModel, nullptr);
    for (const auto *declaration : constexprDefinitionsAnalyzed) {
      if (const auto *candidate = stagingModel.findFunction(*declaration)) {
        completed.push_back(candidate->id);
        if ((trackVisibility || namesResidents) &&
            declaredBeforeCurrent(declaration))
          visibleFunctions.push_back(candidate->id);
      }
    }
    if (expressionRoot)
      completed.push_back(info->id);
    keyCompleted = completed;
    for (const FunctionDecl *declaration : pendingConstexprDefinitions())
      if (const auto *candidate = stagingModel.findFunction(*declaration)) {
        keyCompleted.push_back(candidate->id);
        if ((trackVisibility || namesResidents) &&
            declaredBeforeCurrent(declaration))
          visibleFunctions.push_back(candidate->id);
        if (trackPendingMacro)
          pendingMacroDefinitions.emplace(candidate->id, declaration);
      }
  }
  // A success this request already proved is replayed (see
  // StagedConstantResults), unless the outer authority has since closed a
  // failed concrete query that a fresh evaluation would observe.
  if (!requestSession.stagedConstants) {
    requestSession.stagedConstants = std::make_shared<StagedConstantResults>();
    requestSession.stagedConstants->enabled = reuseConstantEvaluations;
    requestSession.stagedConstants->instances = constantInstances;
    requestSession.stagedConstants->uses = constantUses;
    requestSession.stagedConstants->nativeBorrowCheck = nativeBorrowCheck;
    requestSession.stagedConstants->proceduralBodyJobs = proceduralBodyJobs;
    requestSession.stagedConstants->proceduralVerificationCache =
        proceduralVerificationCache;
  }
  const auto stagedConstants = requestSession.stagedConstants;
  const auto &concreteEffects = requestSession.programConcreteEffects;
  std::vector<SymbolId> storageDependencies;
  const auto collectStorage = [&](const ConstantValue &value) {
    const auto storage = constantAddressDependencies(value);
    storageDependencies.insert(storageDependencies.end(), storage.begin(),
                               storage.end());
  };
  for (const auto &argument : arguments)
    collectStorage(argument);
  if (receiver)
    collectStorage(*receiver);
  // A closure with external addresses must contain the named storage.
  const auto reuseKey =
      !expressionRoot &&
              (!concreteEffects || concreteEffects->invalidInstances.empty())
          ? stagedConstantKey(selected, info, arguments, substitution, receiver,
                              keyCompleted, constructors)
          : std::nullopt;
  const std::size_t depth = enclosingDepth + context.callDepth;
  const auto residentIdentity = [&](bool closure) -> std::string {
    if (!namesResidents || !reuseKey ||
        (closure && !storageDependencies.empty()))
      return {};
    auto k = *reuseKey;
    if (closure) {
      k.arguments.clear();
      k.receiver.reset();
    }
    // The parts of the key that name syntax.
    std::string syntax = closure ? "closure" : "result";
    const auto add = [&](const Token &token) {
      syntax += token.source.text() + ":" + std::to_string(token.position) +
                ":" + std::to_string(token.expansion) + ";";
    };
    if (k.declaration)
      add(k.declaration->name());
    syntax += k.generatedDefault ? "generated" : "written";
    for (const auto *list : {&k.defaultArguments, &k.designatedArguments}) {
      syntax += std::to_string(list->size()) + ";";
      for (const Expr *value : *list)
        if (value)
          add(expressionToken(*value));
    }
    return stagedQueryIdentity({0,
                                0,
                                k.function,
                                k.constructor,
                                k.constructedType,
                                k.typeArguments,
                                k.valueArguments,
                                k.parameterTypes,
                                k.kind,
                                k.directInitialization,
                                k.substitution,
                                k.arguments,
                                k.receiver,
                                concreteReanalysis(),
                                visibleFunctions,
                                visibleConstructors,
                                keyCompleted,
                                constructors,
                                compileLimitsIdentity(compileLimits),
                                std::move(syntax)});
  };
  const auto resultIdentity =
      context.procedural ? std::string{} : residentIdentity(false);
  const auto closureIdentity = residentIdentity(true);
  // Only a warm build may have restored residents, so the other keys must not
  // see lists that were collected just to name them.
  if (!trackVisibility) {
    visibleFunctions.clear();
    visibleConstructors.clear();
  }
  // Only for a build's own evaluation. A producer staged now records what its
  // nested evaluations publish.
  const auto restoredResident =
      [&](const std::string &identity) -> const StagedEffects::Resident * {
    if (identity.empty() || !stagedConstants->preparing.empty())
      return nullptr;
    const auto &residents = stagedConstants->restored.residents;
    const auto found = residents.find(identity);
    const bool usable =
        found != residents.end() && found->second.depth >= depth &&
        std::ranges::none_of(
            found->second.pendingCallees, [&](std::size_t callee) {
              return std::ranges::find(completed, callee) != completed.end();
            });
    return usable ? &found->second : nullptr;
  };
  if (reuseKey && !context.procedural) {
    const auto *reused = stagedConstants->find(*reuseKey);
    // A void success replays only where a fresh void completion would be
    // accepted; elsewhere the fresh evaluation reports it as before.
    if (reused != nullptr && reused->depth >= depth &&
        context.work->steps + reused->steps <= compileLimits.constexprSteps &&
        (!reused->voidCompletion || context.allowVoidCompletion)) {
      const StagedWorkScope replayWork(false, StagedWorkPhase::Replay);
      context.work->steps += reused->steps;
      headroom.restrictTo(reused->ceilings.above(depth, nesting));
      appendStagedWarnings(reused->warnings);
      if (reused->runs)
        noteConstantUses(*reused->runs, callSite);
      stagedConstants->noteEffects(reused->effects, true);
      stagedConstants->noteResident(resultIdentity, reused->depth);
      if (reused->nativeObjectLayout)
        semanticModel.requireNativeObjectLayout();
      if (workMetrics != nullptr)
        ++workMetrics->constexprStagedReuses;
      if (reused->voidCompletion)
        return ConstexprEvaluation{.voidCompletion = true,
                                   .location = callSite};
      return ConstexprEvaluation{.value = reused->value, .location = callSite};
    }
  }
  // Before preparing a worker, HIR or MIR, check whether this exact imported
  // invocation already ran. A nested staging request can depend on the
  // enclosing execution, so it stays on the ordinary path.
  const bool resultResident = restoredResident(resultIdentity);
  bool mayRunEditable = true;
  const auto dependencyKey = [&]() -> std::string {
    if (resultResident || !cache || !stagedConstants->enabled || !reuseKey ||
        context.procedural || enclosingDepth || !storageDependencies.empty() ||
        requestSession.layoutAssertionWork)
      return {};
    const auto &k = *reuseKey;
    DependencyBindings bindings{stagingModel, *cache, {}};
    const Token *name = nullptr;
    SourceUnitId unit = 0;
    if (info) {
      unit = info->sourceUnit;
      name = &(*function)->name();
    } else if (k.declaration && !k.generatedDefault &&
               k.defaultArguments.empty() && k.designatedArguments.empty()) {
      name = &k.declaration->name();
      const auto *owner = stagingModel.findClassType(k.constructedType.classId);
      if (!owner || !bindings.type(k.constructedType))
        return {};
      unit = owner->sourceUnit;
    }
    if (!name || name->generated || name->expansion || !cache->fixed(unit))
      return {};
    for (const auto &t : k.typeArguments)
      if (!bindings.type(t))
        return {};
    for (const auto &t : k.parameterTypes)
      if (!bindings.type(t))
        return {};
    for (const auto &v : k.valueArguments)
      if (!bindings.concrete(v))
        return {};
    std::vector<GenericParameterId> typeParameters;
    for (const auto &[id, _] : k.substitution.types)
      typeParameters.push_back(id);
    std::ranges::sort(typeParameters);
    for (auto id : typeParameters)
      if (!bindings.type(k.substitution.types.at(id)))
        return {};
    for (const auto &[_, v] : k.substitution.values)
      if (!bindings.concrete(v))
        return {};
    for (const auto &v : k.arguments)
      if (!bindings.value(v))
        return {};
    if (k.receiver && !bindings.value(*k.receiver))
      return {};
    mayRunEditable = bindings.editable || !cache->uneditable(unit);
    return stagedQueryIdentity({unit,
                                name->position,
                                k.function,
                                k.constructor,
                                k.constructedType,
                                k.typeArguments,
                                k.valueArguments,
                                k.parameterTypes,
                                k.kind,
                                k.directInitialization,
                                k.substitution,
                                k.arguments,
                                k.receiver,
                                concreteReanalysis(),
                                std::move(visibleFunctions),
                                std::move(visibleConstructors),
                                keyCompleted,
                                constructors,
                                compileLimitsIdentity(compileLimits),
                                std::move(bindings.identity)});
  }();
  if (!dependencyKey.empty()) {
    // It does not say which functions it ran.
    const auto saved =
        stagedConstants->instances || (stagedConstants->uses && mayRunEditable)
            ? std::string_view()
            : cache->find(dependencyKey);
    auto answer = decodeStagedConstant(saved);
    DependencyBindings bindings{stagingModel, *cache, {}};
    if (answer && answer->depth >= depth &&
        context.work->steps <= compileLimits.constexprSteps &&
        answer->steps <= compileLimits.constexprSteps - context.work->steps &&
        bindings.value(answer->value) &&
        bindings.identity == answer->bindings) {
      const StagedWorkScope replayWork(false, StagedWorkPhase::Replay);
      context.work->steps += answer->steps;
      // A dependency result carries no nested staging evidence. It can
      // only be loaded at the outermost level.
      headroom = {};
      if (answer->nativeObjectLayout)
        semanticModel.requireNativeObjectLayout();
      if (workMetrics)
        ++workMetrics->constexprStagedReuses;
      cache->retain(dependencyKey, saved);
      ++cache->constants;
      return ConstexprEvaluation{.value = std::move(answer->value),
                                 .location = callSite};
    }
  }
  const std::size_t stepsBefore = context.work->steps;
  // The closure this evaluation executes: an equal closure this request
  // already lowered (see StagedConstantResults), or a fresh lowering.
  std::optional<StagedConstantResults::Key> closureKey;
  if (stagedConstants->enabled && reuseKey && storageDependencies.empty()) {
    closureKey = *reuseKey;
    closureKey->arguments.clear();
    closureKey->receiver.reset();
  }
  using Codec = mir_detail::StagedProgramCodec;
  using Closure = StagedConstantResults::Closure;
  using Reach = MacroProofAccess::Reach;
  const auto proofStart = std::chrono::steady_clock::now();
  std::optional<StagedWorkScope> proofWork;
  mir_detail::ProducerKey producerKey;
  if (context.procedural) {
    proofWork.emplace(true, StagedWorkPhase::Probe);
    if (closureKey && info && function && sources && sourceGraph &&
        !proceduralActive.empty() &&
        !(requestSession.layoutAssertionWork &&
          requestSession.layoutAssertionWork->failure)) {
      const FunctionDemandScope pause(stagingModel, nullptr);
      producerKey.identity = Codec::producerIdentity(
          *sourceGraph, stagingModel, *info, substitution,
          context.procedural->types, compileLimitsIdentity(compileLimits),
          rawPointerAudit);
    }
  }
  const auto &proofKey = producerKey.identity;
  const auto editor = proofHost && verificationCache
                          ? verificationCache->editorProducers
                          : nullptr;
  const bool speculative = verificationCache && verificationCache->speculative;
  const bool traceProof =
      context.procedural && std::getenv("GTI_TRACE_MACRO_PROOFS");
  const auto refused = [&](const char *reason) {
    if (traceProof)
      std::fprintf(stderr, "macro-proof-validation name=%s result=%s\n",
                   info->qualifiedName.c_str(), reason);
    return false;
  };
  const auto packageReference =
      context.procedural ? context.procedural->programReference : std::string{};
  const bool hasBudget = context.work->steps <= compileLimits.constexprSteps;
  std::shared_ptr<const Closure> closure;
  bool reschedule = false;
  const auto matches = [](const FunctionInfo *f, const auto &fact) {
    return f && f->declaration && f->qualifiedName == fact.name &&
           f->declaration->name().source.text() == fact.source &&
           f->declaration->name().position == fact.offset &&
           !f->declaration->name().generated &&
           !f->declaration->name().expansion &&
           f->requiresCThreadRuntime == fact.requiresCThreadRuntime;
  };
  const auto rebind = [&](Closure::Producer &producer) -> FunctionId {
    const FunctionDemandScope pause(stagingModel, nullptr);
    FunctionId entry = 0;
    std::unordered_set<FunctionId> used;
    for (const auto &fact : producer.facts().functions) {
      const auto *f = stagingModel.findFunction(fact.id);
      if (!matches(f, fact)) {
        if (fact.control)
          return 0;
        // An earlier, unrelated unit added or removed declarations.
        // An import can bind only a unique definition-site token.
        const auto unit = sourceGraph->sourceUnitForPath(fact.source);
        if (!unit)
          return 0;
        f = nullptr;
        for (const auto *m = &stagingModel; m; m = m->base) {
          auto signatures = m->registeredSignatures(unit);
          for (auto *candidate : signatures.functions)
            if (matches(candidate, fact)) {
              if (f && f->id != candidate->id)
                return 0;
              f = candidate;
            }
        }
        if (!f || !matches(stagingModel.findFunction(f->id), fact))
          return 0;
      }
      if (!used.insert(f->id).second ||
          !producer.bindings.emplace(fact.id, f->id).second)
        return 0;
      if (f->id == info->id)
        entry = fact.id;
    }
    return entry;
  };
  const auto available = [&](const Closure::Producer &producer,
                             const auto &pendingCallees) {
    const auto &evidence = producer.facts();
    if (evidence.depth < depth || evidence.nesting < nesting)
      return refused("depth");
    const std::unordered_set<FunctionId> ready(completed.begin(),
                                               completed.end());
    for (auto id : pendingCallees)
      if (ready.contains(id))
        return refused("completed-placeholder");
    const FunctionDemandScope pause(stagingModel, nullptr);
    std::vector<const FunctionDecl *> needs;
    for (const auto &fact : evidence.functions) {
      const auto id = producer.live(fact.id);
      if (!matches(stagingModel.findFunction(id), fact))
        return refused("declaration");
      if (!fact.required || ready.contains(id))
        continue;
      const auto &bodies = requestSession.bodyContext;
      const auto found = pendingMacroDefinitions.find(id);
      if (!bodies || found == pendingMacroDefinitions.end() ||
          !bodies->canReschedule(found->second))
        return refused("required-function");
      needs.push_back(found->second);
    }
    for (const auto &fact : evidence.constructors) {
      const auto finished = [&](const ConstructorDecl *declaration) {
        const auto &name = declaration->name();
        return !name.generated && !name.expansion &&
               name.position == fact.offset &&
               name.source.text() == fact.source &&
               stagingModel.findConstructor(*declaration);
      };
      if (std::ranges::count_if(constexprConstructorsAnalyzed, finished) != 1)
        return refused("required-constructor");
    }
    if (!needs.empty()) {
      // Match the ordinary HIR frontier. A saved program may request a
      // definition, never make an unfinished definition executable.
      for (const auto *body : needs)
        noteBodyNeed(body);
      reschedule = true;
      return refused("deferred");
    }
    return true;
  };
  const auto retain = [&](const std::shared_ptr<Closure> &value) {
    auto &slot = stagedConstants->producers[proofKey];
    slot.pending = value;
    writeBodyDependentCache([stagedConstants, proofKey, value] {
      stagedConstants->producers[proofKey].published = value;
    });
  };
  if (!proofKey.empty() && hasBudget) {
    const auto it = stagedConstants->producers.find(proofKey);
    if (it != stagedConstants->producers.end()) {
      auto candidate = it->second.pending.lock();
      if (!candidate)
        candidate = it->second.published;
      if (candidate && candidate->producer &&
          candidate->steps <=
              compileLimits.constexprSteps - context.work->steps &&
          available(*candidate->producer, candidate->pendingCallees))
        closure = std::move(candidate);
    }
  } else if (closureKey && hasBudget) {
    closure = stagedConstants->findClosure(
        *closureKey, depth, compileLimits.constexprSteps - context.work->steps,
        completed);
  }
  if (reschedule)
    return std::nullopt;
  if (closure && context.procedural)
    countWork(WorkKind::MemoryHits);
  const auto *restoredClosure =
      closure ? nullptr : restoredResident(closureIdentity);
  const bool closureResident = resultResident || restoredClosure;
  std::vector<MacroObservation> declarationInputs;
  // A caller may have evaluated an unrelated sizeof before this request.
  // Carry its requirement into the consuming analysis on both paths, never
  // into another caller's producer, invocation or expansion.
  const bool inheritedLayout =
      context.procedural && stagingModel.requiresNativeObjectLayout();
  std::string sourceEvidence;
  mir_detail::ProducerPositions positions;
  if (!closure && !proofKey.empty() && (proofHost || command)) {
    std::string profile, sourceProfile;
    if (verificationCache)
      if (const auto *entry = sourceGraph->findUnit(sourceGraph->entryUnit())) {
        profile = verificationCache->effectsProfile(entry->path.string());
        if (command)
          sourceProfile =
              verificationCache->effectsProfile(entry->path.string(), true);
      }
    producerKey.dependencies = Codec::producerInputs(
        *sourceGraph, *sources, info->sourceUnit, info->bodyDeclaration(),
        profile,
        verificationCache ? std::string_view(verificationCache->packageRecords)
                          : std::string_view{},
        declarationInputs, command ? &sourceEvidence : nullptr, sourceProfile,
        &positions);
  }
  if (traceProof && !closure)
    std::fprintf(
        stderr,
        "macro-proof-lookup name=%s locator=%zx inputs=%zx "
        "editor=%u inspection=%u host=%u cache=%u budget=%u depth=%zu\n",
        info->qualifiedName.c_str(), std::hash<std::string>{}(proofKey),
        std::hash<std::string>{}(producerKey.dependencies),
        unsigned(bool(editor)), unsigned(bool(stagedConstants->instances)),
        unsigned(bool(proofHost)), unsigned(bool(verificationCache)),
        unsigned(hasBudget), depth);
  bool restoredProducer = false;
  const char *proofState = closure                    ? "memory"
                           : producerKey && proofHost ? "miss"
                                                      : "bypass";
  if (!closure && producerKey && (proofHost || command) &&
      !stagedConstants->instances && hasBudget) {
    std::optional<mir_detail::MacroProof> saved;
    std::shared_ptr<Closure::Producer> source;
    auto *snapshot = sourceGraph->macroInputs();
    bool fromCommand = false;
    bool inputsChanged = false;
    const auto stale = [&](const char *reason) {
      inputsChanged = true;
      return refused(reason);
    };
    const auto probeNext = [&] {
      return !saved && !reschedule && !inputsChanged;
    };
    auto load = [&](std::string bytes, bool live = false) {
      if (bytes.empty())
        return false;
      auto record = Codec::decodeRecord(
          live ? mir_detail::ProducerKey{proofKey, sourceEvidence}
               : producerKey,
          bytes);
      if (!record)
        return refused("dependencies");
      // Earlier expansions consumed by declarations are producer inputs,
      // independent of the caller. A file read while executing a macro,
      // however, can be relative to a different consumer package. A new
      // consumer supplies its own inputs on execution. Never interpret
      // those paths under a previous consumer's root.
      const auto &before = record->evidence.declarationsRead;
      if ((!before.empty() && (!snapshot || !snapshot->matches(before))) ||
          std::ranges::any_of(declarationInputs, [&](const auto &now) {
            return std::ranges::find(before, now) == before.end();
          }))
        return stale("declaration-inputs");
      const auto *access = context.procedural->inputs;
      if (!record->execution.empty() &&
          (!snapshot || !access || !access->caller))
        return stale("caller");
      for (const auto &scope : record->execution)
        if (scope.caller == access->caller->identity &&
            !snapshot->matches(scope.observations))
          return stale("observations");
      auto candidate = std::make_shared<Closure::Producer>();
      candidate->record = std::move(*record);
      if (!candidate->bindLocations(positions))
        return refused("locations");
      auto root = rebind(*candidate);
      if (!root)
        return refused("binding");
      auto types = producerSyntaxInArchive(*sourceGraph, stagingModel,
                                           context.procedural->types,
                                           candidate->record.evidence.syntax);
      if (!types)
        return refused("syntax-binding");
      auto proof = Codec::open(candidate->record.program, stagingModel, root,
                               *types, &candidate->locations);
      if (!proof)
        return refused("program");
      if (proof->steps > compileLimits.constexprSteps - context.work->steps)
        return refused("steps");
      const auto translate = [&](auto &ids) {
        for (auto &id : ids) {
          id = candidate->live(id);
          if (!id)
            return false;
        }
        std::ranges::sort(ids);
        return true;
      };
      if (!translate(proof->consulted) || !translate(proof->pendingCallees))
        return refused("references");
      for (auto &[key, resident] : proof->effects.residents)
        if (!translate(resident.pendingCallees))
          return refused("resident");
      if (!available(*candidate, proof->pendingCallees))
        return false;
      throwIfCancelled();
      const auto &reads = candidate->record.evidence.preparation;
      if (!reads.empty() && (!snapshot || !snapshot->replay(reads)))
        return stale("preparation-inputs");
      source = std::move(candidate);
      source->key = producerKey;
      source->published = !live;
      fromCommand = live;
      source->record.dependencies = producerKey.dependencies;
      source->commandSource = command && verificationCache->sourcePackage &&
                              sourceEvidence == producerKey.dependencies;
      saved = std::move(proof);
      return true;
    };
    // Records retained by this exact editor process are subject to the
    // same dependency and availability checks as authenticated disk bytes.
    if (editor)
      if (auto bytes = editor->read(proofKey); bytes && load(std::move(*bytes)))
        source->editorOnly = true;
    if (probeNext() && proofHost && proofHost->readFrom) {
      // An edit may have introduced a read that was absent on the clean
      // build. Prefer the project's observations when available. An older
      // proof with fewer reads must never mask a known changed input.
      // A different static closure still permits an independent lookup.
      load(proofHost->readFrom(proofKey, proofKey, Reach::Project));
      if (probeNext())
        load(proofHost->readFrom(proofKey, producerKey.dependencies,
                                 Reach::Shared));
    } else if (probeNext() && proofHost) {
      load(proofHost->read(proofKey, proofKey));
    }
    if (probeNext() && command && !sourceEvidence.empty() &&
        (!verificationCache->sourcePackage ||
         sourceEvidence == producerKey.dependencies)) {
      if (auto bytes = command->read(proofKey + sourceEvidence))
        load(std::move(*bytes), true);
    }
    if (reschedule)
      return std::nullopt;
    if (saved) {
      throwIfCancelled();
      auto restored = std::make_shared<StagedConstantResults::Closure>();
      restored->macro = std::move(saved->unit);
      restored->root = {MirBodyKind::Function, restored->macro->entry()};
      restored->requiresMir = true;
      restored->nativeObjectLayout = saved->native;
      restored->steps = saved->steps;
      restored->warnings = std::move(saved->warnings);
      restored->pendingCallees = std::move(saved->pendingCallees);
      restored->depth = depth;
      restored->macro->trace(/*fromProof=*/true);
      if (onMacroUnit)
        onMacroUnit(restored->macro);
      // Leave behind what staging this producer would have: its program and
      // receipts in the build's caches, the reference to that program, and
      // the library bodies it consulted. Saving must not change what a build
      // writes. A resident closure left them when it was prepared.
      auto &reference = context.procedural->programReference;
      reference.clear();
      // A retry may have inherited a constant from the deferred attempt.
      // A hit can skip that attempt. Restore the constant once if no prior
      // preparation here has covered its nesting depth. republish still
      // requires the exact program bytes to count a restoration.
      for (auto &row : saved->effects.programs)
        if (row.prepared == 0 && !row.macro && !row.key.empty() &&
            !stagedConstants->introduced(row))
          row.prepared = 1;
      if (!packageReference.empty()) {
        std::erase_if(saved->effects.programs,
                      [](const auto &row) { return row.macro; });
        saved->effects.program.clear();
      }
      context.restoredProceduralProgram =
          verificationCache && !closureResident &&
          verificationCache->republish(saved->effects);
      if (!closureResident && !saved->effects.program.empty()) {
        mir_detail::MacroInvocation invocation{.key = saved->effects.program};
        reference = Codec::reference(invocation);
      }
      for (const FunctionId id : saved->consulted)
        if (const auto *consulted = stagingModel.findFunction(id);
            consulted && consulted->declaration)
          static_cast<void>(stagingModel.findFunction(*consulted->declaration));
      restored->effects =
          std::make_shared<StagedEffects>(std::move(saved->effects));
      if (!restored->effects->residents.empty())
        writeBodyDependentCache([stagedConstants, effects = restored->effects] {
          for (const auto &[identity, resident] : effects->residents)
            stagedConstants->restored.reside(identity, resident);
        });
      restored->key = *closureKey;
      restored->producer = std::move(source);
      retain(restored);
      closure = std::move(restored);
      restoredProducer = true;
      proofState = fromCommand ? "memory" : "hit";
      countWork(fromCommand ? WorkKind::MemoryHits : WorkKind::ProofHits);
    }
  }
  proofWork.reset();
  std::string stagedDetail =
      function ? info->qualifiedName : std::string("constructor");
  for (const auto &[parameter, type] : substitution.types)
    stagedDetail += " " + typeSpelling(type);
  stagedDetail += " args=" + std::to_string(arguments.size());
  const PhaseTimeScope stagedScope("constexpr-staged-mir", stagedDetail);
  // Trace-only: extraction and staging time for a procedural request.
  const auto stageStart = proofStart;
  bool leavesClosure = false;
  if (closure != nullptr) {
    context.work->steps += closure->steps;
    if (closure->producer) {
      const auto &proof = closure->producer->facts();
      headroom.restrictTo({proof.depth - depth, proof.nesting - nesting});
    } else {
      headroom.restrictTo(closure->ceilings.above(depth, nesting));
    }
    if (closure->runs)
      noteConstantUses(*closure->runs, callSite);
    appendStagedWarnings(closure->warnings);
    stagedConstants->noteEffects(closure->effects, !restoredProducer);
    stagedConstants->noteResident(closureIdentity, closure->depth,
                                  closure->pendingCallees,
                                  closure->nativeObjectLayout);
    if (inheritedLayout || closure->nativeObjectLayout)
      semanticModel.requireNativeObjectLayout();
    if (workMetrics != nullptr) {
      ++workMetrics->constexprClosureReuses;
      if (context.procedural)
        ++workMetrics->proceduralClosureReuses;
    }
  } else {
    StagedWorkScope prepareWork(context.procedural != nullptr);
    const auto preparationStart = std::chrono::steady_clock::now();
    std::optional<MacroInputSnapshot::Capture> captureInputs;
    if (!proofKey.empty() && sourceGraph->macroInputs())
      captureInputs.emplace(*sourceGraph->macroInputs());
    // A proof may never discharge an unfulfilled need of this attempt.
    const auto needs = bodyNeedSerial();
    const auto effects = savesProofs && stagedConstants->enabled
                             ? std::make_shared<StagedEffects>()
                             : nullptr;
    const bool provesAgain =
        effects && (!proofKey.empty() || !stagedConstants->preparing.empty());
    struct PreparationScope {
      StagedConstantResults &results;
      const std::shared_ptr<StagedEffects> &effects;
      PreparationScope(StagedConstantResults &results,
                       const std::shared_ptr<StagedEffects> &effects)
          : results(results), effects(effects) {
        if (effects)
          results.preparing.push_back({effects.get(), {}});
      }
      ~PreparationScope() {
        if (!effects)
          return;
        results.preparing.pop_back();
        results.noteEffects(effects, false);
      }
    } preparation{*stagedConstants, effects};
    std::optional<FunctionDemandCapture> demands;
    if (!proofKey.empty())
      demands.emplace(stagingModel);
    // Reanalysis may reset all body-local scopes and flow. Never run it on
    // this in-progress visitor. The worker reads the canonical model and
    // writes to its own instance delta. HIR consumes those deltas before
    // returning and retains the synthesized syntax it uses.
    std::unique_ptr<SemanticModel> stageBaseSnapshot;
    std::map<SymbolId, SymbolId> usedInstanceSymbols;
    // A closure records all nested work for later replay. A previous
    // lowering on this worker may have checked the same class assertions,
    // but its result carries no charge for this closure. Check each concrete
    // class once within this lowering, independent of worker reuse.
    if (stagedWorker.impl)
      stagedWorker.impl->requestSession.classAssertionOutcomes.clear();
    StagedInstanceProvider provider(
        *this,
        [&](const StagedInstanceKeyView &request,
            const StagedInstanceProvider::InstanceRequest &analyze) {
          auto &worker = stagedWorkerFor(context.work, context.dispensable);
          const bool inPlace = canonicalModel.onlyDemandObservesReads();
          if (!inPlace && !stageBaseSnapshot) {
            stageBaseSnapshot = std::make_unique<SemanticModel>(canonicalModel);
            stageBaseSnapshot->setFunctionDemandSink(nullptr);
            stageBaseSnapshot->setCallJournal(nullptr);
            if (workMetrics)
              ++workMetrics->constexprStagedModelCopies;
          }
          const SemanticModel &base =
              inPlace ? canonicalModel : *stageBaseSnapshot;
          const InstanceAnalysisKey key = ownedStagedInstanceKey(request);
          const auto open = worker.openReanalyses();
          const bool reusableContext =
              stagedConstants->enabled &&
              context.work->stagingChain.size() == 1 && open->empty() &&
              !requestSession.layoutAssertionWork &&
              !worker.requestSession.layoutAssertionWork;
          const auto rangeFree = [&](const SemanticModel &model) {
            const SymbolId floor = model.database().instanceIdentityFloor();
            const SymbolId ceiling = model.database().symbolIdentityCeiling();
            if (ceiling <= floor)
              return true;
            if (floor < canonicalModel.database().symbolIdentityCeiling())
              return false;
            const SymbolId first = floor + 1;
            const auto following = usedInstanceSymbols.lower_bound(first);
            return (following == usedInstanceSymbols.end() ||
                    following->first > ceiling) &&
                   (following == usedInstanceSymbols.begin() ||
                    std::prev(following)->second < first);
          };
          const auto markRange = [&](const SemanticModel &model) {
            const SymbolId floor = model.database().instanceIdentityFloor();
            const SymbolId ceiling = model.database().symbolIdentityCeiling();
            if (ceiling > floor)
              usedInstanceSymbols.emplace(floor + 1, ceiling);
            worker.instanceSymbolCeiling =
                std::max(worker.instanceSymbolCeiling, ceiling);
          };
          const auto reuse = [&]() -> std::optional<SemanticInstanceAnalysis> {
            if (!reusableContext ||
                worker.requestSession.assertionsOwnedUpChain ||
                !worker.requestSession.classAssertionOutcomes.empty() ||
                !stagedWorker.instanceMemo)
              return std::nullopt;
            auto *cached = stagedWorker.instanceMemo->find(key);
            if (!cached || !cached->model.instanceReuseJournalMatches(base) ||
                !rangeFree(cached->model))
              return std::nullopt;
            SemanticInstanceAnalysis reused{.model = cached->model,
                                            .diagnostics = {}};
            reused.model.rebaseReusedInstance(base);
            reused.model.silenceBaseDemand();
            if (!reused.model.verifySourceDebug().empty())
              return std::nullopt;
            markRange(reused.model);
            return reused;
          };
          if (inPlace) {
            const StagedModelReading reading(&canonicalModel, nullptr);
            if (auto cached = reuse())
              return std::move(*cached);
          } else if (auto cached = reuse()) {
            return std::move(*cached);
          }
          // Neither the worker nor HIR, which keeps reading the delta after
          // this callback returns, may mark the enclosing analysis or the
          // proof's record of what the closure consulted. A demand sink is
          // paused for the worker and passed over by its delta; the
          // canonical model does not change before HIR has consumed the
          // delta. A model with a base or a reuse journal has marks this does
          // not cover, so it gives the delta a private copy.
          const std::size_t stepsBefore = context.work->steps;
          const std::size_t stagingBefore = constexprAvailabilityObservations();
          const std::uint64_t needsBefore = bodyNeedSerial();
          const std::size_t diagnosticsBefore = diagnostics.size();
          const bool assertionsBefore =
              worker.requestSession.classAssertionOutcomes.empty();
          worker.journalNextInstance = reusableContext;
          SemanticInstanceAnalysis result;
          if (inPlace) {
            const StagedModelReading reading(&canonicalModel, nullptr);
            const StagedBaseScope scope(worker, canonicalModel);
            result = analyze(worker);
            result.model.silenceBaseDemand();
          } else {
            const StagedBaseScope scope(worker, *stageBaseSnapshot);
            result = analyze(worker);
          }
          worker.journalNextInstance = false;
          markRange(result.model);
          const bool quiet =
              reusableContext && result.diagnostics.empty() &&
              !worker.lastInstanceAllocatedIdentities &&
              context.work->steps == stepsBefore &&
              constexprAvailabilityObservations() == stagingBefore &&
              bodyNeedSerial() == needsBefore &&
              diagnostics.size() == diagnosticsBefore && assertionsBefore &&
              worker.requestSession.classAssertionOutcomes.empty();
          if (quiet) {
            SemanticModel saved = result.model;
            if (saved.freezeInstanceReuseJournal()) {
              saved.rebase(nullptr);
              stagedWorker.instanceMemo->remember(key, std::move(saved));
            }
          }
          result.model.endInstanceReuseJournal();
          return result;
        },
        [&](const StagedInstanceKeyView &request,
            SemanticInstanceAnalysis &analysis) {
          const auto &state = requestSession.programConcreteEffects;
          if (!analysis.valid() || !state || state->invalidInstances.empty())
            return;
          // The isolated staged worker deliberately does not share mutable
          // effect graphs. Validate its result against the current outer
          // authority, which may already have closed failed concrete queries.
          preserveInvalidProgramEffectDiagnostics(
              {.kind = request.kind,
               .declaration = request.declaration,
               .classTypes = std::vector<SemanticType>(
                   request.ownerTypes.begin(), request.ownerTypes.end()),
               .classValues = std::vector<CompileTimeValue>(
                   request.ownerValues.begin(), request.ownerValues.end()),
               .types = std::vector<SemanticType>(request.types.begin(),
                                                  request.types.end()),
               .values = std::vector<CompileTimeValue>(request.values.begin(),
                                                       request.values.end())},
              analysis);
        });
    provider.needPrimaryBody = [this](const FunctionDecl &body) {
      noteBodyNeed(&body);
    };
    HirLowerer lowerer(
        target, HirLoweringScope{.constantSignatures =
                                     nativeConstants() && !context.procedural});
    auto hir = [&] {
      const PhaseTimeScope lowerScope("constexpr-staged-hir");
      const StagedModelReading reading(lendingModel, lentEntry);
      provider.reading = &reading;
      auto lowered =
          construction
              ? lowerer.lowerConstantConstructor(
                    stagingModel, provider, *construction, completed,
                    constructors, storageDependencies)
              : lowerer.lowerConstantFunction(
                    stagingModel, provider, info->id, completed, substitution,
                    constructors, expressionRoot, storageDependencies,
                    context.procedural ? sourceGraph : nullptr);
      provider.reading = nullptr;
      return lowered;
    }();
    // The closure lowers a callee whose constexpr body is still pending as a
    // declaration only (it is outside `completed`). When the closure cannot
    // be lowered or verified, such a callee may be the cause, and evaluation
    // would have executed it: each one is a need of the enclosing attempt,
    // which repeats once the body is complete. A closure that lowers is
    // executed instead, and an executed pending callee is a need there
    // (RuntimeOnlyCall below).
    const auto needPendingCallees = [&] {
      const StagedModelReading reading(lendingModel, lentEntry);
      for (const HirFunctionInstance &instance :
           hir.program.functionInstances())
        if (const FunctionInfo *callee =
                stagingModel.findFunction(instance.declaration))
          if (const FunctionDecl *body = callee->bodyDeclaration();
              body != nullptr &&
              (body->isConstexpr() || body->isProceduralMacro()))
            noteBodyNeed(body);
    };
    std::shared_ptr<ConstantRuns> runs;
    if (stagedConstants->uses && !context.procedural) {
      runs = std::make_shared<ConstantRuns>();
      for (const auto &instance : hir.program.functionInstances())
        if (instance.source && instance.source->isConstexpr() &&
            (!expressionEntry || instance.source != &*expressionEntry))
          runs->functions.push_back(instance.source);
      const auto lines = [&](const HirBody &body) {
        for (const auto &value : body.values)
          if (value.declarationQuery && value.declarationQuery->line)
            runs->lines.push_back(*value.declarationQuery->line);
      };
      for (const auto &instance : hir.program.functionInstances())
        lines(instance.body);
      for (const auto &instance : hir.program.constructorInstances())
        lines(instance.body);
      for (const auto &instance : hir.program.destructorInstances())
        lines(instance.body);
      noteConstantUses(*runs, callSite);
    }
    if (!hir.valid()) {
      needPendingCallees();
      if (hasErrorDiagnostics(hir.diagnostics)) {
        diagnostics.insert(diagnostics.end(), hir.diagnostics.begin(),
                           hir.diagnostics.end());
        return constexprFailure(
            callSite, ConstantEvaluationFailure::UnsupportedExpression,
            "The concrete constexpr instance failed semantic analysis.");
      }
      if (hir.constantRejection)
        context.stagingRejection =
            constexprFailure(hir.constantRejection->location,
                             ConstantEvaluationFailure::UnsupportedExpression,
                             std::move(hir.constantRejection->reason));
      // The source interpreter reached this limit. No source runs before the
      // lifetime check has accepted it, so its message is given here.
      if (nativeConstants() && hir.endlessDefault) {
        recordLimitExhaustion(context, &CompileLimits::constexprDepth);
        context.stagingRejection = constexprFailure(
            *hir.endlessDefault, ConstantEvaluationFailure::ResourceLimit,
            // As describeLimitExhaustion says it.
            "The constexpr call depth exceeded the request's limit of " +
                std::to_string(compileLimits.constexprDepth) +
                " nested calls.");
      }
      return std::nullopt;
    }
    if (stagedConstants->instances) {
      // Whether the constant is in a body whose own parameters are still open.
      stagedConstants->instances->note(
          hir.program, expressionEntry ? &*expressionEntry : nullptr,
          openConstantInputs({}));
    }
    // A procedural closure can reach deferred definitions of a library
    // through concrete instances. Resolve this frontier together before
    // lowering an incomplete program. The owning attempt restores its charges
    // and rebuilds HIR with the normal body checks. Sharing workers pass
    // needs up to that owner, never completing an unavailable body.
    if (const auto &bodies = requestSession.bodyContext;
        !pendingMacroDefinitions.empty() && bodies) {
      bool requested = false;
      for (const auto &instance : hir.program.functionInstances()) {
        auto found = pendingMacroDefinitions.find(instance.declaration);
        if (found == pendingMacroDefinitions.end() ||
            !bodies->canReschedule(found->second))
          continue;
        noteBodyNeed(found->second);
        requested = true;
      }
      if (requested)
        return std::nullopt;
    }
    appendStagedWarnings(hir.diagnostics);
    if (inheritedLayout || hir.program.requiresNativeObjectLayout())
      semanticModel.requireNativeObjectLayout();
    const auto *entry = sourceGraph->findUnit(sourceGraph->entryUnit());
    if (entry == nullptr) {
      return std::nullopt;
    }
    auto metadata = [&] {
      const PhaseTimeScope metadataScope("constexpr-staged-failure-metadata");
      auto &session = stagedConstants->failureSources;
      if (!session || !stagedConstants->enabled ||
          !session->matches(*sourceGraph, *sources, entry->path)) {
        session = std::make_shared<FailureMetadataBuilder::Session>(
            *sourceGraph, *sources, entry->path);
        if (workMetrics)
          ++workMetrics->constexprSourceTableBuilds;
      }
      return session->build(hir.program);
    }();
    if (!metadata.valid()) {
      needPendingCallees();
      return std::nullopt;
    }
    std::vector<MirLoweringError> mirErrors;
    MirBodyAddress root;
    if (construction) {
      for (const auto &candidate : hir.program.constructorInstances()) {
        const auto *owner =
            candidate.owner &&
                    candidate.owner <= hir.program.classInstances().size()
                ? &hir.program.classInstances()[candidate.owner - 1]
                : nullptr;
        // Structural defaults retain a source declaration in semantic
        // selection, but HIR gives the generated field schedule its canonical
        // zero identity.
        const bool selected =
            construction->generatedDefault
                ? candidate.generatedDefault
                : candidate.declaration == construction->constructor;
        if (selected && owner && owner->type == construction->constructedType &&
            candidate.typeArguments == construction->typeArguments &&
            candidate.valueArguments == construction->valueArguments) {
          root = {MirBodyKind::Constructor, candidate.id};
          break;
        }
      }
    } else {
      for (const auto &candidate : hir.program.functionInstances()) {
        if (candidate.declaration == info->id) {
          root = {MirBodyKind::Function, candidate.id};
          break;
        }
      }
    }
    // Ordinary constexpr keeps only diagnostic locations from its HIR.
    auto lowered =
        context.procedural
            ? std::make_shared<StagedConstantResults::Closure>()
            : std::make_shared<StagedConstantResults::Closure>(hir.program);
    lowered->runs = std::move(runs);
    // Declared outside of `prepare`, for what it says about a refusal.
    std::vector<Diagnostic> regionErrors;
    bool resultEscapes = false;
    const auto prepare = [&](mir_detail::VerificationSession *reuse = nullptr,
                             MirVerificationCache *cache = nullptr,
                             bool retry = false) {
      const StagedModelReading reading(lendingModel, lentEntry);
      std::optional<StagedRegionSchemes> schemes;
      std::unique_ptr<StagedRegionCheck> regions;
      if (nativeConstants()) {
        schemes.emplace(*this, stagingModel, expressionRoot ? info : nullptr);
        regions.reset(new StagedRegionCheck(*schemes, *sources,
                                            entry->path.string(),
                                            expressionRoot ? info->id : 0));
      }
      const llvm::scope_exit keepErrors([&] {
        if (regions) {
          regionErrors = regions->errors();
          resultEscapes = regions->resultEscapes();
        }
      });
      const StagedMirInput input{hir.program,  metadata.metadata,
                                 *sourceGraph, stagingModel,
                                 mirErrors,    reuse,
                                 cache,        retry,
                                 regions.get()};
      if (!context.procedural) {
        lowered->staged = StagedMirProgram::prepareConstant(input);
        return lowered->staged != nullptr;
      }
      lowered->macro = VerifiedMacroUnit::extract(
          input, root.owner, context.procedural->types,
          [this, &reading](const SemanticType &type) {
            const StagedModelReading::Suspended own(&reading);
            const auto layout = evaluateLayout(type);
            VerifiedMacroUnit::Layout fact{.type = type};
            if (layout) {
              fact.object = ObjectLayout{.size = layout.sizeBytes,
                                         .alignment = layout.abiAlignmentBytes};
              fact.native = layout.nativeRepresentation;
            }
            return fact;
          },
          context.procedural->programReference,
          context.restoredProceduralProgram);
      return lowered->macro != nullptr;
    };
    const bool prepared = [&] {
      const PhaseTimeScope mirScope("constexpr-staged-mir-lower");
      if (!reuseConstantEvaluations)
        return prepare();
      MirVerificationCache facts;
      std::optional<FrontendWorkMetrics> measured;
      if (workMetrics)
        measured.emplace();
      // A staged body may use the same exact, authenticated structural and
      // loan receipts as an executable body. The whole-program checks run.
      const bool projectMacro =
          context.procedural && stagedConstants->proceduralVerificationCache;
      const auto *store =
          stagedConstants->proceduralVerificationCache
              ? stagedConstants->proceduralVerificationCache->stagedMacroStore()
              : nullptr;
      const auto *definition = function && *function ? &(*function)->name()
                               : construction && construction->declaration
                                   ? &construction->declaration->name()
                                   : nullptr;
      const bool packageConstant =
          !context.procedural && store &&
          (store->containsPackageSource(callSite.source.text()) ||
           (definition &&
            store->containsPackageSource(definition->source.text())));
      // A package reference owns its program. Rechecking in the absence
      // of a producer proof still runs the full verifier, privately, so
      // this analysis cannot publish a second, caller-numbered program.
      const bool stored = (projectMacro || packageConstant) &&
                          !closureResident && packageReference.empty();
      mir_detail::VerificationSession reuse(
          stored ? stagedConstants->proceduralVerificationCache.get() : &facts,
          measured ? &*measured : nullptr, projectMacro);
      // The macro still executes once on its owning thread. Only independent
      // MIR bodies share the project's existing worker budget.
      if (projectMacro)
        reuse.bodyJobs = stagedConstants->proceduralBodyJobs;
      if (stored) {
        reuse.effects = effects.get();
        reuse.proveAgain = provesAgain;
      } else if (closureResident && effects)
        effects->complete = false;
      // A known unlowerable closure can wait for its current body needs.
      // Only this macro path retries without interpreting MIR diagnostics.
      const auto &bodyContext = requestSession.bodyContext;
      const bool canRetryPending =
          projectMacro && !expressionRoot && bodyContext &&
          !pendingMacroDefinitions.empty() &&
          std::ranges::any_of(
              hir.program.functionInstances(), [&](const auto &instance) {
                const auto pending =
                    pendingMacroDefinitions.find(instance.declaration);
                return pending != pendingMacroDefinitions.end() &&
                       bodyContext->pending(pending->second);
              });
      const bool result = prepare(
          &reuse,
          stored ? stagedConstants->proceduralVerificationCache.get() : nullptr,
          canRetryPending);
      if (result && !context.procedural && effects)
        for (auto &program : effects->programs)
          program.depth = std::max(program.depth, depth);
      if (measured) {
        workMetrics->stagedMirVerificationWorkers =
            std::max(workMetrics->stagedMirVerificationWorkers,
                     measured->mirVerificationWorkers);
        workMetrics->stagedMirBodyReuses += measured->mirRoundBodyReuses;
        workMetrics->stagedMirBodyLowerings += measured->mirRoundBodyLowerings;
      }
      return result;
    }();
    if (!prepared) {
      needPendingCallees();
      const auto escapes = [&] {
        return constexprFailure(
            callSite, ConstantEvaluationFailure::NonConstantReference,
            "A published constexpr borrow must refer to immutable constexpr "
            "program storage.");
      };
      context.lifetimeRefused = resultEscapes || !regionErrors.empty();
      if (resultEscapes)
        return escapes();
      if (!regionErrors.empty()) {
        context.lifetimeErrors = regionErrors;
        diagnostics.insert(diagnostics.end(), regionErrors.begin(),
                           regionErrors.end());
        return constexprFailure(
            callSite, ConstantEvaluationFailure::UnsupportedExpression,
            "The lifetime check refused code that this constant runs.");
      }
      if (expressionRoot &&
          std::any_of(
              mirErrors.begin(), mirErrors.end(), [&](const auto &error) {
                const auto *instance =
                    error.body.kind == MirBodyKind::Function
                        ? hir.program.findFunctionInstance(error.body.owner)
                        : nullptr;
                return instance && instance->declaration == info->id &&
                       error.borrow.kind == MirBorrowRejectionKind::Escape;
              }))
        return escapes();
      if (nativeConstants() && !mirErrors.empty()) {
        Token at = callSite;
        if (const auto &where = mirErrors.front().source) {
          Token there = callSite;
          there.source = where->source;
          there.position = where->start;
          there.sourceLength = where->end - where->start;
          there.line = where->line;
          if (!isCompilerTrustedRequester(there))
            at = std::move(there);
        }
        context.stagingRejection = constexprFailure(
            at, ConstantEvaluationFailure::UnsupportedExpression,
            "The code that this constant runs has no verified MIR: " +
                mirErrors.front().message);
        context.stagingRejection->trace.calls.push_back(tokenSpan(callSite));
      }
      return std::nullopt;
    }
    prepareWork.prepared();
    if (lowered->macro && onMacroUnit)
      onMacroUnit(lowered->macro);
    lowered->root = root;
    lowered->requiresMir =
        context.procedural || stagedClosureRequiresMir(lowered->program());
    lowered->steps = context.work->steps - stepsBefore;
    lowered->depth = depth;
    lowered->ceilings = ceilings();
    // The key counts these as available (keyCompleted); HIR did not.
    for (const HirFunctionInstance &instance : hir.program.functionInstances())
      if (std::ranges::find(keyCompleted, instance.declaration) !=
              keyCompleted.end() &&
          std::ranges::find(completed, instance.declaration) == completed.end())
        lowered->pendingCallees.push_back(instance.declaration);
    std::ranges::sort(lowered->pendingCallees);
    const auto duplicates = std::ranges::unique(lowered->pendingCallees);
    lowered->pendingCallees.erase(duplicates.begin(), duplicates.end());
    lowered->warnings = hir.diagnostics;
    lowered->nativeObjectLayout =
        restoredClosure ? restoredClosure->native
                        : hir.program.requiresNativeObjectLayout();
    lowered->effects = effects;
    // Like a result, a closure lowered while a layout query exhausted its
    // work is not a completed lowering.
    if (closureKey && (!requestSession.layoutAssertionWork ||
                       !requestSession.layoutAssertionWork->failure)) {
      if (!proofKey.empty() && lowered->macro && bodyNeedSerial() == needs &&
          hir.program.packageEntries().empty() &&
          (!effects || effects->complete)) {
        const auto consulted =
            demands ? demands->consulted() : std::vector<FunctionId>{};
        const FunctionDemandScope pause(stagingModel, nullptr);
        auto facts = producerValidation(stagingModel, hir.program,
                                        lowered->macro->program(), consulted,
                                        completed, constructors);
        if (facts) {
          // Only preparation is skipped. Execution below always receives
          // the actual remaining depth of the current invocation.
          facts->depth = lowered->ceilings.calls;
          facts->nesting = lowered->ceilings.stages;
          if (auto syntax = producerSyntax(*sourceGraph, stagingModel,
                                           lowered->macro->syntaxTypes()))
            facts->syntax = std::move(*syntax);
          else
            facts.reset();
        }
        if (captureInputs && facts) {
          if (auto reads = captureInputs->observations())
            facts->preparation = std::move(*reads);
          else
            facts.reset();
        }
        if (facts) {
          auto producer = std::make_shared<Closure::Producer>();
          producer->key = producerKey;
          producer->record.dependencies = producerKey.dependencies;
          facts->declarations =
              producerDeclarations(semanticModel, *lowered->macro);
          facts->declarationsRead = std::move(declarationInputs);
          producer->record.evidence = std::move(*facts);
          producer->record.positions = std::move(positions);
          producer->editorOnly =
              !proofHost || proofHost->saves() == Reach::None;
          producer->commandSource = command &&
                                    verificationCache->sourcePackage &&
                                    sourceEvidence == producerKey.dependencies;
          if (producerKey && effects && !speculative &&
              (editor || producer->commandSource || !producer->editorOnly))
            producer->record.program =
                Codec::seal({lowered->macro, lowered->steps,
                             lowered->nativeObjectLayout, lowered->warnings,
                             lowered->pendingCallees, *effects, consulted});
          throwIfCancelled();
          lowered->producer = std::move(producer);
        } else {
          refused("unbound");
        }
      }
      lowered->key = *closureKey;
      lowered->measureRetention(std::chrono::steady_clock::now() -
                                preparationStart);
      if (lowered->producer) {
        retain(lowered);
        leavesClosure = true;
      } else if (auto held = stagedConstants->reserveClosure(lowered)) {
        writeBodyDependentCache(
            [stagedConstants, held] { stagedConstants->recordClosure(*held); });
        leavesClosure = true;
      }
    }
    closure = std::move(lowered);
  }
  // Now that its own preparation is over, tell the producer being staged
  // around it, if any, that the closure stays resident.
  if (leavesClosure)
    stagedConstants->noteResident(closureIdentity, closure->depth,
                                  closure->pendingCallees,
                                  closure->nativeObjectLayout);
  // Here the closure is new, or an earlier evaluation of this request made it
  // under the same check.
  context.stagedProgramAccepted = true;
  const MirProgram &mirProgram = closure->program();
  const MirBodyAddress root = closure->root;
  MirConstantLimits limits{
      .steps = compileLimits.constexprSteps -
               std::min(context.work->steps, compileLimits.constexprSteps),
      .callDepth =
          compileLimits.constexprDepth - context.work->stagingDepth + 1};
  // Layout queries and raw-region typing use the frontend's checked target
  // layout, the same facts a sizeof/alignof query observes.
  bool nativeObjectLayout = closure->nativeObjectLayout;
  if (!packageReference.empty())
    context.procedural->programReference = packageReference;
  auto invocation =
      context.procedural && !context.procedural->programReference.empty()
          ? mir_detail::StagedProgramCodec::invocation(
                context.procedural->programReference)
          : std::nullopt;
  const auto stageEnd = std::chrono::steady_clock::now();
  auto result = [&] {
    const PhaseTimeScope evaluateScope("constexpr-staged-evaluate");
    StagedWorkScope executeWork(context.procedural != nullptr,
                                StagedWorkPhase::Execute);
    if (context.procedural) {
      auto &request = *context.procedural;
      const auto executor = proceduralExecutor();
      const bool trace = std::getenv("GTI_TRACE_MACRO_UNITS");
      std::uint64_t requestId = 0;
      if (trace) {
        // Begin the record on the caller side, before native admission
        // so a refusal, worker loss, or silent bypass leaves evidence.
        std::random_device random;
        requestId = (std::uint64_t(random()) << 32) | random();
        if (!requestId)
          requestId = 1;
        auto &unit = *closure->macro;
        if (executor)
          std::fprintf(
              stderr, "macro-proof request=%llu state=%s staged=%u steps=%zu\n",
              static_cast<unsigned long long>(requestId), proofState,
              unsigned(std::string_view(proofState) != "hit" &&
                       std::string_view(proofState) != "memory"),
              closure->steps);
        auto name = unit.functionName(unit.entry());
        std::fprintf(stderr,
                     "macro-request request=%llu producer=%s name=%.*s "
                     "engine=%s depth=%zu steps=%zu\n",
                     static_cast<unsigned long long>(requestId),
                     unit.producerIdentity().c_str(), int(name.size()),
                     name.data(), proceduralEngine(),
                     size_t(macroExpansionDepth), limits.steps);
      }
      request.traceRequest = requestId;
      const auto executeStart = std::chrono::steady_clock::now();
      bool replayed = false;
      auto execution =
          executor
              ? executor(closure->macro, request, limits.steps,
                         limits.callDepth, requestId,
                         reuseConstantEvaluations ? &replayed : nullptr)
              : closure->macro->evaluate(request, limits.steps,
                                         limits.callDepth, nativeObjectLayout);
      // This execution belongs to any enclosing producer's preparation,
      // never to this producer's proof. A hit must fit the same calls.
      headroom.calls = std::min(headroom.calls, execution.callHeadroom);
      const auto executeEnd = std::chrono::steady_clock::now();
      if (const auto &producer = closure->producer;
          producer && (proofHost || command) && !speculative &&
          !producer->record.program.empty()) {
        // New execution inputs extend the evidence, not the verified code.
        // The body transaction owns both the observation and the write.
        auto reads = request.inputs ? request.inputs->observations
                                    : std::vector<MacroObservation>{};
        const auto reach = producer->editorOnly || !proofHost
                               ? Reach::None
                               : proofHost->saves();
        const bool transfer =
            command && producer->commandSource && !producer->handedOff;
        if (transfer || ((reach != Reach::None || editor) &&
                         (!producer->published || !reads.empty()))) {
          const auto caller = request.inputs && request.inputs->caller
                                  ? request.inputs->caller->identity
                                  : std::string{};
          writeBodyDependentCache([producer, proofHost, editor, command, reach,
                                   caller, reads = std::move(reads)] {
            auto &record = producer->record;
            bool changed = false;
            if (!reads.empty()) {
              if (caller.empty())
                return;
              auto scope =
                  std::ranges::find(record.execution, caller,
                                    &mir_detail::ProducerExecution::caller);
              if (scope == record.execution.end()) {
                record.execution.push_back({caller, {}});
                scope = std::prev(record.execution.end());
              }
              auto &all = scope->observations;
              for (auto &read : reads) {
                if (std::ranges::find(all, read) != all.end())
                  continue;
                if (all.size() == MacroInputAccess::observationLimit)
                  return;
                all.push_back(std::move(read));
                changed = true;
              }
            }
            const bool share =
                command && producer->commandSource && !producer->handedOff;
            const bool persist = (!producer->published || changed) &&
                                 (editor || reach != Reach::None);
            if (!share && !persist)
              return;
            const auto bytes = Codec::encodeRecord(producer->key, record);
            if (share && !bytes.empty()) {
              command->write(producer->key.identity + record.dependencies,
                             bytes);
              producer->handedOff = true;
            }
            if (!persist)
              return;
            if (std::getenv("GTI_TRACE_MACRO_PROOFS"))
              std::fprintf(stderr,
                           "macro-proof-seal locator=%zx inputs=%zx reads=%zu "
                           "editor=%u reach=%u size=%zu\n",
                           std::hash<std::string>{}(producer->key.identity),
                           std::hash<std::string>{}(record.dependencies),
                           record.execution.size(), unsigned(bool(editor)),
                           unsigned(reach), bytes.size());
            if (!bytes.empty()) {
              const auto &id = producer->key.identity;
              if (editor)
                editor->write(id, bytes);
              if (reach != Reach::None)
                proofHost->write(
                    id, reach == Reach::Shared ? record.dependencies : id,
                    bytes, reach);
              producer->published = true;
            }
          });
        }
      }
      if (replayed)
        executeWork.replayed();
      if (workMetrics && executor) {
        if (replayed)
          ++workMetrics->proceduralExpansionReuses;
        else
          ++workMetrics->proceduralExecutions;
      }
      const auto micros = [](auto from, auto to) {
        return static_cast<unsigned long long>(
            std::chrono::duration_cast<std::chrono::microseconds>(to - from)
                .count());
      };
      nativeObjectLayout |= execution.nativeObjectLayout;
      const bool hostUnavailable = !execution.hostUnavailable.empty();
      context.nativeFailure = execution.unsupportedProgram
                                  ? NativeMacroFailure::Unsupported
                              : hostUnavailable || execution.hostFailed
                                  ? NativeMacroFailure::Unavailable
                                  : NativeMacroFailure::None;
      context.refusalExplained =
          execution.unsupportedProgram &&
          (closure->producer
               ? errorReportedIn(closure->producer->facts().declarations,
                                 diagnostics)
               : errorReportedIn(
                     producerDeclarations(semanticModel, *closure->macro),
                     diagnostics));
      if (hostUnavailable && std::getenv("GTI_TRACE_MACRO_UNITS"))
        std::fprintf(stderr, "macro-host-unavailable engine=aot reason=%s\n",
                     execution.hostUnavailable.c_str());
      else if (std::getenv("GTI_TRACE_MACRO_UNITS"))
        std::fprintf(stderr,
                     "macro-execution engine=%s steps=%zu failure=%u "
                     "function=%u block=%u instruction=%u\n",
                     proceduralEngine(), execution.execution.steps,
                     static_cast<unsigned>(execution.execution.failure),
                     static_cast<unsigned>(execution.execution.function),
                     static_cast<unsigned>(execution.execution.block),
                     static_cast<unsigned>(execution.execution.instruction));
      if (trace)
        std::fprintf(stderr,
                     "macro-outcome request=%llu producer=%s steps=%zu "
                     "failure=%u sealed=%u stage_us=%llu execute_us=%llu\n",
                     static_cast<unsigned long long>(requestId),
                     closure->macro->producerIdentity().c_str(),
                     execution.execution.steps,
                     static_cast<unsigned>(execution.execution.failure),
                     unsigned(execution.expression.has_value()),
                     micros(stageStart, stageEnd),
                     micros(executeStart, executeEnd));
      if (nativeObjectLayout)
        semanticModel.requireNativeObjectLayout();
      context.procedural->programReference.clear();
      if (invocation && execution.expression && execution.execution &&
          !execution.diagnostic && closure->warnings.empty() &&
          !enclosingDepth && !context.callDepth && !expressionRoot &&
          storageDependencies.empty() && !requestSession.layoutAssertionWork) {
        invocation->root = root.owner;
        context.procedural->programReference =
            mir_detail::StagedProgramCodec::reference(*invocation);
      }
      context.proceduralNativeLayout = nativeObjectLayout;
      context.proceduralResult = std::move(execution.expression);
      context.proceduralDiagnostic = std::move(execution.diagnostic);
      return std::move(execution.execution);
    }
    limits.objectLayout =
        [this, &nativeObjectLayout](
            const SemanticType &type) -> std::optional<ObjectLayout> {
      const LayoutEvaluation layout = evaluateLayout(type);
      if (!layout)
        return std::nullopt;
      if (layout.nativeRepresentation) {
        nativeObjectLayout = true;
        semanticModel.requireNativeObjectLayout();
      }
      return ObjectLayout{.size = layout.sizeBytes,
                          .alignment = layout.abiAlignmentBytes};
    };
    return closure->staged->evaluate(root, arguments, limits,
                                     construction ? std::nullopt : receiver,
                                     &headroom.calls);
  }();
  context.work->steps += result.steps;
  if (result.failure == ConstantEvaluationFailure::ResourceLimit &&
      result.exhaustedLimit != nullptr) {
    // Name the innermost executing body, as the compatibility interpreter
    // does, for the request's resource-limit diagnostic.
    std::string executing;
    if (result.body.kind == MirBodyKind::Function) {
      const StagedModelReading reading(lendingModel, lentEntry);
      if (closure->macro)
        executing = closure->macro->functionName(result.body.owner);
      else if (const auto *instance =
                   mirProgram.findFunctionInstance(result.body.owner))
        if (const auto *callee =
                stagingModel.findFunction(instance->declaration))
          executing = callee->qualifiedName;
    } else if (result.body.kind == MirBodyKind::Constructor) {
      const auto *instance =
          mirProgram.findConstructorInstance(result.body.owner);
      if (instance != nullptr && instance->owner != 0 &&
          instance->owner <= mirProgram.classInstances().size())
        executing =
            typeSpelling(mirProgram.classInstances()[instance->owner - 1].type);
    }
    recordLimitExhaustion(context, result.exhaustedLimit, executing);
  }
  const bool requiresMir =
      expressionRoot || context.requireMir || closure->requiresMir;
  // The old checker refused such a result before anything ran.
  if (nativeConstants() && expressionRoot && result.detail.empty() &&
      result.failure == ConstantEvaluationFailure::UnsupportedExpression &&
      result.outsideStorage && containsBorrowedState(info->returnType))
    result.failure = ConstantEvaluationFailure::NonConstantReference;
  if (nativeConstants() && expressionRoot && result.detail.empty() &&
      result.failure == ConstantEvaluationFailure::NonConstantReference &&
      containsBorrowedState(info->returnType))
    result.detail = "A published constexpr borrow must refer to immutable "
                    "constexpr program storage.";
  // Until the ordinary MIR profile covers aggregates/references and every
  // existing statement, retain the legacy driver's admitted subset. Work
  // already executed still consumes the shared budget; arithmetic and resource
  // failures are authoritative and must never be retried in the AST driver.
  if (context.nativeFailure == NativeMacroFailure::None &&
      (result.failure == ConstantEvaluationFailure::UnsupportedExpression ||
       result.failure == ConstantEvaluationFailure::UnsupportedType)) {
    if (!requiresMir)
      return std::nullopt;
    // The compatibility walker does not own reference or receiver mutation.
    // Retrying a value-copy interpretation could silently lose a caller write.
    result.detail =
        "This constexpr call requires the verified MIR execution profile. " +
        result.detail;
  }
  if (workMetrics != nullptr) {
    ++workMetrics->constexprMirExecutions;
  }
  // A speculative predicate can consume a nested assertion diagnostic, but
  // an exhausted layout query still has no reusable completed result.
  const bool recordable = reuseKey && !context.procedural &&
                          (!requestSession.layoutAssertionWork ||
                           !requestSession.layoutAssertionWork->failure);
  if (result.voidResult) {
    if (!context.allowVoidCompletion)
      return constexprFailure(callSite,
                              ConstantEvaluationFailure::UnsupportedType,
                              "A void constexpr call does not produce a "
                              "constant value.");
    if (recordable)
      writeBodyDependentCache(
          [stagedConstants, recorded = StagedConstantResults::Result{
                                .key = *reuseKey,
                                .voidCompletion = true,
                                .steps = context.work->steps - stepsBefore,
                                .depth = depth,
                                .ceilings = ceilings(),
                                .warnings = closure->warnings,
                                .nativeObjectLayout = nativeObjectLayout,
                                .effects = closure->effects,
                                .runs = closure->runs}]() mutable {
            stagedConstants->record(std::move(recorded));
          });
    if (recordable)
      stagedConstants->noteResident(resultIdentity, depth);
    return ConstexprEvaluation{.voidCompletion = true, .location = callSite};
  }
  const auto sourceLocation =
      [&](MirBodyAddress address, MirBlockId blockId,
          MirInstructionId instructionId) -> std::optional<Token> {
    if (closure->macro) {
      if (const auto *site =
              closure->macro->location(address, blockId, instructionId)) {
        auto token = *site;
        if (closure->producer &&
            !closure->producer->locations.move(token.source.text(),
                                               token.position, &token.line))
          throw std::logic_error("Unvalidated procedural source origin");
        return token;
      }
      return std::nullopt;
    }
    const auto *mirBody = findMirBody(mirProgram, address);
    const auto *locations = closure->locations(address);
    if (mirBody != nullptr && locations != nullptr) {
      if (const auto *block = mirBody->findBlock(blockId)) {
        const auto located = [&](HirValueId id) -> std::optional<Token> {
          const auto value = std::ranges::find(
              locations->values, id,
              &StagedConstantResults::Closure::Locations::Value::id);
          if (value != locations->values.end() && value->source != nullptr)
            return expressionToken(*value->source);
          return std::nullopt;
        };
        const auto statementLocated =
            [&](HirStatementId id) -> std::optional<Token> {
          const auto statement = std::ranges::find(
              locations->statements, id,
              &StagedConstantResults::Closure::Locations::Statement::id);
          if (statement == locations->statements.end())
            return std::nullopt;
          if (statement->condition)
            if (auto token = located(*statement->condition))
              return token;
          if (statement->value)
            return located(*statement->value);
          return std::nullopt;
        };
        // Instruction 0 is the block's terminator. A failure there, such as
        // step exhaustion on a loop's back edge, names the terminator's own
        // expression or statement, else the last located instruction of its
        // block, else the statement of the block a jump continues to (a
        // loop's condition), rather than the requesting call site.
        if (instructionId == 0) {
          if (auto token = located(block->terminator.hirValue))
            return token;
          if (auto token = statementLocated(block->terminator.hirStatement))
            return token;
          for (auto instruction = block->instructions.rbegin();
               instruction != block->instructions.rend(); ++instruction)
            if (auto token = located(instruction->hirValue))
              return token;
          if (block->terminator.kind == MirTerminatorKind::Goto)
            if (const auto *next = mirBody->findBlock(block->terminator.target))
              return statementLocated(next->terminator.hirStatement);
          return std::nullopt;
        }
        std::optional<Token> before;
        for (const auto &instruction : block->instructions) {
          auto token = located(instruction.hirValue);
          // A call that the source doesn't write, such as the question that
          // `?` asks, is where the operand before it is. The source
          // interpreter names that place as well.
          if (instruction.id == instructionId)
            return token || !nativeConstants() ||
                           result.failure !=
                               ConstantEvaluationFailure::RuntimeOnlyCall
                       ? token
                       : before;
          if (token)
            before = std::move(token);
        }
      }
    }
    return std::nullopt;
  };
  if (result) {
    if (recordable && StagedConstantResults::reusable(*result.value)) {
      if (!dependencyKey.empty() && closure->warnings.empty()) {
        DependencyBindings bindings{stagingModel, *cache, {}};
        if (bindings.value(*result.value)) {
          auto bytes = encodeStagedConstant(
              {*result.value, std::move(bindings.identity),
               context.work->steps - stepsBefore, depth, nativeObjectLayout});
          writeBodyDependentCache(
              [cache, dependencyKey, bytes = std::move(bytes)] {
                cache->retain(dependencyKey, bytes);
              });
        }
      }
      writeBodyDependentCache(
          [stagedConstants, recorded = StagedConstantResults::Result{
                                .key = *reuseKey,
                                .value = *result.value,
                                .steps = context.work->steps - stepsBefore,
                                .depth = depth,
                                .ceilings = ceilings(),
                                .warnings = closure->warnings,
                                .nativeObjectLayout = nativeObjectLayout,
                                .effects = closure->effects,
                                .runs = closure->runs}]() mutable {
            stagedConstants->record(std::move(recorded));
          });
      stagedConstants->noteResident(resultIdentity, depth);
    }
    return ConstexprEvaluation{.value = std::move(result.value),
                               .location = callSite};
  }
  if (result.failure == ConstantEvaluationFailure::RuntimeOnlyCall) {
    const auto *callee = mirProgram.findFunctionInstance(result.runtimeCallee);
    const FunctionInfo *target = [&]() -> const FunctionInfo * {
      const StagedModelReading reading(lendingModel, lentEntry);
      if (!callee)
        return nullptr;
      const auto id = closure->producer
                          ? closure->producer->live(callee->declaration)
                          : callee->declaration;
      return stagingModel.findFunction(id);
    }();
    // A constexpr callee whose body is still pending is a need, not a
    // runtime-only call.
    if (target != nullptr && target->constexprFunction) {
      noteBodyNeed(target->bodyDeclaration());
      noteOutOfOrder(target->bodyDeclaration());
    }
    std::string called = target != nullptr ? target->qualifiedName : "";
    // A conformance has no name in the source, so only the member's is shown.
    if (const auto scope = called.find("__gti_conformance_");
        nativeConstants() && scope != std::string::npos)
      if (const auto member = called.find("::", scope);
          member != std::string::npos)
        called.erase(scope, member + 2 - scope);
    const std::string name =
        target != nullptr ? "'" + called + "'" : "The callee";
    result.detail =
        target != nullptr && target->constexprFunction
            ? "The constexpr definition of " + name +
                  " must be available before this constant-evaluated call."
            : name + " is not constexpr.";
    if (const auto *made =
            mirProgram.findConstructorInstance(result.runtimeConstructor))
      if (const auto *owner = mirProgram.findClassInstance(made->owner))
        result.detail = "The selected constructor of '" +
                        typeSpelling(owner->type) + "' is not constexpr.";
  }
  // Library internals are not the user's to fix: a failure executed inside a
  // compiler-trusted unit is reported at the evaluation site that required
  // it, with the library location kept as a note (the same policy as
  // concrete-instance diagnostics).
  const Token location =
      (result.entered
           ? sourceLocation(result.body, result.block, result.instruction)
           : std::nullopt)
          .value_or(callSite);
  auto failure =
      constexprFailure(location, result.failure, std::move(result.detail));
  failure.trace.calls.push_back(tokenSpan(callSite));
  failure.trace.omittedCalls = result.omittedCalls;
  for (auto call = result.calls.rbegin(); call != result.calls.rend(); ++call) {
    if (auto site = sourceLocation(call->body, call->block, call->instruction))
      failure.trace.calls.push_back(tokenSpan(*site));
    else
      ++failure.trace.omittedCalls;
  }
  if (!location.lexeme.empty() && isCompilerTrustedRequester(location) &&
      !isCompilerTrustedRequester(callSite)) {
    failure.libraryLocation = location;
    failure.location = callSite;
  }
  return failure;
}

} // namespace lang
