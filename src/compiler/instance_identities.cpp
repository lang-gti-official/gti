#include "gti/instance_identities.h"
#include "gti/compiled_interface_names.h"
#include "gti/hir.h"
#include "gti/persistent_declaration.h"
#include <algorithm>
#include <filesystem>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/BLAKE3.h>
#include <map>
#include <set>

namespace lang {
namespace {
struct Unavailable {};
// Every atom is length framed. Numeric tags belong to this compiler-private
// schema, never to a declaration's allocation order.
struct Recipe {
  std::string bytes;
  void add(std::string_view s) {
    if (s.size() > 65536 || bytes.size() + s.size() > 1024 * 1024)
      throw Unavailable{};
    bytes += std::to_string(s.size());
    bytes += ':';
    bytes += s;
  }
  void number(std::uint64_t n) { add(std::to_string(n)); }
  std::string finish() const {
    return llvm::toHex(llvm::BLAKE3::hash(llvm::arrayRefFromStringRef(bytes)),
                       true);
  }
};

template <class Function, class Fields, class Conditions>
void addBorrowContract(Recipe &r, const Function *f, Fields fields,
                       Conditions conditions) {
  auto origins = [&](const auto &list) {
    r.number(list.size());
    for (const auto &mapping : list) {
      if (mapping.globalRoot || (mapping.origin != BorrowOriginKind::Argument &&
                                 mapping.origin != BorrowOriginKind::Receiver))
        throw Unavailable{};
      r.number(unsigned(mapping.origin));
      r.number(mapping.parameter);
      r.number(unsigned(mapping.access));
      fields(mapping.resultFields);
      fields(mapping.sourceFields);
      conditions(mapping.resultConditions);
      conditions(mapping.sourceConditions);
    }
  };
  r.number(unsigned(f->returnBorrowOrigin));
  r.number(f->explicitReturnBorrowOrigin);
  r.number(f->returnBorrowParameter);
  r.number(unsigned(f->returnBorrowAccess));
  r.number(f->returnBorrowParameters.size());
  for (auto formal : f->returnBorrowParameters)
    r.number(formal);
  origins(f->returnBorrowFields);
  r.number(f->completeReturnBorrow.has_value());
  if (const auto &summary = f->completeReturnBorrow) {
    origins(summary->dependencies);
    r.number(summary->possibleAlternatives.size());
    for (const auto &alternative : summary->possibleAlternatives)
      conditions(alternative.conditions);
  }
}

enum class Kind {
  Class,
  Function,
  Constructor,
  Destructor,
  Lambda,
  Fields,
  Statics,
  Module,
  Enum
};
struct Item {
  Kind kind;
  std::size_t id;
  bool operator==(const Item &) const = default;
};
struct Creator {
  Item parent;
  std::size_t ordinal;
};
struct Slot {
  std::string key;
  bool started = false;
};

class Identities {
  const SemanticModel &model;
  const HirProgram &hir;
  std::map<SourceUnitId, PersistentDeclarationOwner> owners;
  std::string localOwner;
  std::map<HirLambdaId, Creator> creators;
  std::map<LambdaId, std::vector<const HirLambda *>> lambdaTypes;
  std::map<std::pair<Kind, std::size_t>, Slot> slots;
  unsigned depth = 0;
  bool captureLayout = false;

