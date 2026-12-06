#include "gti/dependency_bodies.h"
#include "mir_archive.h"

#include <algorithm>

// Dependency records use the same bounded wire representation as staged
// programs. They contain no verification authority or borrowed AST pointers.
namespace lang {
namespace {
using mir_detail::wire::Archive;
using mir_detail::wire::BadArchive;
constexpr std::size_t maxRows = 8192;
constexpr std::size_t maxBytes = 12 * 1024 * 1024;
constexpr std::string_view magic = "GTI-DEPENDENCY-BODIES-1\n";

bool isolated(const HirFunctionInstance &fn, const MirBody &body) {
  if (fn.bodyOmitted || fn.body.statements.empty() ||
      fn.body.bindings.size() != fn.parameterTypes.size() ||
      !fn.body.dropObligations.empty() || !fn.body.sourceAliases.empty() ||
      !fn.body.directInitializations.empty() ||
      !fn.body.contextualConstructions.empty() ||
      !fn.body.emptyReturnConstructions.empty() ||
      !fn.body.immediateVoidCompletions.empty() ||
      !fn.callableParameters.empty() || !body.loans.empty() ||
      !body.dropObligations.empty() || !body.failureRecords.empty() ||
      !body.programConstantSubstitutions.empty() ||
      !body.rangeIterations.empty() || body.sourceDebug.tables ||
      body.hasCallerLocation || body.compilerTrustedSynchronization)
    return false;
  // Exclude even a dead edge. HIR discovery of that edge can diagnose a
  // specialization, allocate a symbol, or contribute a failure site.
  for (const auto &value : fn.body.values) {
    if (value.functionTarget || value.constructorTarget || value.lambdaTarget ||
        value.programConstantSubstitution || value.callerLocation ||
        value.sourceLocation || !value.definedFailure.localOrigins.empty() ||
        value.intrinsic != IntrinsicKind::None || value.objectLayoutType ||
        value.unsafeOperation != UnsafeOperationKind::None ||
        value.dropObligation || value.borrowPlace ||
        (!isPassiveScalarValueType(value.info.type) &&
         value.info.type != SemanticType::Void &&
         value.kind != HirValueKind::This))
      return false;
    switch (value.kind) {
    case HirValueKind::This:
    case HirValueKind::MemberAccess:
    case HirValueKind::MemberSet:
    case HirValueKind::Assignment:
    case HirValueKind::Variable:
    case HirValueKind::Literal:
    case HirValueKind::Logical:
    case HirValueKind::Binary:
    case HirValueKind::Conditional:
    case HirValueKind::Grouping:
    case HirValueKind::Unary:
    case HirValueKind::Conversion:
      break;
    default:
      return false;
    }
  }
  for (const auto &place : body.places) {
    if (place.foreignStorage || place.root == MirPlaceRootKind::Symbol ||
        (place.key && place.key->domain != body.placeDomain))
      return false;
    for (const auto &projection : place.projections)
      if (projection.kind != MirProjectionKind::Field)
        return false;
  }
  for (const auto &block : body.blocks)
    for (const auto &inst : block.instructions)
      if (inst.functionTarget || inst.functionPointerFunctionTarget ||
          inst.functionPointerLambdaTarget || inst.constructorTarget ||
          inst.bodyTarget || inst.lambdaTarget || inst.intrinsicCallContract ||
          inst.callerLocationSite || !inst.localFailureSites.empty() ||
          inst.elementCleanup || inst.replacementCleanup || inst.borrowPlace ||
          inst.rawMemoryAccess || inst.threadLocalStorage || inst.enumOwner ||
          inst.nativeCallbackAdapter || inst.threadTaskAdapter)
        return false;
  return true;
}

// HIR identifiers belong to a discovery order, even in a self-contained
// body. Keep offsets within its three dense allocations, then reserve fresh
// ranges at the point where this request discovered it.
struct Allocation {
  std::size_t first = 0, count = 0;
  bool capture(const auto &rows) {
    if (rows.empty())
      return true;
    first =
        std::ranges::min_element(rows, {}, [](auto &r) { return r.id; })->id;
    count = rows.size();
    return first && std::ranges::all_of(rows, [&](auto &r) {
             return r.id >= first && r.id - first < count;
           });
  }
  void rebind(std::size_t &id, std::size_t base) const {
    if (!id)
      return;
    if (id < first || id - first >= count)
      throw BadArchive{};
    id = base + (id - first);
  }
};
struct Footprint {
  Allocation values, statements, bindings;
  template <class A> void transfer(A &a) {
    a.fields(values.first, values.count, statements.first, statements.count,
             bindings.first, bindings.count);
  }
  void bind(MirBody &body, const DependencyBodies::Cursor &to) const {
    auto value = [&](auto &id) { values.rebind(id, to.value); };
    auto statement = [&](auto &id) { statements.rebind(id, to.statement); };
    for (auto &place : body.places) {
      value(place.sourceValue);
      bindings.rebind(place.binding, to.binding);
    }
    for (auto &row : body.values)
      value(row.sourceValue);
    for (auto &expression : body.fullExpressions) {
      statement(expression.statement);
      for (auto &root : expression.roots)
        value(root);
    }
    for (auto &block : body.blocks) {
      for (auto &param : block.parameters) {
        value(param.sourceValue);
        statement(param.sourceStatement);
      }
      for (auto &inst : block.instructions) {
        value(inst.hirValue);
        value(inst.callSite);
        statement(inst.hirStatement);
      }
      value(block.terminator.hirValue);
      statement(block.terminator.hirStatement);
    }
  }
};
} // namespace

void DependencyBodies::begin() {
  restored.clear();
  deferred = 0;
}

const MirBody *DependencyBodies::body(HirFunctionInstanceId id) const {
  const auto it = restored.find(id);
  return it == restored.end() ? nullptr : &it->second;
}

std::string DependencyBodies::key(const HirFunctionInstance &fn,
                                  const HirProgram &program,
                                  const SemanticModel &model) const {
  if (!dependencies.contains(fn.sourceUnit) || !fn.source ||
      !fn.source->body() || fn.source->name().generated ||
      fn.source->name().expansion || fn.entryKind != ProgramEntryKind::None ||
      fn.requiresUnsafe || fn.neverReturns || fn.tracksCaller ||
      fn.virtualMethod || fn.overrideMethod || fn.proceduralFunction ||
      fn.linkage != LanguageLinkage::Gti || fn.source->isMacro() ||
      fn.returnBorrowOrigin != BorrowOriginKind::None ||
      fn.completeReturnBorrow || fn.returnBorrowPlace ||
      !fn.returnBorrowFields.empty() || !fn.returnBorrowParameters.empty() ||
      fn.dependentTextReturn || !fn.ownerlessTextParameters.empty() ||
      !fn.ownerlessTextFields.empty() || !fn.publishedTextFields.empty() ||
      fn.restoresReferenceResult || !fn.restoredBorrowFields.empty() ||
      fn.ownedPointeeProjection ||
      (!isPassiveScalarValueType(fn.returnType) &&
       fn.returnType != SemanticType::Void) ||
      !std::ranges::all_of(fn.parameterTypes, isPassiveScalarValueType) ||
      fn.source->parameters().size() != fn.parameterTypes.size())
    return {};
  const auto *decl = model.findFunction(fn.declaration);
  if (!decl || decl->definition || decl->parameterPack ||
      !decl->callableParameters.empty() ||
      decl->bodyDeclaration() != fn.source ||
      model.sourceDebugProfile() != SourceDebugProfile::None)
    return {};
  const auto &name = fn.source->name();
  Archive<false> a;
  // A single specialization does not describe all possible branches in a
  // generic primary. Only defer primaries with a fully closed signature.
  const bool closed =
      fn.typeArguments.empty() && fn.valueArguments.empty() &&
      (!fn.owner ||
       (program.classInstances()[*fn.owner - 1].typeArguments.empty() &&
        program.classInstances()[*fn.owner - 1].valueArguments.empty()));
  a.fields(fn.sourceUnit, name.position, fn.declaration, closed, name.source,
           decl->qualifiedName, fn.returnType, fn.parameterTypes,
           fn.typeArguments, fn.valueArguments);
  const auto type = [&](auto &&self, const SemanticType &t) -> bool {
    if (t.kind == SemanticType::Class) {
      const auto *info = model.findClassType(t.classId);
      if (!info || !dependencies.contains(info->sourceUnit) ||
          !info->declaration || info->declaration->name().generated)
        return false;
      a.fields(info->sourceUnit, info->qualifiedName,
               info->declaration->name().position);
    } else if (!isPassiveScalarValueType(t) && t != SemanticType::StringView &&
               t.kind != SemanticType::RawPointer)
      return false;
    for (const auto &arg : t.arguments)
      if (!self(self, arg))
        return false;
    for (const auto &arg : t.valueArguments)
      if (arg.kind != CompileTimeValue::UInt64 || arg.expression)
        return false;
    return true;
  };
  for (const auto &t : fn.typeArguments)
    if (!type(type, t))
      return {};
  for (const auto &v : fn.valueArguments)
    if (v.kind != CompileTimeValue::UInt64 || v.expression)
      return {};
  if (fn.owner) {
    const auto &owner = program.classInstances()[*fn.owner - 1];
    const auto *info = model.findClassType(owner.declaration);
    if (!info || !type(type, owner.type) || !info->bases.empty() ||
        info->polymorphic)
      return {};
    a.fields(owner.type, owner.declaration, owner.valueArguments);
    for (const auto &field : info->fields) {
      if (!field.declaration)
        return {};
      const auto *binding = model.findBinding(*field.declaration);
      if (!binding)
        return {};
      a.fields(field.declaration->name().position, binding->symbol,
               binding->type);
    }
  }
  for (const auto &param : fn.source->parameters()) {
    const auto *binding = model.findBinding(param);
    if (!binding || param.hasDefault() || !binding->symbol)
      return {};
    a.fields(binding->symbol, binding->access, binding->type, binding->traits);
  }
  return std::move(a.output);
}

bool DependencyBodies::restore(HirFunctionInstance &fn,
                               const HirProgram &program,
                               const SemanticModel &model, Cursor &cursor) {
  if (previous.empty())
    return false;
  try {
    const auto id = key(fn, program, model);
    const auto it = previous.find(id);
    if (it == previous.end())
      return false;
    Archive<true> a;
    a.input = it->second;
    a.model = &model;
    a.snapshot = model.analysisSeal().programSnapshot;
    a.placeSnapshot = cursor.domain.snapshot;
    a.localDomain = cursor.domain;
    Footprint ranges;
    ranges.transfer(a);
    MirBody body;
    a.field(body);
    if (!a.input.empty() || body.kind != MirBodyKind::Function ||
        body.returnType != fn.returnType || body.placeDomain != cursor.domain ||
        ranges.bindings.count != fn.parameterTypes.size() ||
        ranges.values.count > maxBytes || ranges.statements.count > maxBytes)
      return false;
    ranges.bind(body, cursor);
    restored.emplace(fn.id, std::move(body));
    if (!model.hasAnalyzedFunctionBody(*fn.source))
      ++deferred;
    fn.storedDefinition = true;
    fn.body.placeDomain = cursor.domain;
    for (const auto &param : fn.source->parameters()) {
      const auto &primary = *model.findBinding(param);
      auto binding = makeBindingInfo(
          fn.parameterTypes[fn.parameterBindings.size()], primary.access);
      binding.symbol = primary.symbol;
      fn.parameterBindings.push_back(cursor.binding);
      fn.body.bindings.push_back({.id = cursor.binding++,
                                  .parameter = &param,
                                  .info = std::move(binding)});
    }
    cursor.value += ranges.values.count;
    cursor.statement += ranges.statements.count;
    return true;
  } catch (const BadArchive &) {
    return false;
  }
}

std::string DependencyBodies::snapshot(const HirProgram &hir,
                                       const MirProgram &mir,
                                       const SemanticModel &model) const {
  Archive<false> rows;
  rows.output.assign(magic);
  std::size_t count = 0;
  for (const auto &fn : hir.functionInstances()) {
    if (!dependencies.contains(fn.sourceUnit))
      continue;
    try {
      const auto *def = mir.findFunctionInstance(fn.id);
      if (!def || def->definitionKind != MirDefinitionKind::Source ||
          (!fn.storedDefinition && !isolated(fn, def->body)))
        continue;
      auto id = key(fn, hir, model);
      if (id.empty())
        continue;
      std::string bytes;
      if (fn.storedDefinition) {
        const auto it = previous.find(id);
        if (it == previous.end())
          continue;
        bytes = it->second;
      } else {
        Footprint ranges;
        if (!ranges.values.capture(fn.body.values) ||
            !ranges.statements.capture(fn.body.statements) ||
            !ranges.bindings.capture(fn.body.bindings))
          continue;
        bool exact = true;
        for (std::size_t i = 0; i < fn.body.bindings.size(); ++i) {
          const auto &binding = fn.body.bindings[i];
          const auto &param = fn.source->parameters()[i];
          const auto &primary = *model.findBinding(param);
          auto expected = makeBindingInfo(fn.parameterTypes[i], primary.access);
          expected.symbol = primary.symbol;
          if (binding.parameter != &param ||
              binding.id != ranges.bindings.first + i ||
              binding.info != expected)
            exact = false;
        }
        if (!exact)
          continue;
        Archive<false> a;
        a.placeSnapshot = fn.body.placeDomain.snapshot;
        a.localDomain = fn.body.placeDomain;
        ranges.transfer(a);
        a.field(def->body);
        bytes = std::move(a.output);
      }
      if (count >= maxRows)
        break;
      if (rows.output.size() + id.size() + bytes.size() + 20 > maxBytes)
        continue;
      rows.fields(id, bytes);
      ++count;
    } catch (const BadArchive &) {
      continue;
    }
  }
  return count ? std::move(rows.output) : std::string{};
}

void DependencyBodies::load(std::string_view bytes) {
  if (!bytes.starts_with(magic) || bytes.size() > maxBytes)
    return;
  Archive<true> rows;
  rows.input = bytes.substr(magic.size());
  try {
    while (!rows.input.empty()) {
      std::string id, value;
      rows.fields(id, value);
      Archive<true> prefix;
      prefix.input = id;
      SourceUnitId unit{};
      std::size_t position{};
      FunctionId function{};
      bool closed = false;
      prefix.fields(unit, position, function, closed);
      if (closed && dependencies.contains(unit))
        contracts.candidates.emplace(function, std::pair{unit, position});
      if (id.empty() || value.empty() || previous.size() >= maxRows ||
          !previous.emplace(std::move(id), std::move(value)).second)
        throw BadArchive{};
    }
  } catch (const BadArchive &) {
    previous.clear();
    contracts.candidates.clear();
  }
}
} // namespace lang
