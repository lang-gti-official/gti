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
constexpr std::string_view magic = "GTI-DEPENDENCY-BODIES-2\n";

bool supported(const SemanticType &type) {
  return isPassiveScalarValueType(type) ||
         (type.kind == SemanticType::Reference && type.arguments.size() == 1 &&
          (isPassiveScalarValueType(type.arguments.front()) ||
           type.arguments.front().kind == SemanticType::Class));
}

bool supportedBody(const HirFunctionInstance &fn, const MirBody &body) {
  if (fn.bodyOmitted || fn.body.statements.empty() ||
      fn.body.bindings.size() != fn.parameterTypes.size() ||
      !fn.body.dropObligations.empty() || !fn.body.sourceAliases.empty() ||
      !fn.body.directInitializations.empty() ||
      !fn.body.contextualConstructions.empty() ||
      !fn.body.emptyReturnConstructions.empty() ||
      !fn.body.immediateVoidCompletions.empty() ||
      !fn.callableParameters.empty() || !body.dropObligations.empty() ||
      !body.programConstantSubstitutions.empty() ||
      !body.rangeIterations.empty() || body.sourceDebug.tables ||
      body.hasCallerLocation || body.compilerTrustedSynchronization)
    return false;
  const auto borrowedClass = [&](const ExpressionInfo &info) {
    return info.type.kind == SemanticType::Class &&
           info.category == ValueCategory::Place &&
           std::ranges::any_of(fn.parameterTypes,
                               [&](const SemanticType &type) {
                                 return type.kind == SemanticType::Reference &&
                                        type.arguments.size() == 1 &&
                                        type.arguments.front() == info.type;
                               });
  };
  // Include every discovered edge, even if MIR eliminated the call. A
  // dynamic or implicit target cannot be reconstructed from this record.
  for (const auto &value : fn.body.values) {
    if ((value.functionTarget.has_value() !=
         (value.kind == HirValueKind::Call)) ||
        (value.functionTarget &&
         (value.dispatch != CallDispatch::Static ||
          !exprAs<Call>(value.source) || !value.defaultArguments.empty())) ||
        value.constructorTarget || value.lambdaTarget ||
        value.programConstantSubstitution || value.callerLocation ||
        value.sourceLocation || value.intrinsic != IntrinsicKind::None ||
        value.objectLayoutType ||
        value.unsafeOperation != UnsafeOperationKind::None ||
        value.dropObligation || value.borrowPlace ||
        (!supported(value.info.type) && value.info.type != SemanticType::Void &&
         value.info.type.kind != SemanticType::Function &&
         value.kind != HirValueKind::This && !borrowedClass(value.info)))
      return false;
    switch (value.kind) {
    case HirValueKind::Call:
    case HirValueKind::This:
    case HirValueKind::QualifiedName:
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
      if (projection.kind != MirProjectionKind::Field &&
          projection.kind != MirProjectionKind::Dereference)
        return false;
  }
  for (const auto &block : body.blocks)
    for (const auto &inst : block.instructions)
      if (inst.functionPointerFunctionTarget ||
          inst.functionPointerLambdaTarget || inst.constructorTarget ||
          inst.bodyTarget || inst.lambdaTarget || inst.intrinsicCallContract ||
          inst.callerLocationSite || inst.elementCleanup ||
          inst.replacementCleanup || inst.borrowPlace || inst.rawMemoryAccess ||
          inst.threadLocalStorage || inst.enumOwner ||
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
    for (auto &loan : body.loans) {
      value(loan.producedBy);
      for (auto &id : loan.carriers)
        bindings.rebind(id, to.binding);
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
using Target = DependencyBodies::Target;
Target describe(const HirFunctionInstance &fn, const HirProgram &program) {
  return {{fn.sourceUnit, fn.source->name().position, fn.declaration,
           fn.returnType, fn.parameterTypes, fn.returnBorrowOrigin,
           fn.explicitReturnBorrowOrigin, fn.returnBorrowParameter,
           fn.returnBorrowAccess, fn.returnBorrowParameters,
           fn.returnBorrowFields, fn.completeReturnBorrow},
          fn.owner ? program.classInstances()[*fn.owner - 1].type
                   : SemanticType{},
          fn.typeArguments,
          fn.valueArguments};
}

void transferTarget(auto &a, auto &target) {
  auto &s = target.signature;
  a.fields(s.unit, s.position, s.function, s.result, s.parameters, s.origin,
           s.explicitOrigin, s.parameter, s.access, s.suppliers, s.fields,
           s.complete, target.owner, target.types, target.values);
}
} // namespace

void DependencyBodies::begin(const SemanticModel &model) {
  restored.clear();
  deferred = calling = borrowing = 0;
  prune(&model);
}

const DependencyBodies::Definition *
DependencyBodies::definition(HirFunctionInstanceId id) const {
  const auto it = restored.find(id);
  return it == restored.end() ? nullptr : &it->second;
}

std::string DependencyBodies::key(const Target &target,
                                  const SemanticModel &model) const {
  const auto &sig = target.signature;
  const auto *decl = model.findFunction(sig.function);
  if (!decl || !dependencies.contains(sig.unit) ||
      decl->sourceUnit != sig.unit || !decl->declaration || decl->definition ||
      !decl->declaration->body() || decl->declaration->name().generated ||
      decl->declaration->name().expansion ||
      decl->entryKind != ProgramEntryKind::None || decl->requiresUnsafe ||
      decl->neverReturns || decl->tracksCaller || decl->virtualMethod ||
      decl->overrideMethod || decl->declaration->isProceduralMacro() ||
      decl->linkage != LanguageLinkage::Gti || decl->declaration->isMacro() ||
      decl->parameterPack || !decl->callableParameters.empty() ||
      !sig.matchesBorrow(*decl) || sig.origin == BorrowOriginKind::Global ||
      (sig.result.kind == SemanticType::Reference &&
       sig.origin == BorrowOriginKind::None) ||
      (!supported(sig.result) && sig.result != SemanticType::Void) ||
      !std::ranges::all_of(sig.parameters, supported) ||
      decl->declaration->parameters().size() != sig.parameters.size() ||
      decl->ownerClass != target.owner.classId ||
      (target.closed() && (decl->returnType != sig.result ||
                           decl->parameterTypes != sig.parameters)) ||
      model.sourceDebugProfile() != SourceDebugProfile::None)
    return {};
  const auto &name = decl->declaration->name();
  if (name.position != sig.position)
    return {};
  Archive<false> a;
  transferTarget(a, target);
  a.fields(name.source, decl->qualifiedName);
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
  for (const auto &t : target.types)
    if (!type(type, t))
      return {};
  for (const auto &v : target.values)
    if (v.kind != CompileTimeValue::UInt64 || v.expression)
      return {};
  // A borrowed record can name fields outside the receiver. Require a
  // closed layout and bind every such projection to its current symbol.
  const auto record = [&](const SemanticType &owner, bool passive) {
    const auto *info = model.findClassType(owner.classId);
    if (!info || !type(type, owner) || !info->bases.empty() ||
        info->polymorphic)
      return false;
    for (const auto &field : info->fields) {
      if (!field.declaration)
        return false;
      const auto *binding = model.findBinding(*field.declaration);
      if (!binding || (passive && !isPassiveScalarValueType(binding->type)))
        return false;
      a.fields(field.declaration->name().position, binding->symbol,
               binding->type, binding->access);
    }
    return true;
  };
  if (decl->ownerClass && !record(target.owner, false))
    return {};
  const auto validReference = [&](const SemanticType &t) {
    return t.kind != SemanticType::Reference ||
           t.arguments.front().kind != SemanticType::Class ||
           record(t.arguments.front(), true);
  };
  if (!validReference(sig.result) ||
      !std::ranges::all_of(sig.parameters, validReference))
    return {};
  for (const auto &param : decl->declaration->parameters()) {
    const auto *binding = model.findBinding(param);
    if (!binding || param.hasDefault() || !binding->symbol)
      return {};
    a.fields(binding->symbol, binding->access, binding->type, binding->traits);
  }
  return std::move(a.output);
}

bool DependencyBodies::restore(HirFunctionInstance &fn,
                               const HirProgram &program,
                               const SemanticModel &model, Cursor &cursor,
                               const Enqueue &enqueue) {
  if (previous.empty() || !fn.source || !dependencies.contains(fn.sourceUnit))
    return false;
  try {
    const auto target = describe(fn, program);
    if (!target.signature.matchesBorrow(fn))
      return false;
    const auto id = key(target, model);
    const auto it = previous.find(id);
    if (it == previous.end())
      return false;
    Archive<true> a;
    const auto &record = it->second;
    a.input = record.bytes;
    a.model = &model;
    a.snapshot = model.analysisSeal().programSnapshot;
    a.placeSnapshot = cursor.domain.snapshot;
    a.localDomain = cursor.domain;
    Footprint ranges;
    ranges.transfer(a);
    Definition definition;
    auto &body = definition.body;
    std::vector<DefinedFailureOrigin> origins;
    a.fields(definition.effects, definition.mayRaise, origins, body);
    if (!a.input.empty() || body.kind != MirBodyKind::Function ||
        body.returnType != fn.returnType || body.placeDomain != cursor.domain ||
        ranges.bindings.count != fn.parameterTypes.size() ||
        ranges.values.count > maxBytes || ranges.statements.count > maxBytes)
      return false;
    ranges.bind(body, cursor);
    // Resolve every old index before touching discovery. Only the stable
    // target key crosses requests, never the producer's instance index.
    std::unordered_map<HirFunctionInstanceId, HirFunctionInstanceId> ids;
    for (const auto &edge : record.calls)
      ids.emplace(edge.original, 0);
    for (const auto &block : body.blocks)
      for (const auto &inst : block.instructions)
        if (inst.functionTarget && !ids.contains(*inst.functionTarget))
          return false;
    const auto instance = fn.id;
    if (!model.hasAnalyzedFunctionBody(*fn.source))
      ++deferred;
    fn.storedDefinition = true;
    fn.storedFailureOrigins = std::move(origins);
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
    // Enqueue may invalidate fn. This breadth-first replay also handles
    // mutual recursion through the lowerer's existing instance index.
    for (const auto &edge : record.calls)
      ids.at(edge.original) = enqueue(previous.at(edge.key).target, edge.site);
    for (auto &block : body.blocks)
      for (auto &inst : block.instructions)
        if (inst.functionTarget)
          inst.functionTarget = ids.at(*inst.functionTarget);
    calling += !record.calls.empty();
    borrowing += !body.loans.empty();
    restored.emplace(instance, std::move(definition));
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
  const auto identity = [&](const HirFunctionInstance &fn) -> std::string {
    if (!fn.source || !dependencies.contains(fn.sourceUnit))
      return {};
    const auto target = describe(fn, hir);
    return target.signature.matchesBorrow(fn) ? key(target, model)
                                              : std::string{};
  };
  for (const auto &fn : hir.functionInstances()) {
    if (!dependencies.contains(fn.sourceUnit))
      continue;
    try {
      const auto *def = mir.findFunctionInstance(fn.id);
      if (!def || def->definitionKind != MirDefinitionKind::Source ||
          (!fn.storedDefinition && !supportedBody(fn, def->body)))
        continue;
      auto id = identity(fn);
      if (id.empty())
        continue;
      Record row;
      if (fn.storedDefinition) {
        const auto it = previous.find(id);
        if (it == previous.end())
          continue;
        // Keep the original body and its local relocation table together.
        // Transitive edges are checked again against this generation's rows.
        row = it->second;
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
        std::unordered_set<HirFunctionInstanceId> discovered;
        for (const auto &value : fn.body.values) {
          if (!value.functionTarget ||
              !discovered.insert(*value.functionTarget).second)
            continue;
          const auto callee = *value.functionTarget;
          auto target = identity(hir.functionInstances()[callee - 1]);
          if (target.empty()) {
            exact = false;
            break;
          }
          row.calls.push_back({callee, std::move(target),
                               callSite(*exprAs<Call>(value.source))});
        }
        for (const auto &block : def->body.blocks)
          for (const auto &inst : block.instructions)
            if (inst.functionTarget &&
                !discovered.contains(*inst.functionTarget))
              exact = false;
        if (!exact)
          continue;
        Archive<false> a;
        a.snapshot = model.analysisSeal().programSnapshot;
        a.placeSnapshot = fn.body.placeDomain.snapshot;
        a.localDomain = fn.body.placeDomain;
        ranges.transfer(a);
        std::vector<DefinedFailureOrigin> origins;
        for (const auto &value : fn.body.values)
          for (const auto &origin : value.definedFailure.localOrigins)
            origins.push_back(origin);
        a.fields(def->effectSummary, def->mayRaiseDefinedFailure, origins,
                 def->body);
        row.bytes = std::move(a.output);
      }
      if (count >= maxRows)
        break;
      Archive<false> encoded;
      encoded.fields(id, row.bytes);
      encoded.number(row.calls.size());
      for (auto &edge : row.calls)
        encoded.fields(edge.original, edge.key, edge.site);
      if (rows.output.size() + encoded.output.size() > maxBytes)
        continue;
      rows.output += encoded.output;
      ++count;
    } catch (const BadArchive &) {
      continue;
    }
  }
  return count ? std::move(rows.output) : std::string{};
}

// Delete the reverse closure of every missing or changed target. Do this
// once before scheduling primaries and again with the current semantic model
// before concrete discovery. Cycles survive only as complete components.
void DependencyBodies::prune(const SemanticModel *model) {
  using Key = const std::string *;
  std::unordered_map<Key, std::vector<Key>> callers;
  std::unordered_set<Key> invalid;
  std::vector<Key> work;
  const auto invalidate = [&](Key id) {
    if (invalid.insert(id).second)
      work.push_back(id);
  };
  for (const auto &[id, row] : previous) {
    if (!dependencies.contains(row.target.signature.unit) ||
        (model && key(row.target, *model) != id))
      invalidate(&id);
    for (const auto &edge : row.calls) {
      const auto it = previous.find(edge.key);
      if (it == previous.end())
        invalidate(&id);
      else
        callers[&it->first].push_back(&id);
    }
  }
  while (!work.empty()) {
    const auto id = work.back();
    work.pop_back();
    if (const auto it = callers.find(id); it != callers.end())
      for (const auto caller : it->second)
        invalidate(caller);
  }
  std::erase_if(previous,
                [&](const auto &row) { return invalid.contains(&row.first); });
}

void DependencyBodies::load(std::string_view bytes) {
  if (!bytes.starts_with(magic) || bytes.size() > maxBytes)
    return;
  Archive<true> rows;
  rows.input = bytes.substr(magic.size());
  try {
    while (!rows.input.empty()) {
      std::string id;
      Record row;
      rows.fields(id, row.bytes);
      Archive<true> prefix;
      prefix.input = id;
      prefix.budget = rows.budget;
      transferTarget(prefix, row.target);
      rows.budget = prefix.budget;
      const auto count = rows.number();
      if (count > maxRows)
        throw BadArchive{};
      rows.charge(count, sizeof(Edge));
      row.calls.resize(count);
      std::unordered_set<HirFunctionInstanceId> seen;
      for (auto &edge : row.calls) {
        rows.fields(edge.original, edge.key, edge.site);
        if (!edge.original || !seen.insert(edge.original).second)
          throw BadArchive{};
      }
      if (id.empty() || row.bytes.empty() || previous.size() >= maxRows ||
          !previous.emplace(std::move(id), std::move(row)).second)
        throw BadArchive{};
    }
    prune(nullptr);
    for (const auto &[id, row] : previous)
      if (row.target.closed())
        contracts.candidates.emplace(row.target.signature.function,
                                     row.target.signature);
  } catch (const BadArchive &) {
    previous.clear();
    contracts.candidates.clear();
  }
}
} // namespace lang
