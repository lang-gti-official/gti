#include "gti/instance_identities.h"
#include "gti/application_functions.h"
#include "gti/compiled_interface_names.h"
#include "gti/hir.h"
#include "gti/mir.h"
#include "gti/persistent_declaration.h"
#include <algorithm>
#include <filesystem>
#include <limits>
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
  std::map<SourceUnitId, std::string> paths;
  std::string localOwner;
  std::map<HirLambdaId, Creator> creators;
  std::map<LambdaId, std::vector<HirLambdaId>> lambdaTypes;
  std::map<std::pair<Kind, std::size_t>, Slot> slots;
  // The lambdas that each body makes, in order, and what they are called.
  std::map<std::pair<Kind, std::size_t>, std::vector<HirLambdaId>> made;
  std::map<std::pair<Kind, std::size_t>, std::vector<std::size_t>> numbers;
  std::map<std::pair<Kind, std::size_t>, Slot> plainSlots;
  unsigned depth = 0;
  bool captureLayout = false;

  void record(const HirBody &body, Item parent) {
    // Number the written lambdas in the order that this body creates them. A
    // lambda that is expanded several times keeps one number. Their offsets do
    // not order them: those of a macro's output and those of the file that uses
    // it are unrelated, and any edit moves them.
    std::set<HirLambdaId> seen;
    std::vector<HirLambdaId> lambdas;
    for (const auto &v : body.values) {
      if (v.kind != HirValueKind::Lambda || !v.lambdaTarget ||
          !seen.insert(*v.lambdaTarget).second)
        continue;
      const auto *l = hir.findLambda(*v.lambdaTarget);
      if (!l || !l->source)
        continue;
      lambdas.push_back(l->id);
      auto [it, inserted] =
          creators.try_emplace(l->id, Creator{parent, lambdas.size()});
      if (!inserted && it->second.parent != parent)
        it->second.ordinal = 0;
    }
    if (!lambdas.empty())
      made[{parent.kind, parent.id}] = std::move(lambdas);
  }
  // What the last build called a lambda that is only declared here, because
  // the function that it is written in is not checked.
  const CheckedLambda *declared(const HirLambda &lambda) const {
    const auto *info = lambda.source ? nullptr : hir.lambdaCheck(lambda.id);
    return info ? info->kept.get() : nullptr;
  }
  // A further specialization of a lambda shares the closure of the first, and
  // differs from it in the types of its parameters.
  const Creator &creatorOf(const HirLambda &lambda) const {
    const auto found = creators.find(lambda.environment.value_or(lambda.id));
    if (found == creators.end() || !found->second.ordinal)
      throw Unavailable{};
    return found->second;
  }
  std::size_t numberOf(const Creator &creator) {
    const auto *names = model.analysisSeal().lambdaNames.get();
    if (!names)
      return creator.ordinal;
    const std::pair body(creator.parent.kind, creator.parent.id);
    auto found = numbers.find(body);
    if (found == numbers.end()) {
      const auto last = names->bodies.find(plainKey(creator.parent));
      std::vector<std::uint64_t> codes;
      for (const auto id : made.at(body))
        codes.push_back(hir.findLambda(id)->code);
      static constexpr std::span<const LambdaNames::Row> none;
      found = numbers
                  .emplace(body, keepLambdaNames(last == names->bodies.end()
                                                     ? none
                                                     : std::span(last->second),
                                                 codes))
                  .first;
    }
    return found->second.at(creator.ordinal - 1);
  }
  // As `persistentInstanceIdentities` gives it, whatever is asked for now.
  std::string plainKey(Item item) {
    struct Plain {
      Identities &ids;
      std::string owner = std::exchange(ids.localOwner, {});
      bool layout = std::exchange(ids.captureLayout, false);
      bool swapped = !owner.empty() || layout;
      explicit Plain(Identities &ids) : ids(ids) {
        if (swapped)
          std::swap(ids.slots, ids.plainSlots);
      }
      ~Plain() {
        if (swapped)
          std::swap(ids.slots, ids.plainSlots);
        ids.localOwner = std::move(owner);
        ids.captureLayout = layout;
      }
    } plain(*this);
    return key(item);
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
      for (const auto id : found->second)
        if (const auto *l = hir.findLambda(id); l && l->type == t) {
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
      if (captureLayout) {
        r.add(plainKey(item));
        r.number(l.lifecycleBoundBorrowCarrier);
        r.number(l.captures.size());
        for (const auto &capture : l.captures) {
          r.number(static_cast<unsigned>(capture.mode));
          type(r, capture.type);
        }
        break;
      }
      if (const auto *row = declared(l))
        return slot.key = row->identity;
      const auto &creator = creatorOf(l);
      r.add(key(creator.parent));
      r.number(numberOf(creator));
      types(r, l.parameterTypes);
      const auto &context = l.type.lambdaContext.arguments();
      types(r, context.classTypes);
      types(r, context.functionTypes);
      values(r, context.classValues);
      values(r, context.functionValues);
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
      paths[u.id] = u.path;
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
      learn({Kind::Function, f.id});
    for (auto &c : h.constructorInstances())
      learn({Kind::Constructor, c.id});
    for (auto &d : h.destructorInstances())
      learn({Kind::Destructor, d.id});
    for (auto &c : h.classInstances()) {
      learn({Kind::Fields, c.id});
      learn({Kind::Statics, c.id});
    }
    for (auto &l : h.lambdaInstances())
      learn({Kind::Lambda, l.id});
    learn({Kind::Module, graph.entry});
  }
  // A body of the program is complete, and with it the names of the lambdas
  // that it creates.
  void learn(Item item) {
    const auto index = item.id - 1;
    switch (item.kind) {
    case Kind::Function:
      return record(hir.functionInstances().at(index).body, item);
    case Kind::Constructor:
      return record(hir.constructorInstances().at(index).body, item);
    case Kind::Destructor:
      return record(hir.destructorInstances().at(index).body, item);
    case Kind::Fields:
      return record(hir.classInstances().at(index).fieldInitializers, item);
    case Kind::Statics:
      return record(hir.classInstances().at(index).staticFieldInitializers,
                    item);
    case Kind::Lambda: {
      const auto &lambda = hir.lambdaInstances().at(index);
      if (!lambda.source && !declared(lambda))
        return; // It is still being lowered.
      lambdaTypes[lambda.declaration].push_back(lambda.id);
      return record(lambda.body, item);
    }
    case Kind::Module:
      return record(hir.module(), item);
    default:
      return;
    }
  }
  // The declaration and layout of every lambda that these types name. A type
  // names a lambda by where it is written, so that an edit of the function it
  // is written in keeps the name and may change the rest.
  void
  lambdaShapes(Recipe &r,
               std::initializer_list<const std::vector<SemanticType> *> lists) {
    std::set<HirLambdaId> seen;
    for (const auto *list : lists)
      for (const auto &type : *list)
        lambdaShapes(r, type, seen);
    r.number(seen.size());
  }
  std::string lambdaKey(std::size_t id) {
    // Name every package in full. Which one was entered last depends on what
    // else is asked for.
    if (!localOwner.empty()) {
      slots.clear();
      localOwner.clear();
    }
    try {
      Recipe r;
      r.add("gti-lambda-shape-1");
      std::set<HirLambdaId> seen;
      lambdaShape(r, hir.lambdaInstances().at(id - 1), seen);
      return r.finish();
    } catch (const Unavailable &) {
      return refuse("it has no stable name");
    }
  }
  std::string lambdaIdentity(std::size_t id) {
    if (!localOwner.empty()) {
      slots.clear();
      localOwner.clear();
    }
    try {
      return key({Kind::Lambda, id});
    } catch (const Unavailable &) {
      return refuse("it has no stable name");
    }
  }
  std::vector<std::string>
  typeIdentities(std::span<const SemanticType *const> list) {
    const auto lambdas = collect(Kind::Lambda, hir.lambdaInstances().size());
    std::vector<std::string> result;
    for (const auto *asked : list) {
      try {
        Recipe r;
        r.add("gti-type-1");
        type(r, *asked);
        files(r, *asked, lambdas);
        result.push_back(std::move(r.bytes));
      } catch (const Unavailable &) {
        result.emplace_back();
      }
    }
    return result;
  }
  // The written functions that hold the code which these types name.
  std::optional<CodeSources>
  sourcesOf(std::span<const std::vector<SemanticType> *const> lists) {
    CodeSources result;
    std::set<HirLambdaId> seen;
    try {
      for (const auto *types : lists)
        sources(*types, result, seen);
    } catch (const Unavailable &) {
      return std::nullopt;
    }
    return result;
  }

private:
  // Two files of a module can each have a type of one name.
  void files(Recipe &r, const SemanticType &type,
             const std::vector<std::string> &lambdas) {
    Depth guard(depth);
    const auto file = [&](SourceUnitId id) {
      const auto own = owners.find(id);
      if (own == owners.end())
        throw Unavailable{};
      r.add(own->second.unit);
      if (own->second.unit.empty())
        r.add(paths.at(id));
    };
    if (type.kind == SemanticType::Class) {
      const auto *info = model.findClassType(type.classId);
      if (!info)
        throw Unavailable{};
      file(info->sourceUnit);
    } else if (type.kind == SemanticType::Enum) {
      const auto *info = model.findEnumType(type.enumId);
      if (!info)
        throw Unavailable{};
      file(info->sourceUnit);
    } else if (type.kind == SemanticType::Lambda) {
      const auto found = lambdaTypes.find(type.lambdaId);
      if (found == lambdaTypes.end())
        throw Unavailable{};
      for (const auto id : found->second)
        if (const auto *l = hir.findLambda(id);
            l && l->type == type && lambdas.at(id - 1).empty())
          throw Unavailable{};
      const auto &context = type.lambdaContext.arguments();
      for (const auto *list : {&context.classTypes, &context.functionTypes})
        for (const auto &argument : *list)
          files(r, argument, lambdas);
    } else if (type.kind == SemanticType::FunctionItem) {
      throw Unavailable{};
    }
    for (const auto &argument : type.arguments)
      files(r, argument, lambdas);
  }
  void lambdaShapes(Recipe &r, const SemanticType &type,
                    std::set<HirLambdaId> &seen) {
    Depth guard(depth);
    for (const auto &argument : type.arguments)
      lambdaShapes(r, argument, seen);
    if (type.kind != SemanticType::Lambda)
      return;
    const auto &context = type.lambdaContext.arguments();
    for (const auto *list : {&context.classTypes, &context.functionTypes})
      for (const auto &argument : *list)
        lambdaShapes(r, argument, seen);
    const auto found = lambdaTypes.find(type.lambdaId);
    if (found == lambdaTypes.end())
      throw Unavailable{};
    for (const auto id : found->second)
      if (const auto *l = hir.findLambda(id); l && l->type == type)
        return lambdaShape(r, *l, seen);
    throw Unavailable{};
  }
  void lambdaShape(Recipe &r, const HirLambda &l, std::set<HirLambdaId> &seen) {
    if (!seen.insert(l.id).second)
      return;
    r.add(key({Kind::Lambda, l.id}));
    type(r, l.returnType);
    types(r, l.parameterTypes);
    r.number(static_cast<unsigned>(l.capability));
    r.number(l.lifecycleBoundBorrowCarrier);
    r.number(l.async);
    r.number(static_cast<unsigned>(l.returnBorrowOrigin));
    r.number(l.returnBorrowParameter);
    r.number(static_cast<unsigned>(l.returnBorrowAccess));
    r.number(l.returnBorrowParameters.size());
    for (const auto parameter : l.returnBorrowParameters)
      r.number(parameter);
    r.number(l.captures.size());
    for (const auto &capture : l.captures) {
      r.number(static_cast<unsigned>(capture.mode));
      type(r, capture.type);
    }
    r.number(l.captureRequiresActiveCleanup.size());
    for (const bool cleanup : l.captureRequiresActiveCleanup)
      r.number(cleanup);
    // A capture or a result can be another lambda.
    lambdaShapes(r, l.returnType, seen);
    for (const auto &parameter : l.parameterTypes)
      lambdaShapes(r, parameter, seen);
    for (const auto &capture : l.captures)
      lambdaShapes(r, capture.type, seen);
  }
  void source(const Token &name, CodeSources &into) {
    if (name.generated || name.expansion != 0 || name.source.text().empty())
      throw Unavailable{};
    into.emplace(name.source.text(), name.position);
  }
  void sources(const std::vector<SemanticType> &types, CodeSources &into,
               std::set<HirLambdaId> &seen) {
    Depth guard(depth);
    for (const auto &type : types) {
      sources(type.arguments, into, seen);
      if (type.kind == SemanticType::FunctionItem) {
        const auto *f = model.findFunction(type.functionId);
        if (!f || !f->declaration)
          throw Unavailable{};
        source(f->declaration->name(), into);
        if (const auto *body = f->bodyDeclaration())
          source(body->name(), into);
      } else if (type.kind == SemanticType::Lambda) {
        const auto &context = type.lambdaContext.arguments();
        sources(context.classTypes, into, seen);
        sources(context.functionTypes, into, seen);
        const auto found = lambdaTypes.find(type.lambdaId);
        const HirLambda *match = nullptr;
        if (found != lambdaTypes.end())
          for (const auto id : found->second)
            if (const auto *l = hir.findLambda(id); l && l->type == type) {
              if (match)
                throw Unavailable{};
              match = l;
            }
        if (!match)
          throw Unavailable{};
        creator(match->id, into, seen);
      }
    }
  }
  void creator(HirLambdaId id, CodeSources &into, std::set<HirLambdaId> &seen) {
    if (!seen.insert(id).second)
      return;
    const auto &lambda = hir.lambdaInstances().at(id - 1);
    if (ignoresKept && lambda.bodyOmitted)
      return;
    if (const auto *row = declared(lambda)) {
      into.insert(row->sources.begin(), row->sources.end());
      return;
    }
    const auto parent = creatorOf(lambda).parent;
    const auto owned = [&](HirClassInstanceId owner) {
      sources(hir.classInstances().at(owner - 1).typeArguments, into, seen);
    };
    // Nothing but a complete build follows an edit outside functions.
    switch (parent.kind) {
    case Kind::Function: {
      const auto &f = hir.functionInstances().at(parent.id - 1);
      if (!f.source)
        throw Unavailable{};
      source(f.source->name(), into);
      sources(f.typeArguments, into, seen);
      if (f.owner)
        owned(*f.owner);
      break;
    }
    case Kind::Constructor: {
      const auto &c = hir.constructorInstances().at(parent.id - 1);
      if (c.source)
        source(c.source->name(), into);
      sources(c.typeArguments, into, seen);
      owned(c.owner);
      break;
    }
    case Kind::Destructor: {
      const auto &d = hir.destructorInstances().at(parent.id - 1);
      if (!d.source)
        throw Unavailable{};
      source(d.source->name(), into);
      owned(d.owner);
      break;
    }
    case Kind::Lambda:
      creator(parent.id, into, seen);
      break;
    case Kind::Fields:
    case Kind::Statics:
      owned(parent.id);
      break;
    default:
      break;
    }
  }

public:
  // The archive may be mounted at a private virtual path in a consumer. Its
  // own owner is supplied by the authenticated enclosing key. An application's
  // records name every package in full, as the identities in them do.
  bool enterPackage(SourceUnitId unit, std::string_view scope) {
    auto it = owners.find(unit);
    if (it == owners.end())
      return false;
    const auto package = scope == applicationScope
                             ? std::string_view()
                             : std::string_view(it->second.package);
    if (localOwner != package) {
      slots.clear();
      localOwner = package;
    }
    return true;
  }
  bool ignoresKept = false;
  // Why the last key asked for is empty.
  std::string_view refusal;
  std::string refuse(std::string_view reason) {
    refusal = reason;
    return {};
  }
  std::string lifecycleKey(std::string_view package, Kind kind, std::size_t id,
                           HirClassInstanceId classId, SourceUnitId unit,
                           bool requiresUnsafe,
                           const ConstructorInfo *borrows = nullptr) {
    const auto &classes = hir.classInstances();
    const auto *type =
        classId && classId <= classes.size() ? &classes[classId - 1] : nullptr;
    // An application's previous build compiled the body for this very class.
    const bool application = package == applicationScope;
    if (!type ||
        (!application &&
         type->compilerCapability != CompilerCapabilityTypeKind::None) ||
        (!application && (type->polymorphic || type->abstract ||
                          type->inactiveDropPointerField)) ||
        (!application && type->lifecycleBoundBorrowCarrier))
      return refuse(!type || type->compilerCapability !=
                                 CompilerCapabilityTypeKind::None
                        ? "its class belongs to the compiler"
                    : type->lifecycleBoundBorrowCarrier
                        ? "its class keeps a borrow until it is destroyed"
                    : type->inactiveDropPointerField
                        ? "its class has a pointer that marks it inactive"
                        : "its class is polymorphic");
    try {
      if (!enterPackage(unit, package))
        return refuse("its file has no package");
      Recipe r;
      r.add("gti-checked-lifecycle-1");
      r.add(package);
      r.add(key({kind, id}));
      r.number(requiresUnsafe);
      if (application) {
        static const std::vector<SemanticType> none;
        const auto *c = kind == Kind::Constructor
                            ? hir.findConstructorInstance(id)
                            : nullptr;
        lambdaShapes(r, {&type->typeArguments, c ? &c->typeArguments : &none,
                         c ? &c->parameterTypes : &none});
        // The arguments that the new object borrows from, as the declaration
        // and its initializers say.
        r.number(borrows && borrows->borrowParameter);
        if (borrows && borrows->borrowParameter) {
          r.number(*borrows->borrowParameter);
          r.number(unsigned(borrows->borrowAccess));
          r.number(borrows->borrowParameters.size());
          for (const auto index : borrows->borrowParameters)
            r.number(index);
        }
      }
      return std::string(compiledModuleFunctionPrefix) + r.finish();
    } catch (const Unavailable &) {
      return refuse("it has no stable name");
    }
  }
  std::string constructorKey(std::string_view package, std::size_t id) {
    const auto *c = hir.findConstructorInstance(id);
    // What a class's own initializers do changes only with its declaration.
    if (c && c->generatedDefault && !c->source && !c->declaration &&
        package == applicationScope)
      return lifecycleKey(package, Kind::Constructor, id, c->owner,
                          c->sourceUnit, false);
    if (!c || !c->source || c->generatedDefault)
      return refuse("it is a generated constructor");
    // The compiler writes some from the class's declaration alone.
    if (!c->source->body() ||
        (c->source->name().generated && package != applicationScope))
      return refuse("it has no written body");
    if (package != applicationScope &&
        c->codegenAttributes != FunctionCodegenAttributes{})
      return refuse("it has code generation attributes");
    const auto *info = model.findConstructor(*c->source);
    if (!info || c->completeBorrow || info->completeBorrow)
      return refuse("some values of its object borrow from an argument");
    // A later construction may yet record what this declaration borrows.
    if (package != applicationScope &&
        (c->borrowOrigin != BorrowOriginKind::None ||
         !c->borrowParameters.empty() || info->borrowParameter ||
         !info->borrowParameters.empty()))
      return refuse("its object borrows from an argument");
    return lifecycleKey(package, Kind::Constructor, id, c->owner, c->sourceUnit,
                        c->requiresUnsafe, info);
  }
  std::string destructorKey(std::string_view package, std::size_t id) {
    const auto *d = hir.findDestructorInstance(id);
    if (!d || !d->source || !d->source->body() || d->source->name().generated ||
        (package != applicationScope &&
         d->codegenAttributes != FunctionCodegenAttributes{}))
      return refuse("it has no written body, or code generation attributes");
    return lifecycleKey(package, Kind::Destructor, id, d->owner, d->sourceUnit,
                        false);
  }
  // What a declaration cannot say about a function, and its callers rely on.
  static std::string_view undescribed(const HirFunctionInstance &f,
                                      bool application) {
    if (f.source->name().generated)
      return "its name is generated";
    if (!application && f.codegenAttributes != FunctionCodegenAttributes{})
      return "it has code generation attributes";
    if (f.pureVirtual ||
        (!application && (f.virtualMethod || f.overrideMethod)))
      return "it is virtual";
    if (f.proceduralFunction)
      return "it runs at compile time";
    if (f.threadConfinedCallback ||
        f.cThreadOperation != CThreadRuntimeOperation::None ||
        f.processMemoryOperation != ProcessMemoryRuntimeOperation::None)
      return "it is a runtime operation";
    // An application records what its callers read of the rest.
    if (application)
      return {};
    if (!f.callableParameters.empty())
      return "it calls a parameter";
    if (!f.publishedTextFields.empty() || f.dependentTextReturn)
      return "its result holds an argument's text";
    if (f.returnBorrowOrigin == BorrowOriginKind::Global)
      return "it returns a borrow of a global";
    if (f.returnBorrowPlace)
      return "it returns a borrow of a certain place";
    if (f.restoresReferenceResult || !f.restoredBorrowFields.empty())
      return "it restores a borrow";
    if (f.ownedPointeeProjection)
      return "it returns what an owner points to";
    return {};
  }
  // What the body of an application's function adds to its declaration.
  void addBodyContract(Recipe &r, const HirFunctionInstance &f,
                       const FunctionInfo &info) {
    const auto symbol = [&](SymbolId id) {
      r.number(id != 0);
      if (id == 0)
        return;
      const auto *s = model.database().findSymbol(id);
      if (!s || s->generated || s->expansion)
        throw Unavailable{};
      r.number(unsigned(s->kind));
      if (s->qualifiedName.empty()) {
        // A parameter.
        r.add(s->name);
        r.number(s->nameSpan.start - f.source->name().position);
        return;
      }
      owner(r, s->sourceUnit, false);
      r.add(s->qualifiedName);
    };
    const auto symbols = [&](const auto &rows) {
      r.number(rows.size());
      for (const auto id : rows)
        symbol(id);
    };
    const auto projections = [&](const auto &rows) {
      r.number(rows.size());
      for (const auto &row : rows) {
        r.number(unsigned(row.kind));
        symbol(row.field);
        r.number(row.index);
        r.number(row.selection);
      }
    };
    r.number(unsigned(f.codegenAttributes.inlining));
    r.number(f.codegenAttributes.cold);
    r.number(f.publishedTextFields.size());
    for (const auto &row : f.publishedTextFields) {
      r.number(row.parameter);
      symbol(row.field);
    }
    r.number(f.dependentTextReturn);
    r.number(f.returnBorrowPlace.has_value());
    if (f.returnBorrowPlace) {
      symbol(f.returnBorrowPlace->root);
      projections(f.returnBorrowPlace->projections);
    }
    r.number(f.restoresReferenceResult);
    r.number(f.restoredBorrowFields.size());
    for (const auto &row : f.restoredBorrowFields) {
      symbols(row.fields);
      type(r, row.referenceType);
    }
    r.number(f.ownedPointeeProjection.has_value());
    if (f.ownedPointeeProjection) {
      symbols(f.ownedPointeeProjection->fields);
      r.number(unsigned(f.ownedPointeeProjection->borrowIntrinsic));
    }
    r.number(info.returnedTextReference.has_value());
    if (const auto &field = info.returnedTextReference) {
      r.number(field->receiver);
      r.number(field->parameter);
      symbol(field->field);
      symbol(field->payload);
    }
    r.number(info.rawBorrowContracts.size());
    for (const auto &row : info.rawBorrowContracts) {
      r.number(row.pointerParameter);
      r.number(row.pointerReceiver);
      r.number(row.ownerParameter ? *row.ownerParameter + 1 : 0);
      r.number(row.ownerReceiver);
      projections(row.ownerProjections);
      r.number(unsigned(row.access));
    }
  }
  std::string packageKey(std::string_view package, std::size_t id) {
    const auto *f = hir.findFunctionInstance(id);
    // A call may retain only what the current declaration can describe.
    // Hash the checked producer contract and require an exact reconstruction
    // before body demand. Unknown owner witnesses stay on the source path.
    if (f && f->source)
      if (const auto reason = undescribed(*f, package == applicationScope);
          !reason.empty())
        return refuse(reason);
    if (!f || !f->source || !f->source->body() || f->source->name().generated ||
        f->linkage != LanguageLinkage::Gti || f->pureVirtual ||
        f->proceduralFunction || f->entryKind != ProgramEntryKind::None ||
        f->threadConfinedCallback ||
        f->cThreadOperation != CThreadRuntimeOperation::None ||
        f->processMemoryOperation != ProcessMemoryRuntimeOperation::None)
      return refuse("it has no written body");
    auto *info = model.findFunction(f->declaration);
    if (!info ||
        (package != applicationScope &&
         (!info->rawBorrowContracts.empty() || info->returnedTextReference ||
          info->requiresCThreadRuntime)))
      return refuse(info && info->returnedTextReference
                        ? "it returns a reference to text"
                    : info && !info->rawBorrowContracts.empty()
                        ? "it has raw borrow contracts"
                        : "it needs the C thread runtime");
    try {
      if (!enterPackage(f->sourceUnit, package))
        return refuse("its file has no package");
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
      if (package == applicationScope) {
        addBodyContract(r, *f, *info);
        static const std::vector<SemanticType> none;
        const std::vector<SemanticType> result{f->returnType};
        lambdaShapes(
            r, {&f->typeArguments, &f->parameterTypes, &result,
                f->owner ? &hir.classInstances()[*f->owner - 1].typeArguments
                         : &none});
      }
      addBorrowContract(r, f, fields, conditions);
      return std::string(compiledModuleFunctionPrefix) + r.finish();
    } catch (const Unavailable &) {
      return refuse("it or a field it borrows has no stable name");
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
    PersistentInstanceIdentities result{
        collect(Kind::Class, hir.classInstances().size()),
        collect(Kind::Function, hir.functionInstances().size()),
        collect(Kind::Constructor, hir.constructorInstances().size()),
        collect(Kind::Destructor, hir.destructorInstances().size()),
        collect(Kind::Lambda, hir.lambdaInstances().size()),
        collect(Kind::Enum, hir.enumDeclarations().size()),
        {}};
    result.lambdaNumbers.resize(result.lambdas.size());
    for (std::size_t i = 0; i < result.lambdas.size(); ++i)
      // One without an order has the number of the first.
      if (const auto &lambda = hir.lambdaInstances()[i];
          !result.lambdas[i].empty() && !lambda.environment &&
          !declared(lambda)) {
        const auto &creator = creatorOf(lambda);
        result.lambdaNumbers[i] = {creator.ordinal, numberOf(creator)};
      }
    return result;
  }
};
} // namespace
std::vector<std::size_t>
keepLambdaNames(std::span<const LambdaNames::Row> before,
                std::span<const std::uint64_t> now) {
  constexpr auto none = std::numeric_limits<std::size_t>::max();
  // The row that each keeps the number of.
  std::vector<std::size_t> rows(now.size(), none);
  std::vector<bool> kept(before.size());
  const auto keep = [&](std::size_t i, std::size_t row) {
    if (rows[i] != none || row >= before.size() || kept[row])
      return;
    rows[i] = row;
    kept[row] = true;
  };
  std::map<std::uint64_t, std::vector<std::size_t>> same;
  for (std::size_t row = before.size(); row-- > 0;)
    same[before[row].code].push_back(row);
  for (std::size_t i = 0; i < now.size(); ++i)
    if (const auto found = same.find(now[i]);
        found != same.end() && !found->second.empty()) {
      keep(i, found->second.back());
      found->second.pop_back();
    }
  for (std::size_t i = 0; i < now.size(); ++i)
    if (i == 0 || rows[i - 1] != none)
      keep(i, i == 0 ? 0 : rows[i - 1] + 1);
  for (std::size_t i = now.size(); i-- > 0;)
    if (i + 1 == now.size() || rows[i + 1] != none)
      keep(i, (i + 1 == now.size() ? before.size() : rows[i + 1]) - 1);
  std::size_t next = 0, last = 0;
  for (const auto &row : before)
    last = std::max(last, row.number);
  std::vector<std::size_t> result;
  for (std::size_t i = 0; i < now.size(); ++i) {
    while (next < before.size() && kept[next])
      ++next;
    keep(i, next);
    result.push_back(rows[i] == none ? ++last : before[rows[i]].number);
  }
  return result;
}

