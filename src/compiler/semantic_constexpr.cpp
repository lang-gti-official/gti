#include "preparation_identity.h"
#include "semantic_analyzer_impl.h"

#include "failure_metadata_session.h"
#include "gti/hir.h"
#include "gti/mir_constant_evaluator.h"
#include "gti/mir_printer.h"
#include "gti/mir_verification_cache.h"
#include "gti/staged_dependency_cache.h"
#include "mir_staged_program_codec.h"
#include "mir_verification_session.h"
#include "staged_dependency_results.h"
#include "staged_mir_program.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace lang {
namespace {
// An ordinal in a constant (field, class or enum) must still identify the
// same declaration in this program. Bind to an immutable source location as
// well as the ordinal. Never persist interpreter objects or addresses.
struct DependencyBindings {
  const SemanticModel &model;
  const StagedDependencyCache &cache;
  std::string identity;

  bool bind(SourceUnitId unit, std::size_t offset, std::size_t id) {
    if (!cache.fixed(unit))
      return false;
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

std::string censusInstance(std::string_view kind, std::size_t id,
                           const std::vector<SemanticType> &owner,
                           const std::vector<SemanticType> &types) {
  if (!prep::enabled())
    return {};
  auto all = owner;
  all.insert(all.end(), types.begin(), types.end());
  return std::string(kind) + std::to_string(id) + "#" +
         prep::hex(prep::typesHash(all));
}

// Closures each results object evicted (trace only), so a preparation of an
// equal key tells an eviction from a closure that was never recorded.
std::mutex censusEvictionMutex;
std::set<std::pair<const void *, std::size_t>> censusEvicted;
void censusClosureEvicted(const void *results, std::size_t key) {
  if (!prep::enabled())
    return;
  std::lock_guard lock(censusEvictionMutex);
  censusEvicted.emplace(results, key);
}

// Why a staged closure is prepared (trace only): see prep::Reason.
prep::Reason censusPreparationReason(const void *results,
                                     const std::string &root,
                                     std::optional<std::size_t> key) {
  if (!prep::enabled())
    return prep::Reason::Auto;
  static std::mutex mutex;
  static std::map<std::string, std::map<const void *, std::set<std::size_t>>>
      seen;
  std::lock_guard lock(mutex);
  auto &byResults = seen[root];
  const bool elsewhere = std::ranges::any_of(
      byResults, [&](const auto &entry) { return entry.first != results; });
  auto [found, fresh] = byResults.try_emplace(results);
  if (!key) {
    return prep::Reason::Ineligible;
  }
  const bool sameKey = found->second.contains(*key);
  found->second.insert(*key);
  if (sameKey) {
    std::lock_guard evictions(censusEvictionMutex);
    return censusEvicted.contains({results, *key}) ? prep::Reason::Eviction
                                                   : prep::Reason::Retry;
  }
  if (!fresh)
    return prep::Reason::KeyChanged;
  return elsewhere ? prep::Reason::OtherAnalysis : prep::Reason::First;
}

// Read-only traits do not require a fork. Allocate the isolated analysis
// snapshot only if ordinary HIR discovery actually requests an instance.
class StagedInstanceProvider final : public SemanticInstanceProvider {
public:
  // Staging never completes a primary body mid-lowering: it records the
  // need, and the enclosing attempt completes the body and repeats.
  std::function<void(const FunctionDecl &)> needPrimaryBody;
  bool analyzeDemandedPrimaryBody(const FunctionDecl &body) override {
    if (needPrimaryBody)
      needPrimaryBody(body);
    return false;
  }
  using ValidateResult = std::function<void(const StagedInstanceKeyView &,
                                            SemanticInstanceAnalysis &)>;
  StagedInstanceProvider(const SemanticInstanceProvider &facts,
                         std::function<SemanticInstanceProvider &()> acquire,
                         ValidateResult validate)
      : facts(facts), acquire(std::move(acquire)),
        validate(std::move(validate)) {}
  std::size_t genericInstanceLimit() const override {
    return facts.genericInstanceLimit();
  }
  SemanticTypeTraits traitsFor(const SemanticType &type) const override {
    return facts.traitsFor(type);
  }
  bool requiresActiveCleanupFor(const SemanticType &type) const override {
    return facts.requiresActiveCleanupFor(type);
  }
  std::optional<EnumTypeInfo>
  enumTypeFor(const SemanticType &type) const override {
    return facts.enumTypeFor(type);
  }
  SemanticInstanceAnalysis analyzeFunctionInstance(
      FunctionId id, const std::vector<SemanticType> &ownerTypes,
      const std::vector<CompileTimeValue> &ownerValues,
      const std::vector<SemanticType> &types,
      const std::vector<CompileTimeValue> &values) override {
    const prep::Scope census("staged-instance-analysis",
                             censusInstance("fn", id, ownerTypes, types));
    auto result = acquire().analyzeFunctionInstance(id, ownerTypes, ownerValues,
                                                    types, values);
    validate({.kind = InstanceAnalysisKind::Function,
              .declaration = id,
              .ownerTypes = ownerTypes,
              .ownerValues = ownerValues,
              .types = types,
              .values = values},
             result);
    return result;
  }
  SemanticInstanceAnalysis analyzeConstructorInstance(
      ConstructorId id, const std::vector<SemanticType> &ownerTypes,
      const std::vector<CompileTimeValue> &ownerValues,
      const std::vector<SemanticType> &types,
      const std::vector<CompileTimeValue> &values) override {
    const prep::Scope census("staged-instance-analysis",
                             censusInstance("ctor", id, ownerTypes, types));
    auto result = acquire().analyzeConstructorInstance(
        id, ownerTypes, ownerValues, types, values);
    validate({.kind = InstanceAnalysisKind::Constructor,
              .declaration = id,
              .ownerTypes = ownerTypes,
              .ownerValues = ownerValues,
              .types = types,
              .values = values},
             result);
    return result;
  }
  SemanticInstanceAnalysis analyzeDestructorInstance(
      ClassId id, const std::vector<SemanticType> &types,
      const std::vector<CompileTimeValue> &values) override {
    const prep::Scope census("staged-instance-analysis",
                             censusInstance("dtor", id, types, {}));
    auto result = acquire().analyzeDestructorInstance(id, types, values);
    validate({.kind = InstanceAnalysisKind::Destructor,
              .declaration = id,
              .ownerTypes = types,
              .ownerValues = values},
             result);
    return result;
  }
  SemanticInstanceAnalysis analyzeClassFieldInitializers(
      ClassId id, const std::vector<SemanticType> &types,
      const std::vector<CompileTimeValue> &values) override {
    const prep::Scope census("staged-instance-analysis",
                             censusInstance("fields", id, types, {}));
    auto result = acquire().analyzeClassFieldInitializers(id, types, values);
    validate({.kind = InstanceAnalysisKind::ClassFieldInitializers,
              .declaration = id,
              .ownerTypes = types,
              .ownerValues = values},
             result);
    return result;
  }

private:
  const SemanticInstanceProvider &facts;
  std::function<SemanticInstanceProvider &()> acquire;
  ValidateResult validate;
};
} // namespace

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

namespace {
// Two entries of one key prove the same thing only with the same reads.
template <class Entry> bool sameReads(const Entry &left, const Entry &right) {
  return left.reads.exact == right.reads.exact &&
         left.reads.declarations == right.reads.declarations &&
         left.reads.completions == right.reads.completions &&
         (left.reads.exact || left.wholeEnvironment == right.wholeEnvironment);
}
} // namespace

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

auto SemanticVisitor::Impl::StagedConstantResults::find(
    const Key &key, const AvailabilityCheck &holds) const -> const Result * {
  if (!enabled)
    return nullptr;
  const auto bucket = results.find(hash(key));
  if (bucket == results.end())
    return nullptr;
  const auto found = std::find_if(
      bucket->second.begin(), bucket->second.end(), [&](const Result &result) {
        return same(result.key, key) &&
               holds(result.reads, result.wholeEnvironment);
      });
  return found == bucket->second.end() ? nullptr : &*found;
}

auto SemanticVisitor::Impl::StagedConstantResults::record(Result result)
    -> void {
  if (!enabled)
    return;
  auto &bucket = results[hash(result.key)];
  const auto found =
      std::find_if(bucket.begin(), bucket.end(), [&](const Result &existing) {
        return same(existing.key, result.key) && sameReads(existing, result);
      });
  if (found != bucket.end()) {
    // A deeper success proves the shallower ones too.
    found->depth = std::max(found->depth, result.depth);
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

std::size_t textBytes(const std::optional<ConstantValue> &value) {
  const auto *text = value ? std::get_if<ConstantText>(&*value) : nullptr;
  return text ? text->retainedBytes() : 0;
}

std::size_t textBytes(const std::optional<Literal> &value) {
  const auto *text = value ? std::get_if<std::string>(&*value) : nullptr;
  return text ? text->capacity() : 0;
}

std::size_t bodyBytes(const HirBody &body) {
  std::size_t bytes = tableBytes(
      body.bindings, body.fullExpressions, body.dropObligations, body.values,
      body.statements, body.roots, body.directInitializations,
      body.contextualConstructions, body.emptyReturnConstructions,
      body.immediateVoidCompletions, body.sourceAliases);
  for (const auto &value : body.values)
    bytes += tableBytes(value.operands, value.defaultArguments,
                        value.parameterTypes) +
             textBytes(value.literal) + textBytes(value.constant);
  return bytes;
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

template <typename Program> std::size_t programBytes(const Program &program) {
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
    if constexpr (requires { instance.typeArguments; })
      bytes += tableBytes(instance.typeArguments, instance.valueArguments);
  }
  for (const auto &storage : program.threadLocalStorage())
    bytes += bodyBytes(storage.initializer);
  return bytes;
}
} // namespace

struct SemanticVisitor::Impl::StagedConstantResults::Closure {
  // The result key without arguments or receiver.
  Key key;
  AvailabilityReads reads;
  std::size_t wholeEnvironment = 0;
  HirProgram hir;
  std::unique_ptr<const StagedMirProgram> staged;
  MirBodyAddress root;
  bool requiresMir = false;
  // Steps lowering consumed (nested staged constants of concrete reanalysis)
  // and the staging depth it succeeded at; a reuse is valid only where both
  // still fit, exactly like a replayed result.
  std::size_t steps = 0;
  std::size_t depth = 0;
  std::vector<Diagnostic> warnings;
  bool nativeObjectLayout = false;
  std::size_t estimatedBytes = 0;
  double preparationCostPerByte = 0;

  void measureRetention(std::chrono::steady_clock::duration preparation) {
    const auto &mir = staged->program();
    estimatedBytes =
        sizeof(*this) + sizeof(*staged) + programBytes(hir) +
        programBytes(mir) +
        tableBytes(hir.enumDeclarations(), hir.instanceSymbols(),
                   hir.sourceStatementOwners(), mir.payloadEnums(),
                   mir.integralEnums(), mir.failureMetadata().sites(),
                   mir.failureMetadata().assignments(), warnings,
                   key.typeArguments, key.valueArguments, key.parameterTypes,
                   key.defaultArguments, key.designatedArguments);
    for (const auto &enumeration : hir.enumDeclarations())
      estimatedBytes += tableBytes(enumeration.enumerators);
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
    const AvailabilityCheck &holds) -> std::shared_ptr<const Closure> {
  if (!enabled)
    return nullptr;
  const auto [first, last] = closures.equal_range(hash(key));
  for (auto it = first; it != last; ++it) {
    auto &entry = it->second;
    const auto &closure = entry.closure;
    if (same(closure->key, key) && closure->depth >= depth &&
        closure->steps <= remainingSteps &&
        holds(closure->reads, closure->wholeEnvironment)) {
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
  while (closures.size() > pendingClosures.remainingCount() ||
         closureBytes > pendingClosures.remainingBytes()) {
    const auto victim = std::min_element(
        closures.begin(), closures.end(), [](const auto &a, const auto &b) {
          return a.second.priority < b.second.priority;
        });
    evictionAge = victim->second.priority;
    prep::count("staged-closure-evict",
                closures.size() > pendingClosures.remainingCount() ? "count"
                                                                   : "bytes");
    censusClosureEvicted(this, victim->first);
    closureBytes -= victim->second.closure->estimatedBytes;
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
    if (same(entry.closure->key, closure->key) &&
        sameReads(*entry.closure, *closure)) {
      // A deeper lowering proves the shallower ones too.
      if (entry.closure->depth >= closure->depth)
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
    std::vector<FunctionId> completed, std::vector<ConstructorId> constructors,
    std::size_t &wholeEnvironment)
    -> std::optional<StagedConstantResults::Key> {
  if (!std::all_of(arguments.begin(), arguments.end(),
                   StagedConstantResults::reusable) ||
      (receiver && !StagedConstantResults::reusable(*receiver)))
    return std::nullopt;
  // What the evaluation may execute: the definitions and constructors its
  // worker copies (those declared before this point) and those HIR lowers.
  // Entries are checked against their reads of this state instead (see
  // AvailabilityReads); the whole of it serves only inexact entries.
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
  const bool reanalysis = identity.front() != 0;
  wholeEnvironment =
      requestSession.stagedConstants->environment(std::move(identity));
  StagedConstantResults::Key key{
      .substitution = substitution,
      .arguments = arguments,
      .receiver = receiver,
      .environment =
          requestSession.stagedConstants->environment({reanalysis ? 1U : 0U})};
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

auto SemanticVisitor::Impl::stagedReadRecorders()
    -> std::vector<StagedReadRecorder> & {
  // A preparation and its staged workers run on one thread.
  thread_local std::vector<StagedReadRecorder> recorders;
  return recorders;
}

auto SemanticVisitor::Impl::noteStagedAvailabilityRead(const Stmt *declaration,
                                                       bool constructor)
    -> void {
  auto &recorders = stagedReadRecorders();
  if (!recorders.empty() && declaration != nullptr)
    recorders.back().declarations.emplace_back(declaration, constructor);
}

auto SemanticVisitor::Impl::stagedDeclarationView() const
    -> StagedDeclarationView {
  return {
      .analyzed =
          [this](const Stmt *declaration, bool constructor) {
            return constructor
                       ? constexprConstructorsAnalyzed.contains(
                             static_cast<const ConstructorDecl *>(declaration))
                       : constexprDefinitionsAnalyzed.contains(
                             static_cast<const FunctionDecl *>(declaration));
          },
      .visible =
          [this](const Stmt *declaration) {
            return declaredBeforeCurrent(declaration);
          }};
}

auto SemanticVisitor::Impl::stagedWorkerFor(
    const SemanticModel &stagingModel,
    const std::shared_ptr<ConstexprWorkBudget> &work) -> Impl & {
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
    prep::count("staged-worker-rebuild",
                worker.impl == nullptr            ? "new"
                : worker.reanalysis != reanalysis ? "reanalysis"
                : worker.declarationOrder != currentDeclarationOrder
                    ? "declaration-order"
                : worker.definitions != definitions   ? "definitions"
                : worker.constructors != constructors ? "constructors"
                                                      : "body-revision");
    const prep::Scope census("staged-worker-build", "");
    worker.impl = std::make_unique<Impl>(target, sourceGraph, false,
                                         workMetrics, sources, rawPointerAudit,
                                         false, TrustedBodyAnalysis::Complete,
                                         sourceDebugProfile, compileLimits);
    worker.impl->catalog = catalog.snapshotForInstanceAnalysis();
    worker.impl->semanticModel = stagingModel;
    worker.impl->macroLookup = macroLookup;
    worker.impl->macroLookupBase = macroLookupBase;
    worker.impl->nextExpansion = nextExpansion;
    // The copy is a snapshot that outlives this evaluation. It must not keep
    // the side channels (a late-demand probe's sink, a batch's call journal)
    // an enclosing analysis lent the canonical model for its own duration.
    worker.impl->semanticModel.setFunctionDemandSink(nullptr);
    worker.impl->semanticModel.setCallJournal(nullptr);
    worker.impl->valueFlow = valueFlow;
    worker.impl->valueFlow.rebindCallables(worker.impl->catalog);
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
  }
  worker.impl->requestSession.constexprWork = work;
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
  // The evaluation charges its interpreter's budget, which is not always the
  // request's (see AttemptCheckpoint): a repeat starts from what the first
  // attempt found.
  std::optional<
      std::pair<std::size_t, std::optional<ConstexprWorkBudget::Exhaustion>>>
      budgetAtStart;
  return withBodyDemands([&] {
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
  std::optional<SemanticModel> expressionModel;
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
    expressionModel.emplace(semanticModel);
    expressionModel->setFunctionDemandSink(nullptr);
    expressionModel->setCallJournal(nullptr);
    const auto type =
        constexprType(semanticModel.typeOf(*expressionRoot), context);
    // A published borrow must pass the ordinary MIR proof of a static
    // result. The executor additionally proves the backing datum is constexpr.
    const bool staticResult =
        (type.kind == SemanticType::Class || type.kind == SemanticType::Enum) &&
        containsBorrowedState(type);
    expressionModel->record(
        *expressionEntry,
        {.id = nextFunctionId,
         .sourceUnit = currentSourceUnit,
         .declaration = &*expressionEntry,
         .qualifiedName = name.lexeme,
         .returnType = type,
         .constexprFunction = true,
         .returnBorrowOrigin =
             staticResult ? BorrowOriginKind::Global : BorrowOriginKind::None});
    expressionModel->recordAnalyzedFunctionBody(*expressionEntry);
    expressionModel->recordFullExpression(*statement, *expressionRoot);
  }
  const SemanticModel &stagingModel =
      expressionModel ? *expressionModel : canonicalModel;
  const auto *info =
      expressionEntry         ? stagingModel.findFunction(*expressionEntry)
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
  if (function && *function && !expressionRoot)
    noteStagedAvailabilityRead(*function, false);
  if (construction && !construction->generatedDefault)
    noteStagedAvailabilityRead(construction->declaration, true);
  if ((function && !expressionRoot &&
       (info == nullptr || !constexprDefinitionsAnalyzed.contains(*function) ||
        (!moduleMacro && !declaredBeforeCurrent(*function)))) ||
      (construction && !construction->generatedDefault &&
       (!constexprConstructorsAnalyzed.contains(construction->declaration) ||
        !declaredBeforeCurrent(construction->declaration)))) {
    return std::nullopt;
  }
  const std::size_t enclosingDepth = context.work->stagingDepth;
  const void *const stagedTarget =
      expressionRoot ? static_cast<const void *>(expressionRoot)
      : function     ? static_cast<const void *>(*function)
                     : static_cast<const void *>(construction->declaration);
  if (context.work->stagingChain.size() >= stagedNestingLimit) {
    // A fixed implementation limit, not a CompileLimits entry: no limit to
    // attribute and no configuration hint (see stagedNestingLimit).
    recordLimitExhaustion(context, nullptr);
    const std::string name =
        function ? info->qualifiedName
                 : (construction->declaration != nullptr
                        ? construction->declaration->name().lexeme
                        : typeSpelling(construction->constructedType));
    const bool cyclic =
        std::find(context.work->stagingChain.begin(),
                  context.work->stagingChain.end(),
                  stagedTarget) != context.work->stagingChain.end();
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
    recordLimitExhaustion(context, &CompileLimits::constexprDepth);
    return constexprFailure(
        callSite, ConstantEvaluationFailure::ResourceLimit,
        "Nested constexpr staging exceeded the compiler call-depth limit.");
  }
  struct StagingDepthGuard {
    ConstexprWorkBudget &work;
    std::size_t saved;
    ~StagingDepthGuard() {
      work.stagingDepth = saved;
      work.stagingChain.pop_back();
    }
  } depthGuard{*context.work, enclosingDepth};
  context.work->stagingDepth += context.callDepth + 1;
  context.work->stagingChain.push_back(stagedTarget);
  const auto &verificationCache =
      requestSession.stagedConstants
          ? requestSession.stagedConstants->proceduralVerificationCache
          : proceduralVerificationCache;
  const auto cache =
      verificationCache ? verificationCache->stagedDependencies : nullptr;
  const bool trackVisibility = cache && !context.procedural &&
                               !expressionRoot && !enclosingDepth &&
                               !concreteReanalysis();
  std::vector<FunctionId> visibleFunctions;
  std::vector<ConstructorId> visibleConstructors;
  std::vector<FunctionId> completed;
  std::vector<ConstructorId> constructors;
  // What reads of completion state find here (see AvailabilityReads).
  StagedCompletionState completion;
  for (const auto *declaration : constexprConstructorsAnalyzed) {
    if (const auto *candidate = stagingModel.findConstructor(*declaration)) {
      constructors.push_back(candidate->id);
      completion.constructors.push_back(candidate->id);
      if (declaredBeforeCurrent(declaration))
        completion.visibleConstructors.push_back(candidate->id);
      if (trackVisibility && declaredBeforeCurrent(declaration))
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
        completion.functions.push_back(candidate->id);
        if (declaredBeforeCurrent(declaration))
          completion.visibleFunctions.push_back(candidate->id);
        if (trackVisibility && declaredBeforeCurrent(declaration))
          visibleFunctions.push_back(candidate->id);
      }
    }
    if (expressionRoot)
      completed.push_back(info->id);
    keyCompleted = completed;
    for (const FunctionDecl *declaration : pendingConstexprDefinitions())
      if (const auto *candidate = stagingModel.findFunction(*declaration)) {
        keyCompleted.push_back(candidate->id);
        if (trackVisibility && declaredBeforeCurrent(declaration))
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
  std::size_t wholeEnvironment = 0;
  const auto reuseKey =
      !expressionRoot &&
              (!concreteEffects || concreteEffects->invalidInstances.empty())
          ? stagedConstantKey(selected, info, arguments, substitution, receiver,
                              keyCompleted, constructors, wholeEnvironment)
          : std::nullopt;
  for (auto *ids : {&completion.functions, &completion.visibleFunctions,
                    &completion.constructors, &completion.visibleConstructors})
    std::ranges::sort(*ids);
  const StagedConstantResults::AvailabilityCheck availabilityHolds =
      [&](const StagedConstantResults::AvailabilityReads &reads,
          std::size_t environment) {
        return reads.exact ? stagedAvailabilityReadsHold(
                                 reads, stagedDeclarationView(), completion)
                           : environment == wholeEnvironment;
      };
  // A reused entry's reads become reads of the enclosing preparation.
  const auto inheritReads =
      [](const StagedConstantResults::AvailabilityReads &reads) {
        auto &recorders = stagedReadRecorders();
        if (recorders.empty())
          return;
        auto &recorder = recorders.back();
        recorder.exact = recorder.exact && reads.exact;
        for (const auto &read : reads.declarations)
          recorder.declarations.emplace_back(read.declaration,
                                             read.constructor);
        for (const auto &read : reads.completions)
          recorder.completions.emplace_back(read.constructor, read.id);
      };
  const std::size_t depth = enclosingDepth + context.callDepth;
  if (reuseKey && !context.procedural) {
    const auto *reused = stagedConstants->find(*reuseKey, availabilityHolds);
    // A void success replays only where a fresh void completion would be
    // accepted; elsewhere the fresh evaluation reports it as before.
    if (reused != nullptr && reused->depth >= depth &&
        context.work->steps + reused->steps <= compileLimits.constexprSteps &&
        (!reused->voidCompletion || context.allowVoidCompletion)) {
      context.work->steps += reused->steps;
      appendStagedWarnings(reused->warnings);
      inheritReads(reused->reads);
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
  const auto dependencyKey = [&]() -> std::string {
    if (!cache || !stagedConstants->enabled || !reuseKey ||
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
    const auto saved = cache->find(dependencyKey);
    auto answer = decodeStagedConstant(saved);
    DependencyBindings bindings{stagingModel, *cache, {}};
    if (answer && answer->depth >= depth &&
        context.work->steps <= compileLimits.constexprSteps &&
        answer->steps <= compileLimits.constexprSteps - context.work->steps &&
        bindings.value(answer->value) &&
        bindings.identity == answer->bindings) {
      context.work->steps += answer->steps;
      if (answer->nativeObjectLayout)
        semanticModel.requireNativeObjectLayout();
      if (workMetrics)
        ++workMetrics->constexprStagedReuses;
      cache->retain(dependencyKey, saved);
      // Its key names whole visible sets, not individual reads.
      if (auto &recorders = stagedReadRecorders(); !recorders.empty())
        recorders.back().exact = false;
      ++cache->constants;
      return ConstexprEvaluation{.value = std::move(answer->value),
                                 .location = callSite};
    }
  }
  const std::size_t stepsBefore = context.work->steps;
  // As for a closure: a result whose evaluation raised no need may be
  // recorded at once.
  const std::uint64_t needSerialAtCall = bodyNeedSerial();
  const auto recordResult = [&](std::function<void()> write) {
    if (bodyNeedSerial() == needSerialAtCall)
      write();
    else
      writeBodyDependentCache(std::move(write));
  };
  // The closure this evaluation executes: an equal closure this request
  // already lowered (see StagedConstantResults), or a fresh lowering.
  std::optional<StagedConstantResults::Key> closureKey;
  if (stagedConstants->enabled && reuseKey && storageDependencies.empty()) {
    closureKey = *reuseKey;
    closureKey->arguments.clear();
    closureKey->receiver.reset();
  }
  std::shared_ptr<const StagedConstantResults::Closure> closure =
      closureKey && context.work->steps <= compileLimits.constexprSteps
          ? stagedConstants->findClosure(*closureKey, depth,
                                         compileLimits.constexprSteps -
                                             context.work->steps,
                                         availabilityHolds)
          : nullptr;
  // GTI_PREPARATION_COMPARE: a closure reused only because its reads hold
  // (the whole completion state differs) is prepared again and compared.
  std::shared_ptr<const StagedConstantResults::Closure> readProved;
  if (closure != nullptr && prep::compareIncremental() &&
      !(closure->reads.exact && closure->wholeEnvironment == wholeEnvironment))
    readProved = std::exchange(closure, nullptr);
  std::string stagedDetail =
      function ? info->qualifiedName : std::string("constructor");
  for (const auto &[parameter, type] : substitution.types)
    stagedDetail += " " + typeSpelling(type);
  stagedDetail += " args=" + std::to_string(arguments.size());
  const PhaseTimeScope stagedScope("constexpr-staged-mir", stagedDetail);
  const prep::DomainScope censusDomain(
      prep::enabled()
          ? (context.procedural ? "macro:" : "constexpr:") + stagedDetail
          : std::string());
  if (prep::enabled() && closure == nullptr && closureKey) {
    std::string detail = "absent";
    const auto [first, last] = stagedConstants->closures.equal_range(
        StagedConstantResults::hash(*closureKey));
    for (auto it = first; it != last; ++it)
      if (StagedConstantResults::same(it->second.closure->key, *closureKey))
        detail = !availabilityHolds(it->second.closure->reads,
                                    it->second.closure->wholeEnvironment)
                     ? "reads-changed"
                 : it->second.closure->depth < depth ? "refused-depth"
                                                     : "refused-steps";
    prep::count("staged-closure-miss", detail);
  }
  // A procedural closure can reach deferred definitions of a library
  // through concrete instances. Resolve this frontier together before
  // lowering an incomplete program. The owning attempt restores its charges
  // and rebuilds HIR with the normal body checks. A worker, a held-back
  // preamble or the final attempt must still produce an ordinary result.
  // A reused closure faces the same frontier: which definitions are pending
  // is not among its reads.
  const auto requestPendingDefinitions = [&](const HirProgram &program) {
    const auto &bodies = requestSession.bodyContext;
    if (pendingMacroDefinitions.empty() || !bodies || !bodies->ownedBy(this) ||
        !bodies->canRescheduleAttempt())
      return false;
    bool requested = false;
    for (const auto &instance : program.functionInstances()) {
      auto found = pendingMacroDefinitions.find(instance.declaration);
      if (found == pendingMacroDefinitions.end() ||
          bodies->state(found->second) != BodyState::Deferred ||
          !deferredBodyIndex.contains(found->second))
        continue;
      noteBodyNeed(found->second);
      requested = true;
    }
    return requested;
  };
  if (closure != nullptr && requestPendingDefinitions(closure->hir)) {
    prep::count("staged-closure-hit-pending", stagedDetail);
    return std::nullopt;
  }
  if (closure != nullptr) {
    prep::count("staged-closure-hit", stagedDetail);
    inheritReads(closure->reads);
    context.work->steps += closure->steps;
    appendStagedWarnings(closure->warnings);
    if (closure->nativeObjectLayout)
      semanticModel.requireNativeObjectLayout();
    if (workMetrics != nullptr) {
      ++workMetrics->constexprClosureReuses;
      if (context.procedural)
        ++workMetrics->proceduralClosureReuses;
    }
  } else {
    prep::Scope censusPrepare(
        "staged-prepare", stagedDetail,
        censusPreparationReason(
            stagedConstants.get(), stagedDetail,
            closureKey ? std::optional{StagedConstantResults::hash(*closureKey)}
                       : std::nullopt));
    struct CensusOutcome {
      const std::string &root;
      prep::Scope &prepare;
      std::string outcome = "abandoned";
      ~CensusOutcome() {
        prep::count("staged-outcome", root + " " + outcome);
        prepare.identify(root + " " + outcome);
      }
    } censusOutcome{stagedDetail, censusPrepare};
    const auto preparationStart = std::chrono::steady_clock::now();
    // A preparation during which no body need was raised read no unavailable
    // body: its closure may be recorded at once, whatever its attempt does.
    const std::uint64_t needSerialAtStart = bodyNeedSerial();
    // Collect what this preparation and its staged workers read of the
    // completion state; nested preparations pass theirs on when they end.
    struct ReadScope {
      std::vector<StagedReadRecorder> &recorders;
      std::size_t index;
      ReadScope() : recorders(stagedReadRecorders()), index(recorders.size()) {
        recorders.emplace_back();
      }
      ~ReadScope() {
        auto finished = std::move(recorders.back());
        recorders.pop_back();
        if (recorders.empty())
          return;
        auto &parent = recorders.back();
        parent.exact = parent.exact && finished.exact;
        parent.declarations.insert(parent.declarations.end(),
                                   finished.declarations.begin(),
                                   finished.declarations.end());
        parent.completions.insert(parent.completions.end(),
                                  finished.completions.begin(),
                                  finished.completions.end());
      }
      StagedReadRecorder &recorder() { return recorders[index]; }
    } readScope;
    // Reads are evaluated against the state at the end; that is the state
    // they were made in only if no completion or declaration moved since.
    const std::array completionAtStart{constexprDefinitionsAnalyzed.size(),
                                       constexprConstructorsAnalyzed.size(),
                                       currentDeclarationOrder};
    // Reanalysis may reset all body-local scopes and flow. Never run it on
    // this in-progress visitor. A request-local snapshot reuses the ordinary
    // semantic provider and exact declaration identities without lending it
    // mutable caller state. It lives until HIR has consumed every concrete
    // instance delta; the lowered HIR retains the synthetic syntax it uses.
    StagedInstanceProvider provider(
        *this,
        [&]() -> SemanticInstanceProvider & {
          const prep::Scope census("staged-worker-acquire", "");
          return stagedWorkerFor(canonicalModel, context.work);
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
    HirLowerer lowerer(target);
    auto hir = [&] {
      const PhaseTimeScope lowerScope("constexpr-staged-hir");
      const prep::Scope census("staged-hir", stagedDetail);
      return construction ? lowerer.lowerConstantConstructor(
                                stagingModel, provider, *construction,
                                completed, constructors, storageDependencies)
                          : lowerer.lowerConstantFunction(
                                stagingModel, provider, info->id, completed,
                                substitution, constructors, expressionRoot,
                                storageDependencies);
    }();
    // The closure lowers a callee whose constexpr body is still pending as a
    // declaration only (it is outside `completed`). When the closure cannot
    // be lowered or verified, such a callee may be the cause, and evaluation
    // would have executed it: each one is a need of the enclosing attempt,
    // which repeats once the body is complete. A closure that lowers is
    // executed instead, and an executed pending callee is a need there
    // (RuntimeOnlyCall below).
    const auto needPendingCallees = [&] {
      for (const HirFunctionInstance &instance :
           hir.program.functionInstances())
        if (const FunctionInfo *callee =
                stagingModel.findFunction(instance.declaration))
          if (const FunctionDecl *body = callee->bodyDeclaration();
              body != nullptr &&
              (body->isConstexpr() || body->isProceduralMacro()))
            noteBodyNeed(body);
    };
    for (const auto &read : hir.constantCompletionReads)
      readScope.recorder().completions.emplace_back(read.constructor, read.id);
    if (prep::enabled()) {
      std::vector<std::string> members;
      for (const auto &instance : hir.program.functionInstances())
        members.push_back(prep::hirBodyIdentity(
            hir.program, MirBodyKind::Function, instance.id));
      std::ranges::sort(members);
      std::string joined;
      for (const auto &member : members)
        joined += member + ";";
      prep::count("staged-closure-content",
                  stagedDetail + " fns=" + std::to_string(members.size()) +
                      " h=" + prep::hex(std::hash<std::string>{}(joined)));
      for (const auto &member : members)
        prep::count("staged-closure-member", member);
    }
    if (!hir.valid()) {
      censusOutcome.outcome = "hir-invalid";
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
      return std::nullopt;
    }
    if (requestPendingDefinitions(hir.program)) {
      censusOutcome.outcome = "pending-definitions";
      return std::nullopt;
    }
    appendStagedWarnings(hir.diagnostics);
    if (hir.program.requiresNativeObjectLayout())
      semanticModel.requireNativeObjectLayout();
    const auto *entry = sourceGraph->findUnit(sourceGraph->entryUnit());
    if (entry == nullptr) {
      return std::nullopt;
    }
    auto metadata = [&] {
      const PhaseTimeScope metadataScope("constexpr-staged-failure-metadata");
      const prep::Scope census("staged-failure-metadata", stagedDetail);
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
      censusOutcome.outcome = "metadata-invalid";
      needPendingCallees();
      return std::nullopt;
    }
    std::vector<MirLoweringError> mirErrors;
    auto staged = [&] {
      const PhaseTimeScope mirScope("constexpr-staged-mir-lower");
      const prep::Scope census("staged-mir", stagedDetail);
      if (!reuseConstantEvaluations)
        return StagedMirProgram::lower(hir.program, metadata.metadata, nullptr,
                                       mirErrors);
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
      const bool stored = projectMacro || packageConstant;
      mir_detail::VerificationSession reuse(
          stored ? stagedConstants->proceduralVerificationCache.get() : &facts,
          measured ? &*measured : nullptr, projectMacro);
      // The macro still executes once on its owning thread. Only independent
      // MIR bodies share the project's existing worker budget.
      if (projectMacro)
        reuse.bodyJobs = stagedConstants->proceduralBodyJobs;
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
      auto result =
          stored
              ? StagedMirProgram::prepareCached(
                    hir.program, metadata.metadata, *sourceGraph, stagingModel,
                    *stagedConstants->proceduralVerificationCache, reuse,
                    canRetryPending, projectMacro, mirErrors,
                    projectMacro ? &context.procedural->programReference
                                 : nullptr)
              : StagedMirProgram::lower(hir.program, metadata.metadata, &reuse,
                                        mirErrors);
      if (measured) {
        workMetrics->stagedMirVerificationWorkers =
            std::max(workMetrics->stagedMirVerificationWorkers,
                     measured->mirVerificationWorkers);
        workMetrics->stagedMirBodyReuses += measured->mirRoundBodyReuses;
        workMetrics->stagedMirBodyLowerings += measured->mirRoundBodyLowerings;
      }
      return result;
    }();
    if (!staged) {
      censusOutcome.outcome = mirErrors.empty() ? "mir-wait" : "mir-failed";
      needPendingCallees();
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
        return constexprFailure(
            callSite, ConstantEvaluationFailure::NonConstantReference,
            "A published constexpr borrow must refer to immutable constexpr "
            "program storage.");
      return std::nullopt;
    }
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
    auto lowered = std::make_shared<StagedConstantResults::Closure>();
    lowered->root = root;
    lowered->requiresMir = stagedClosureRequiresMir(staged->program());
    lowered->steps = context.work->steps - stepsBefore;
    lowered->depth = depth;
    lowered->warnings = hir.diagnostics;
    lowered->nativeObjectLayout = hir.program.requiresNativeObjectLayout();
    lowered->hir = std::move(hir.program);
    lowered->staged = std::move(staged);
    // Like a result, a closure lowered while a layout query exhausted its
    // work is not a completed lowering.
    if (closureKey && (!requestSession.layoutAssertionWork ||
                       !requestSession.layoutAssertionWork->failure)) {
      lowered->key = *closureKey;
      lowered->reads = stagedAvailabilityReadsOf(
          readScope.recorder().declarations, readScope.recorder().completions,
          stagedDeclarationView(), completion);
      lowered->reads.exact =
          readScope.recorder().exact &&
          completionAtStart == std::array{constexprDefinitionsAnalyzed.size(),
                                          constexprConstructorsAnalyzed.size(),
                                          currentDeclarationOrder};
      lowered->wholeEnvironment = wholeEnvironment;
      lowered->measureRetention(std::chrono::steady_clock::now() -
                                preparationStart);
      auto held = stagedConstants->reserveClosure(lowered);
      prep::count("staged-closure-record", held ? "reserved" : "no-room");
      if (held) {
        const auto record = [stagedConstants, held] {
          stagedConstants->recordClosure(*held);
        };
        if (bodyNeedSerial() == needSerialAtStart) {
          prep::count("staged-closure-record", "immediate");
          record();
        } else {
          writeBodyDependentCache(record);
        }
      }
    }
    censusOutcome.outcome = closure == nullptr && lowered->staged->restored()
                                ? "ok-restored"
                                : "ok";
    if (readProved) {
      // Symbol numbers come from the preparing worker and differ between
      // equal preparations; compare up to a consistent renumbering.
      const auto canonical = [](std::string text) {
        std::unordered_map<std::string, std::string> renumbered;
        std::string out;
        out.reserve(text.size());
        std::size_t at = 0;
        while (at < text.size()) {
          std::size_t field = std::string::npos;
          std::size_t length = 0;
          for (std::string_view name : {"symbol=", "root="}) {
            const auto found = text.find(name, at);
            if (found < field) {
              field = found;
              length = name.size();
            }
          }
          if (field == std::string::npos) {
            out.append(text, at);
            break;
          }
          std::size_t end = field + length;
          while (end < text.size() && text[end] >= '0' && text[end] <= '9')
            ++end;
          out.append(text, at, field + length - at);
          const std::string number =
              text.substr(field + length, end - field - length);
          out +=
              number.empty()
                  ? std::string()
                  : renumbered
                        .try_emplace(number, std::to_string(renumbered.size()))
                        .first->second;
          at = end;
        }
        return out;
      };
      const auto reusedText =
          canonical(MirPrinter().print(readProved->staged->program()));
      const auto freshText =
          canonical(MirPrinter().print(lowered->staged->program()));
      if (reusedText != freshText) {
        if (const char *dir = std::getenv("GTI_PREPARATION_TRACE")) {
          for (const auto &[name, text] :
               {std::pair{"/compare-reused.mir", &reusedText},
                std::pair{"/compare-fresh.mir", &freshText}})
            if (FILE *out =
                    std::fopen((std::string(dir) + name).c_str(), "w")) {
              std::fwrite(text->data(), 1, text->size(), out);
              std::fclose(out);
            }
        }
        std::fprintf(stderr,
                     "internal compiler error: the staged closure of %s "
                     "reused through its availability reads differs from a "
                     "fresh preparation\n",
                     stagedDetail.c_str());
        std::abort();
      }
      prep::noteIncrementalComparison("staged-closure-reads");
    }
    closure = std::move(lowered);
  }
  const HirProgram &hirProgram = closure->hir;
  const MirProgram &mirProgram = closure->staged->program();
  const MirBodyAddress root = closure->root;
  MirConstantLimits limits{
      .steps = compileLimits.constexprSteps -
               std::min(context.work->steps, compileLimits.constexprSteps),
      .callDepth =
          compileLimits.constexprDepth - context.work->stagingDepth + 1};
  // Layout queries and raw-region typing use the frontend's checked target
  // layout, the same facts a sizeof/alignof query observes.
  bool nativeObjectLayout = closure->nativeObjectLayout;
  auto invocation =
      context.procedural && !context.procedural->programReference.empty()
          ? mir_detail::StagedProgramCodec::invocation(
                context.procedural->programReference)
          : std::nullopt;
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
  auto result = [&] {
    const PhaseTimeScope evaluateScope("constexpr-staged-evaluate");
    const prep::Scope census("staged-execute", stagedDetail);
    if (context.procedural) {
      auto execution = closure->staged->evaluateProcedural(
          root.owner, *context.procedural, limits);
      context.procedural->programReference.clear();
      if (invocation && execution.expression && execution.execution &&
          !execution.diagnostic && closure->warnings.empty() &&
          !enclosingDepth && !context.callDepth && !expressionRoot &&
          storageDependencies.empty() && !requestSession.layoutAssertionWork) {
        context.restoredProceduralProgram = closure->staged->restored();
        invocation->steps = closure->steps;
        invocation->nativeLayout = closure->nativeObjectLayout;
        invocation->root = root.owner;
        context.procedural->programReference =
            mir_detail::StagedProgramCodec::reference(*invocation);
      }
      context.proceduralNativeLayout = nativeObjectLayout;
      context.proceduralResult = std::move(execution.expression);
      context.proceduralDiagnostic = std::move(execution.diagnostic);
      return std::move(execution.execution);
    }
    return closure->staged->evaluate(root, arguments, limits,
                                     construction ? std::nullopt : receiver);
  }();
  context.work->steps += result.steps;
  if (result.failure == ConstantEvaluationFailure::ResourceLimit &&
      result.exhaustedLimit != nullptr) {
    // Name the innermost executing body, as the compatibility interpreter
    // does, for the request's resource-limit diagnostic.
    std::string executing;
    if (result.body.kind == MirBodyKind::Function) {
      if (const auto *instance =
              hirProgram.findFunctionInstance(result.body.owner))
        if (const auto *callee =
                stagingModel.findFunction(instance->declaration))
          executing = callee->qualifiedName;
    } else if (result.body.kind == MirBodyKind::Constructor) {
      const auto *instance =
          hirProgram.findConstructorInstance(result.body.owner);
      if (instance != nullptr && instance->owner != 0 &&
          instance->owner <= hirProgram.classInstances().size())
        executing =
            typeSpelling(hirProgram.classInstances()[instance->owner - 1].type);
    }
    recordLimitExhaustion(context, result.exhaustedLimit, executing);
  }
  const bool requiresMir =
      expressionRoot || context.requireMir || closure->requiresMir;
  // Until the ordinary MIR profile covers aggregates/references and every
  // existing statement, retain the legacy driver's admitted subset. Work
  // already executed still consumes the shared budget; arithmetic and resource
  // failures are authoritative and must never be retried in the AST driver.
  if (result.failure == ConstantEvaluationFailure::UnsupportedExpression ||
      result.failure == ConstantEvaluationFailure::UnsupportedType) {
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
      recordResult([stagedConstants,
                    recorded = StagedConstantResults::Result{
                        .key = *reuseKey,
                        .reads = closure->reads,
                        .wholeEnvironment = wholeEnvironment,
                        .voidCompletion = true,
                        .steps = context.work->steps - stepsBefore,
                        .depth = depth,
                        .warnings = closure->warnings,
                        .nativeObjectLayout = nativeObjectLayout}]() mutable {
        stagedConstants->record(std::move(recorded));
      });
    return ConstexprEvaluation{.voidCompletion = true, .location = callSite};
  }
  const auto sourceLocation =
      [&](MirBodyAddress address, MirBlockId blockId,
          MirInstructionId instructionId) -> std::optional<Token> {
    const auto *mirBody = findMirBody(mirProgram, address);
    const HirBody *hirBody = nullptr;
    if (address.kind == MirBodyKind::Function) {
      if (const auto *function = hirProgram.findFunctionInstance(address.owner))
        hirBody = &function->body;
    } else if (address.kind == MirBodyKind::Constructor) {
      if (const auto *constructor =
              hirProgram.findConstructorInstance(address.owner))
        hirBody = &constructor->body;
    } else if (address.kind == MirBodyKind::Destructor) {
      if (const auto *destructor =
              hirProgram.findDestructorInstance(address.owner))
        hirBody = &destructor->body;
    }
    if (mirBody != nullptr && hirBody != nullptr) {
      if (const auto *block = mirBody->findBlock(blockId)) {
        const auto located = [&](HirValueId id) -> std::optional<Token> {
          const auto *value = hirBody->findValue(id);
          if (value != nullptr && value->source != nullptr)
            return expressionToken(*value->source);
          return std::nullopt;
        };
        const auto statementLocated =
            [&](HirStatementId id) -> std::optional<Token> {
          const auto *statement = hirBody->findStatement(id);
          if (statement == nullptr)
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
        for (const auto &instruction : block->instructions) {
          if (instruction.id == instructionId)
            return located(instruction.hirValue);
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
      recordResult([stagedConstants,
                    recorded = StagedConstantResults::Result{
                        .key = *reuseKey,
                        .reads = closure->reads,
                        .wholeEnvironment = wholeEnvironment,
                        .value = *result.value,
                        .steps = context.work->steps - stepsBefore,
                        .depth = depth,
                        .warnings = closure->warnings,
                        .nativeObjectLayout = nativeObjectLayout}]() mutable {
        stagedConstants->record(std::move(recorded));
      });
    }
    return ConstexprEvaluation{.value = std::move(result.value),
                               .location = callSite};
  }
  if (result.failure == ConstantEvaluationFailure::RuntimeOnlyCall) {
    const auto *callee = mirProgram.findFunctionInstance(result.runtimeCallee);
    const FunctionInfo *target =
        callee != nullptr ? stagingModel.findFunction(callee->declaration)
                          : nullptr;
    // A constexpr callee whose body is still pending is a need, not a
    // runtime-only call.
    if (target != nullptr && target->constexprFunction)
      noteBodyNeed(target->bodyDeclaration());
    const std::string name =
        target != nullptr ? "'" + target->qualifiedName + "'" : "The callee";
    result.detail =
        target != nullptr && target->constexprFunction
            ? "The constexpr definition of " + name +
                  " must be available before this constant-evaluated call."
            : name + " is not constexpr.";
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