  void record(const HirBody &body, Item parent) {
    // Rank distinct written lambdas within this creator. Multiple expansions
    // of a single HIR lambda retain one ordinal. Offsets are never encoded.
    std::vector<const HirLambda *> written;
    std::set<HirLambdaId> seen;
    for (const auto &v : body.values)
      if (v.kind == HirValueKind::Lambda && v.lambdaTarget &&
          seen.insert(*v.lambdaTarget).second)
        if (auto *l = hir.findLambda(*v.lambdaTarget); l && l->source)
          written.push_back(l);
    std::stable_sort(written.begin(), written.end(), [](auto a, auto b) {
      return a->source->bracket().position < b->source->bracket().position;
    });
    std::size_t ordinal = 0;
    for (auto *l : written) {
      auto [it, inserted] =
          creators.try_emplace(l->id, Creator{parent, ++ordinal});
      if (!inserted && it->second.parent != parent)
        it->second.ordinal = 0;
    }
  }
  void owner(Recipe &r, SourceUnitId id, bool local) const {
    auto it = owners.find(id);
    if (it == owners.end()) {
      if (!owners.empty() || id != 0)
        throw Unavailable{};
      r.add("direct");
      r.add("unit");
      r.add("");
      r.add("");
      return;
    }
    const auto &o = it->second;
    if (o.package.empty() || o.target.empty() || o.module.empty() ||
        (local && o.unit.empty()))
      throw Unavailable{};
    r.add(o.package == localOwner ? "@self" : o.package);
    r.add(o.target);
    r.add(o.module);
    r.add(local ? o.unit : std::string_view{});
  }
  // A declaration pattern disambiguates f<T>(T, int) from f<T>(int, T)
  // even when both would have concrete parameter types (int, int). Bind by
  // position in the enclosing class or callable, never by snapshot ID.
  struct Binders {
    const std::vector<GenericParameterInfo> *outer, *inner;
    void write(Recipe &r, GenericParameterId id) const {
      for (const auto *params : {outer, inner})
        if (params)
          for (std::size_t i = 0; i < params->size(); ++i)
            if ((*params)[i].id == id && id) {
              r.number(params == inner);
              r.number(i);
              return;
            }
      throw Unavailable{};
    }
  };
  void expression(Recipe &r, const GenericValueExpression &e,
                  const Binders &b) {
    Depth guard(depth);
    r.number(e.kind);
    switch (e.kind) {
    case GenericValueExpression::UInt64:
      r.number(e.value);
      break;
    case GenericValueExpression::Parameter:
      b.write(r, e.parameterId);
      break;
    case GenericValueExpression::Binary:
      if (!e.left || !e.right)
        throw Unavailable{};
      r.number(static_cast<unsigned>(e.token.kind));
      expression(r, *e.left, b);
      expression(r, *e.right, b);
      break;
    }
  }
  void values(Recipe &r, const std::vector<CompileTimeValue> &args,
              const Binders *b = nullptr) {
    r.number(args.size());
    for (const auto &v : args) {
      if (b && v.expression) {
        r.add("expression");
        expression(r, *v.expression, *b);
      } else if (b && v.kind == CompileTimeValue::Parameter) {
        r.add("parameter");
        b->write(r, v.parameterId);
      } else if (v.kind == CompileTimeValue::UInt64 && !v.expression &&
                 !v.parameterId) {
        r.add("value");
        r.number(v.value);
      } else
        throw Unavailable{};
    }
  }
  void pattern(Recipe &r, ClassId owner,
               const std::vector<GenericParameterInfo> &params,
               const std::vector<SemanticType> &arguments) {
    const auto *c = owner ? model.findClassType(owner) : nullptr;
    if (owner && !c)
      throw Unavailable{};
    const Binders b{c ? &c->genericParameters : nullptr, &params};
    types(r, arguments, &b);
  }
  void shape(Recipe &r, const std::vector<GenericParameterInfo> &params) {
    r.number(params.size());
    for (auto &v : params) {
      r.number(v.value);
      r.number(v.pack);
    }
  }
  void nominal(Recipe &r, ClassId id) {
    auto *c = model.findClassType(id);
    if (!c)
      throw Unavailable{};
    owner(r, c->sourceUnit, false);
    r.add(c->qualifiedName);
    shape(r, c->genericParameters);
    r.number(c->exactSpecializationPrimary != 0);
    if (c->exactSpecializationPrimary) {
      types(r, c->exactTypeArguments);
      values(r, c->exactValueArguments);
    }
  }
  void function(Recipe &r, const FunctionInfo &f) {
    owner(r, f.sourceUnit, f.internalLinkage);
    r.add(f.qualifiedName);
    pattern(r, f.ownerClass, f.genericParameters, f.parameterTypes);
    r.number(f.staticMember);
    r.number(f.parameterPack);
    shape(r, f.genericParameters);
    if (!f.declaration)
      throw Unavailable{};
    r.number(static_cast<unsigned>(f.declaration->receiverMutability()));
    const auto &op = f.declaration->operatorName();
    r.number(op ? 1 + static_cast<unsigned>(op->kind) : 0);
  }
  struct Depth {
    unsigned &n;
    explicit Depth(unsigned &n) : n(n) {
      if (n >= 128)
        throw Unavailable{};
      ++n;
    }
    ~Depth() { --n; }
  };
  void type(Recipe &r, const SemanticType &t, const Binders *b = nullptr) {
    Depth guard(depth);
    if (t.isAssociatedTypeProjection()) {
      const auto *p = model.findProtocolConcept(t.projectionConcept);
      if (!b || !p || t.projectionMember >= p->associatedTypes.size())
        throw Unavailable{};
      r.add("projection");
      r.add(p->qualifiedName);
      r.add(p->associatedTypes[t.projectionMember]);
      types(r, t.arguments, b);
      return;
    }
    r.number(t.kind);
    r.number(static_cast<unsigned>(t.nativeCScalar));
    switch (t.kind) {
    case SemanticType::Unknown:
    case SemanticType::TypeName:
      throw Unavailable{};
    case SemanticType::TypeParameter:
      if (!b)
        throw Unavailable{};
      b->write(r, t.genericParameterId);
      break;
    case SemanticType::Class:
      nominal(r, t.classId);
      break;
    case SemanticType::Enum: {
      const auto *e = model.findEnumType(t.enumId);
      if (!e)
        throw Unavailable{};
      owner(r, e->sourceUnit, false);
      r.add(e->qualifiedName);
      shape(r, e->genericParameters);
      break;
    }
    case SemanticType::Lambda: {
      auto found = lambdaTypes.find(t.lambdaId);
      if (found == lambdaTypes.end())
        throw Unavailable{};
      const HirLambda *match = nullptr;
      for (auto *l : found->second)
        if (l->type == t) {
          if (match)
            throw Unavailable{};
          match = l;
        }
      if (!match)
        throw Unavailable{};
      r.add(key({Kind::Lambda, match->id}));
      return;
    }
    case SemanticType::FunctionItem: {
      const auto *f = model.findFunction(t.functionId);
      if (!f)
        throw Unavailable{};
      function(r, *f);
      if (f->ownerClass)
        nominal(r, f->ownerClass);
      break;
    }
    case SemanticType::TypePack:
      r.number(t.concretePack);
      if (!t.concretePack) {
        if (!b)
          throw Unavailable{};
        b->write(r, t.genericParameterId);
      }
      break;
    case SemanticType::Array:
      r.number(t.arrayLengthParameterId != 0);
      if (t.arrayLengthParameterId) {
        if (!b)
          throw Unavailable{};
        b->write(r, t.arrayLengthParameterId);
      } else
        r.number(t.arrayLength);
      break;
    case SemanticType::Reference:
      r.number(static_cast<unsigned>(t.referenceAccess));
      break;
    case SemanticType::RawPointer:
      r.number(static_cast<unsigned>(t.pointerAccess));
      break;
    case SemanticType::FunctionSignature:
      r.number(static_cast<unsigned>(t.signatureReceiver));
      break;
    case SemanticType::Void:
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
    case SemanticType::StringView:
    case SemanticType::CString:
    case SemanticType::NullPtr:
    case SemanticType::UniqueOwner:
    case SemanticType::SharedPointer:
    case SemanticType::Function:
    case SemanticType::NativeFunction:
      break;
    }
    types(r, t.arguments, b);
    values(r, t.valueArguments, b);
  }
  void types(Recipe &r, const std::vector<SemanticType> &ts,
             const Binders *b = nullptr) {
    r.number(ts.size());
    for (const auto &t : ts)
      type(r, t, b);
  }
  const std::string &key(Item item) {
    Depth guard(depth);
    if (item.kind == Kind::Class && item.id > hir.classInstances().size())
      throw Unavailable{};
    auto &slot = slots[{item.kind, item.id}];
    if (slot.started) {
      if (slot.key.empty())
        throw Unavailable{};
      return slot.key;
    }
    slot.started = true;
    Recipe r;
    r.add("gti-instance-1");
    r.number(static_cast<unsigned>(item.kind));
    auto index = item.id - 1;
    if (!item.id && item.kind != Kind::Module)
      throw Unavailable{};
    switch (item.kind) {
    case Kind::Class: {
      const auto &c = hir.classInstances().at(index);
      nominal(r, c.declaration);
      types(r, c.typeArguments);
      values(r, c.valueArguments);
      break;
    }
    case Kind::Enum:
      type(r, hir.enumDeclarations().at(index).type);
      break;
    case Kind::Function: {
      const auto &f = hir.functionInstances().at(index);
      auto *info = model.findFunction(f.declaration);
      if (!info)
        throw Unavailable{};
      function(r, *info);
      r.number(f.owner.has_value());
      if (f.owner)
        r.add(key({Kind::Class, *f.owner}));
      types(r, f.parameterTypes);
      types(r, f.typeArguments);
      values(r, f.valueArguments);
      if (info->declaration->operatorName() &&
          info->declaration->operatorName()->kind ==
              OverloadedOperator::Conversion)
        type(r, f.returnType);
      break;
    }
    case Kind::Constructor: {
      const auto &c = hir.constructorInstances().at(index);
      r.add(key({Kind::Class, c.owner}));
      r.number(c.generatedDefault);
      r.number(c.source != nullptr);
      if (c.source) {
        auto *info = model.findConstructor(*c.source);
        if (!info)
          throw Unavailable{};
        r.number(static_cast<unsigned>(info->kind));
        shape(r, info->genericParameters);
        pattern(r, info->owner, info->genericParameters, info->parameterTypes);
      }
      types(r, c.parameterTypes);
      types(r, c.typeArguments);
      values(r, c.valueArguments);
      break;
    }
    case Kind::Destructor:
      r.add(key({Kind::Class, hir.destructorInstances().at(index).owner}));
      break;
    case Kind::Lambda: {
      const auto &l = hir.lambdaInstances().at(index);
      auto it = creators.find(l.id);
      if (it == creators.end() || !it->second.ordinal)
        throw Unavailable{};
      r.add(key(it->second.parent));
      r.number(it->second.ordinal);
      types(r, l.parameterTypes);
      const auto &context = l.type.lambdaContext.arguments();
      types(r, context.classTypes);
      types(r, context.functionTypes);
      values(r, context.classValues);
      values(r, context.functionValues);
      if (captureLayout) {
        r.number(l.lifecycleBoundBorrowCarrier);
        r.number(l.captures.size());
        for (const auto &capture : l.captures) {
          r.number(static_cast<unsigned>(capture.mode));
          type(r, capture.type);
        }
      }
      break;
    }
    case Kind::Fields:
    case Kind::Statics:
      r.add(key({Kind::Class, item.id}));
      break;
    case Kind::Module:
      owner(r, model.analysisSeal().sourceGraph.entry, true);
      break;
    }
    slot.key = r.finish();
    return slot.key;
  }
  std::vector<std::string> collect(Kind kind, std::size_t count) {
    std::vector<std::string> keys(count);
    std::map<std::string, std::size_t> seen;
    for (std::size_t i = 0; i < count; ++i) {
      try {
        auto &id = key({kind, i + 1});
        auto [it, inserted] = seen.emplace(id, i);
        if (inserted)
          keys[i] = id;
        else
          keys[it->second].clear();
      } catch (const Unavailable &) { /* No partial identity. */
      }
    }
    return keys;
  }

public:
  Identities(const SemanticModel &m, const HirProgram &h,
             bool discoverLambdas = true)
      : model(m), hir(h) {
    const auto &graph = model.analysisSeal().sourceGraph;
    std::filesystem::path entry;
    for (auto &u : graph.units)
      if (u.entry)
        entry = u.path;
    for (auto &u : graph.units) {
      auto &o = owners[u.id];
      o.module = u.moduleName;
      if (u.standardLibraryName || u.prelude) {
        o.package = "std";
        o.target = "stdlib";
        o.unit = u.standardLibraryName.value_or("prelude");
        if (o.module.empty())
          o.module = o.unit;
      } else if (u.packageIdentity) {
        o.package = *u.packageIdentity;
        o.unit = u.packageRelativePath.value_or("");
        o.target = u.entry && o.module.empty() ? o.unit : "library";
      } else {
        o.package = "direct";
        o.target = entry.filename().generic_string();
        auto rel = std::filesystem::path(u.path).lexically_relative(
            entry.parent_path());
        if (!rel.is_absolute() && !rel.empty() && *rel.begin() != "..")
          o.unit = rel.generic_string();
      }
      if (o.module.empty())
        o.module = o.unit;
    }
    if (!discoverLambdas)
      return;
    for (auto &f : h.functionInstances())
      record(f.body, {Kind::Function, f.id});
    for (auto &c : h.constructorInstances())
      record(c.body, {Kind::Constructor, c.id});
    for (auto &d : h.destructorInstances())
      record(d.body, {Kind::Destructor, d.id});
    for (auto &c : h.classInstances()) {
      record(c.fieldInitializers, {Kind::Fields, c.id});
      record(c.staticFieldInitializers, {Kind::Statics, c.id});
    }
    for (auto &l : h.lambdaInstances()) {
      lambdaTypes[l.declaration].push_back(&l);
      record(l.body, {Kind::Lambda, l.id});
    }
    record(h.module(), {Kind::Module, graph.entry});
  }
  // The archive may be mounted at a private virtual path in a consumer. Its
  // own owner is supplied by the authenticated enclosing key.
  bool enterPackage(SourceUnitId unit) {
    auto it = owners.find(unit);
    if (it == owners.end())
      return false;
    if (localOwner != it->second.package) {
      slots.clear();
      localOwner = it->second.package;
    }
    return true;
  }
  std::string lifecycleKey(std::string_view package, Kind kind, std::size_t id,
                           HirClassInstanceId classId, SourceUnitId unit,
                           bool requiresUnsafe) {
    const auto &classes = hir.classInstances();
    const auto *type =
        classId && classId <= classes.size() ? &classes[classId - 1] : nullptr;
    if (!type || type->compilerCapability != CompilerCapabilityTypeKind::None ||
        type->polymorphic || type->abstract || type->inactiveDropPointerField ||
        type->lifecycleBoundBorrowCarrier)
      return {};
    try {
      if (!enterPackage(unit))
        return {};
      Recipe r;
      r.add("gti-checked-lifecycle-1");
      r.add(package);
      r.add(key({kind, id}));
      r.number(requiresUnsafe);
      return std::string(compiledModuleFunctionPrefix) + r.finish();
    } catch (const Unavailable &) {
      return {};
    }
  }
  std::string constructorKey(std::string_view package, std::size_t id) {
    const auto *c = hir.findConstructorInstance(id);
    if (!c || !c->source || !c->source->body() || c->generatedDefault ||
        c->source->name().generated ||
        c->codegenAttributes != FunctionCodegenAttributes{} ||
        c->borrowOrigin != BorrowOriginKind::None ||
        !c->borrowParameters.empty() || c->completeBorrow)
      return {};
    // A later construction may yet record what this declaration borrows.
    const auto *info = model.findConstructor(*c->source);
    if (!info || info->borrowParameter || !info->borrowParameters.empty() ||
        info->completeBorrow)
      return {};
    return lifecycleKey(package, Kind::Constructor, id, c->owner, c->sourceUnit,
                        c->requiresUnsafe);
  }
  std::string destructorKey(std::string_view package, std::size_t id) {
    const auto *d = hir.findDestructorInstance(id);
    if (!d || !d->source || !d->source->body() || d->source->name().generated ||
        d->codegenAttributes != FunctionCodegenAttributes{})
      return {};
    return lifecycleKey(package, Kind::Destructor, id, d->owner, d->sourceUnit,
                        false);
  }
  std::string packageKey(std::string_view package, std::size_t id) {
    const auto *f = hir.findFunctionInstance(id);
    // A call may retain only what the current declaration can describe.
    // Hash the checked producer contract and require an exact reconstruction
    // before body demand. Unknown owner witnesses stay on the source path.
    if (!f || !f->source || !f->source->body() || f->source->name().generated ||
        // MIR verification needs the source body of an annotated definition.
        f->codegenAttributes != FunctionCodegenAttributes{} ||
        f->linkage != LanguageLinkage::Gti || f->virtualMethod ||
        f->overrideMethod || f->pureVirtual || f->proceduralFunction ||
        f->entryKind != ProgramEntryKind::None || f->threadConfinedCallback ||
        f->cThreadOperation != CThreadRuntimeOperation::None ||
        f->processMemoryOperation != ProcessMemoryRuntimeOperation::None ||
        !f->callableParameters.empty() || !f->publishedTextFields.empty() ||
        f->dependentTextReturn ||
        f->returnBorrowOrigin == BorrowOriginKind::Global ||
        f->returnBorrowPlace || f->restoresReferenceResult ||
        !f->restoredBorrowFields.empty() || f->ownedPointeeProjection)
      return {};
    auto *info = model.findFunction(f->declaration);
    if (!info || !info->rawBorrowContracts.empty() ||
        info->returnedTextReference || info->requiresCThreadRuntime)
      return {};
    try {
      if (!enterPackage(f->sourceUnit))
        return {};
      Recipe r;
      r.add("gti-checked-entry-effects-3");
      r.add(package);
      r.add(key({Kind::Function, id}));
      type(r, f->returnType);
      r.number(f->staticMember);
      r.number(f->requiresUnsafe);
      r.number(f->tracksCaller);
      r.number(f->neverReturns);
      // Resolve field and alternative paths by their declarations, never by
      // the producer's snapshot-local symbol IDs. Ordered paths, alternative
      // suppliers and access modes are all part of the promise.
      auto fields = [&](const auto &path) {
        r.number(path.size());
        for (auto field : path) {
          const auto *s = model.database().findSymbol(field);
          if (!s || s->kind != SymbolKind::Field || s->generated ||
              s->qualifiedName.empty() || s->expansion)
            throw Unavailable{};
          owner(r, s->sourceUnit, false);
          r.add(s->qualifiedName);
          r.number(s->nameSpan.start);
        }
      };
      auto conditions = [&](const auto &list) {
        r.number(list.size());
        for (const auto &condition : list) {
          fields(condition.subobject);
          type(r, condition.enumeration);
          r.number(condition.variant);
        }
      };
      addBorrowContract(r, f, fields, conditions);
      return std::string(compiledModuleFunctionPrefix) + r.finish();
    } catch (const Unavailable &) {
      return {};
    }
  }
  std::vector<std::string> classShapes() {
    captureLayout = true;
    return collect(Kind::Class, hir.classInstances().size());
  }
  std::vector<std::string> payloadEnumShapes() {
    captureLayout = true;
    std::vector<std::string> shapes(hir.enumDeclarations().size());
    for (std::size_t i = 0; i < shapes.size(); ++i) {
      const auto &row = hir.enumDeclarations()[i];
      if (!row.payload)
        continue;
      try {
        Recipe r;
        r.add("gti-payload-enum-1");
        type(r, row.type);
        type(r, row.underlyingType);
        r.number(row.requiresActiveCleanup);
        r.number(row.enumerators.size());
        for (const auto &enumerator : row.enumerators) {
          r.number(enumerator.variantIndex);
          types(r, enumerator.payloadTypes);
          for (const auto &flags : {enumerator.payloadRequiresActiveCleanup,
                                    enumerator.payloadStaticText}) {
            r.number(flags.size());
            for (const bool flag : flags)
              r.number(flag);
          }
        }
        shapes[i] = r.finish();
      } catch (const Unavailable &) {
      }
    }
    return shapes;
  }
  PersistentInstanceIdentities build() {
    return {collect(Kind::Class, hir.classInstances().size()),
            collect(Kind::Function, hir.functionInstances().size()),
            collect(Kind::Constructor, hir.constructorInstances().size()),
            collect(Kind::Destructor, hir.destructorInstances().size()),
            collect(Kind::Lambda, hir.lambdaInstances().size()),
            collect(Kind::Enum, hir.enumDeclarations().size())};
  }
};
} // namespace
PersistentInstanceIdentities
persistentInstanceIdentities(const SemanticModel &m, const HirProgram &h) {
  return Identities(m, h).build();
}
std::vector<std::string> applicationClassShapes(const SemanticModel &m,
                                                const HirProgram &h) {
  return Identities(m, h).classShapes();
}
std::vector<std::string> applicationEnumShapes(const SemanticModel &m,
                                               const HirProgram &h) {
  return Identities(m, h).payloadEnumShapes();
}
std::string packageBorrowContract(const FunctionInfo &f) {
  // At declaration time there is no instance environment in which to
  // identify field projections or enum alternatives. Leave those bodies
  // to semantics and match their concrete proof at HIR demand instead.
  if (f.returnBorrowOrigin == BorrowOriginKind::Global || f.returnBorrowPlace ||
      f.restoresReferenceResult || !f.restoredBorrowFields.empty() ||
      f.ownedPointeeProjection || f.returnedTextReference ||
      f.dependentTextReturn || !f.publishedTextFields.empty() ||
      !f.rawBorrowContracts.empty())
    return {};
  try {
    Recipe r;
    r.add("package-borrow-contract-1");
    auto empty = [](const auto &path) {
      if (!path.empty())
        throw Unavailable{};
    };
    addBorrowContract(r, &f, empty, empty);
    return r.finish();
  } catch (const Unavailable &) {
    return {};
  }
}

std::string packageStorageKey(const SourceGraph &graph, const SymbolRecord &s) {
  // Only named storage can be shared. The application owns the plan that
  // initializes it and cleans it up. Objects that share storage were compiled
  // from the same sources, and so agree on its type.
  const auto *unit = graph.findUnit(s.sourceUnit);
  if (!unit || graph.isCompilerTrusted(s.sourceUnit) ||
      !unit->packageIdentity || !unit->packageRelativePath ||
      s.kind != SymbolKind::GlobalVariable || s.generated || s.expansion ||
      s.internalLinkage || s.staticMember || s.qualifiedName.empty())
    return {};
  try {
    Recipe r;
    r.add("checked-package-storage-2");
    r.add(*unit->packageIdentity);
    r.add(*unit->packageRelativePath);
    r.add(s.qualifiedName);
    r.number(s.nameSpan.start);
    return std::string(compiledModuleDataPrefix) + r.finish();
  } catch (const Unavailable &) {
    return {};
  }
}

struct PackageInstanceKeys::Impl : Identities {
  Impl(const SemanticModel &m, const HirProgram &h) : Identities(m, h, false) {}
};
PackageInstanceKeys::PackageInstanceKeys(const SemanticModel &m,
                                         const HirProgram &h)
    : impl(std::make_unique<Impl>(m, h)) {}
PackageInstanceKeys::~PackageInstanceKeys() = default;
std::string PackageInstanceKeys::symbol(std::string_view package,
                                        std::size_t id) {
  return impl->packageKey(package, id);
}
std::string PackageInstanceKeys::constructor(std::string_view package,
                                             std::size_t id) {
  return impl->constructorKey(package, id);
}
std::string PackageInstanceKeys::destructor(std::string_view package,
                                            std::size_t id) {
  return impl->destructorKey(package, id);
}
} // namespace lang