PersistentInstanceIdentities
persistentInstanceIdentities(const SemanticModel &m, const HirProgram &h) {
  return Identities(m, h).build();
}
std::vector<std::string>
typeIdentities(const SemanticModel &m, const HirProgram &h,
               std::span<const SemanticType *const> types) {
  return Identities(m, h).typeIdentities(types);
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
  bool lambdas;
  Impl(const SemanticModel &m, const HirProgram &h, bool lambdas)
      : Identities(m, h, lambdas), lambdas(lambdas) {}
};
PackageInstanceKeys::PackageInstanceKeys(const SemanticModel &m,
                                         const HirProgram &h, bool lambdas)
    : impl(std::make_unique<Impl>(m, h, lambdas)) {}
void PackageInstanceKeys::learn(MirBodyKind kind, std::size_t id) {
  if (!impl->lambdas)
    return;
  switch (kind) {
  case MirBodyKind::Function:
    return impl->learn({Kind::Function, id});
  case MirBodyKind::Constructor:
    return impl->learn({Kind::Constructor, id});
  case MirBodyKind::Destructor:
    return impl->learn({Kind::Destructor, id});
  case MirBodyKind::Lambda:
    return impl->learn({Kind::Lambda, id});
  case MirBodyKind::FieldInitializers:
    return impl->learn({Kind::Fields, id});
  case MirBodyKind::StaticFieldInitializers:
    return impl->learn({Kind::Statics, id});
  default:
    return;
  }
}
std::optional<CodeSources> PackageInstanceKeys::sourcesOf(
    std::span<const std::vector<SemanticType> *const> types) {
  return impl->sourcesOf(types);
}
PackageInstanceKeys::~PackageInstanceKeys() = default;
std::string_view PackageInstanceKeys::refusal() const { return impl->refusal; }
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
void PackageInstanceKeys::ignoreKeptLambdas() { impl->ignoresKept = true; }
std::string PackageInstanceKeys::lambdaIdentity(std::size_t id) {
  return impl->lambdaIdentity(id);
}
std::string PackageInstanceKeys::lambda(std::size_t id) {
  return impl->lambdaKey(id);
}
} // namespace lang
