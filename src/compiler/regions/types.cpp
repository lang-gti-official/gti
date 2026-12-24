#include "types.h"

#include <algorithm>
#include <unordered_set>
#include <utility>

namespace lang::regions {
namespace {

using Kind = SemanticType::Kind;

RegionVariance compose(RegionVariance outer, RegionVariance inner) {
  using enum RegionVariance;
  if (outer == Unused || inner == Unused || outer == Invariant ||
      inner == Invariant)
    return Invariant;
  return outer == inner ? Covariant : Contravariant;
}

bool isParameter(const SemanticType &type) {
  return type.kind == Kind::TypeParameter ||
         (type.kind == Kind::TypePack && !type.concretePack);
}

// Types whose arguments describe calls, not stored values.
bool isSignature(Kind kind) {
  return kind == Kind::FunctionSignature || kind == Kind::Function ||
         kind == Kind::FunctionItem || kind == Kind::NativeFunction;
}

// Where a closure type lists its captures.
std::size_t firstCapture(const SemanticType &closure) {
  return 1 + closure.lambdaParameterCount;
}

// Nesting past this depth belongs to a type that keeps growing (`Node<T>`
// holding `Node<Two<T>>`); the answer then assumes the worst.
constexpr std::size_t depthLimit = 24;

} // namespace

std::size_t TypeTable::TypeHash::operator()(const SemanticType &type) const {
  std::size_t hash = static_cast<std::size_t>(type.kind);
  const auto mix = [&](std::size_t value) {
    hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
  };
  mix(type.classId);
  mix(type.enumId);
  mix(type.lambdaId);
  for (const SemanticType &argument : type.arguments)
    mix((*this)(argument));
  return hash;
}

TypeTable::TypeTable(const MirProgram &program, RegionSchemeProvider &schemes)
    : program(program), schemes(schemes) {
  for (const MirPayloadEnum &payload : program.payloadEnums())
    for (const MirPayloadEnumVariant &variant : payload.variants)
      for (std::size_t i = 0; i < variant.payloadSymbols.size(); ++i)
        payloads.try_emplace(variant.payloadSymbols[i], variant.variantIndex,
                             i);
}

const RegionScheme *TypeTable::scheme(SchemeOwner::Kind kind, std::size_t id) {
  const RegionScheme &found = schemes.regionScheme({.kind = kind, .id = id});
  if (!found.incomplete)
    return &found;
  static constexpr std::string_view names[] = {
      "function", "constructor", "destructor", "class",
      "enum",     "lambda",      "variable"};
  fail("incomplete scheme of a " +
       std::string(names[static_cast<std::size_t>(kind)]) + ": " +
       *found.incomplete);
  return nullptr;
}

const RegionScheme *TypeTable::declaration(const SemanticType &type) {
  if (type.kind == Kind::Class)
    return scheme(SchemeOwner::Kind::Class, type.classId);
  if (type.kind == Kind::Enum)
    return scheme(SchemeOwner::Kind::Enum, type.enumId);
  return nullptr;
}

const TypeLayout &TypeTable::layout(const SemanticType &type) {
  const auto found = layouts.find(type);
  if (found != layouts.end())
    return found->second;
  TypeLayout made = makeLayout(type);
  return layouts.try_emplace(type, std::move(made)).first->second;
}

TypeLayout TypeTable::makeLayout(const SemanticType &type) {
  TypeLayout result;
  const auto own = [&](RegionVariance variance) {
    ++result.own;
    ++result.count;
    result.variance.push_back(variance);
  };
  const auto nested = [&](const SemanticType &child, RegionVariance outer) {
    const TypeLayout inner = layout(child);
    result.offsets.push_back(result.count);
    result.count += inner.count;
    for (const RegionVariance variance : inner.variance)
      result.variance.push_back(compose(outer, variance));
  };
  switch (type.kind) {
  case Kind::Void:
  case Kind::Int8:
  case Kind::Int16:
  case Kind::Int32:
  case Kind::Int64:
  case Kind::UInt8:
  case Kind::UInt16:
  case Kind::UInt32:
  case Kind::UInt64:
  case Kind::Float:
  case Kind::Double:
  case Kind::Bool:
  case Kind::Char:
  case Kind::NullPtr:
  case Kind::TypeName:
  // A function without captures borrows nothing. The slots of a signature
  // are fresh at each call (LC-9), so they are not slots of the value.
  case Kind::Function:
  case Kind::FunctionItem:
  case Kind::NativeFunction:
  case Kind::FunctionSignature:
    break;
  case Kind::StringView:
  case Kind::CString:
    own(RegionVariance::Covariant);
    break;
  case Kind::Reference:
    own(RegionVariance::Covariant);
    if (!type.arguments.empty())
      nested(type.arguments.front(), type.referenceAccess == AccessMode::Mutable
                                         ? RegionVariance::Invariant
                                         : RegionVariance::Covariant);
    break;
  case Kind::RawPointer:
    if (!type.arguments.empty())
      nested(type.arguments.front(), type.pointerAccess == AccessMode::Mutable
                                         ? RegionVariance::Invariant
                                         : RegionVariance::Covariant);
    break;
  case Kind::Array:
  case Kind::UniqueOwner:
  case Kind::SharedPointer:
  case Kind::TypePack:
    if (type.kind == Kind::TypePack && !type.concretePack)
      fail("a type parameter pack without its types");
    for (const SemanticType &argument : type.arguments)
      nested(argument, RegionVariance::Covariant);
    break;
  case Kind::Class:
  case Kind::Enum: {
    const RegionScheme *scheme = declaration(type);
    if (!scheme) {
      for (const SemanticType &argument : type.arguments)
        nested(argument, RegionVariance::Invariant);
      break;
    }
    if (!scheme->receiver) {
      fail("a class scheme without its own type");
      break;
    }
    for (const SchemeRegion region : scheme->receiver->regions)
      own(region == staticSchemeRegion ||
                  scheme->regions[region].variance == RegionVariance::Unused
              ? RegionVariance::Invariant
              : scheme->regions[region].variance);
    const std::vector<RegionType> &open = scheme->receiver->arguments;
    for (std::size_t i = 0; i < type.arguments.size(); ++i) {
      // A pack is the last parameter and takes the remaining arguments.
      RegionVariance variance = RegionVariance::Invariant;
      if (!open.empty())
        if (const SemanticType &pattern =
                open[std::min(i, open.size() - 1)].erased;
            isParameter(pattern))
          for (const SchemeTypeParameter &parameter : scheme->typeParameters)
            if (parameter.id == pattern.genericParameterId)
              variance = parameter.variance;
      nested(type.arguments[i], variance);
    }
    break;
  }
  case Kind::Lambda: {
    const MirLambdaInstance *lambda = program.findLambdaForType(type);
    const std::size_t first = firstCapture(type);
    if (!lambda || type.arguments.size() < first ||
        lambda->captureModes.size() != type.arguments.size() - first) {
      fail("a closure without its definition");
      break;
    }
    const auto byReference = [&](std::size_t i) {
      return (lambda->captureModes[i] == LambdaCaptureMode::BorrowRead ||
              lambda->captureModes[i] == LambdaCaptureMode::BorrowMut) &&
             type.arguments[first + i].kind != Kind::Reference;
    };
    for (std::size_t i = 0; i < lambda->captureModes.size(); ++i)
      if (byReference(i))
        own(RegionVariance::Covariant);
    for (std::size_t i = 0; i < lambda->captureModes.size(); ++i)
      nested(type.arguments[first + i],
             byReference(i) &&
                     lambda->captureModes[i] == LambdaCaptureMode::BorrowMut
                 ? RegionVariance::Invariant
                 : RegionVariance::Covariant);
    break;
  }
  case Kind::Unknown:
  case Kind::TypeParameter:
    fail("a type the compiler did not make concrete");
    break;
  }
  return result;
}

Typed TypeTable::argument(const Typed &value, std::size_t index) {
  if (index >= value.type.arguments.size()) {
    fail("a type without the expected argument");
    return {};
  }
  Typed result{.type = value.type.arguments[index]};
  const TypeLayout &outer = layout(value.type);
  if (index >= outer.offsets.size() || value.regions.size() != outer.count)
    return result;
  const std::size_t start = outer.offsets[index];
  const std::size_t end =
      index + 1 < outer.offsets.size() ? outer.offsets[index + 1] : outer.count;
  result.regions.assign(
      value.regions.begin() + static_cast<std::ptrdiff_t>(start),
      value.regions.begin() + static_cast<std::ptrdiff_t>(end));
  return result;
}

std::size_t TypeTable::captures(const SemanticType &closure) const {
  const std::size_t first = firstCapture(closure);
  return closure.arguments.size() > first ? closure.arguments.size() - first
                                          : 0;
}

Typed TypeTable::capture(const Typed &closure, std::size_t index) {
  const MirLambdaInstance *lambda = program.findLambdaForType(closure.type);
  const TypeLayout &outer = layout(closure.type);
  if (!lambda || index >= outer.offsets.size() ||
      closure.regions.size() != outer.count) {
    fail("a closure without its definition");
    return {};
  }
  const std::size_t first = firstCapture(closure.type);
  const auto byReference = [&](std::size_t i) {
    return (lambda->captureModes[i] == LambdaCaptureMode::BorrowRead ||
            lambda->captureModes[i] == LambdaCaptureMode::BorrowMut) &&
           closure.type.arguments[first + i].kind != Kind::Reference;
  };
  Typed value{.type = closure.type.arguments[first + index]};
  const std::size_t start = outer.offsets[index];
  const std::size_t end =
      index + 1 < outer.offsets.size() ? outer.offsets[index + 1] : outer.count;
  value.regions.assign(
      closure.regions.begin() + static_cast<std::ptrdiff_t>(start),
      closure.regions.begin() + static_cast<std::ptrdiff_t>(end));
  if (!byReference(index))
    return value;
  std::size_t own = 0;
  for (std::size_t i = 0; i < index; ++i)
    own += byReference(i);
  value.type = SemanticType::referenceTo(SemanticType(value.type),
                                         lambda->captureModes[index] ==
                                                 LambdaCaptureMode::BorrowMut
                                             ? AccessMode::Mutable
                                             : AccessMode::ReadOnly);
  value.regions.insert(value.regions.begin(), closure.regions[own]);
  return value;
}

// ---- Applying schemes ----

void TypeTable::flatten(const RegionType &type,
                        std::vector<Region> &regions) const {
  if (isSignature(type.erased.kind))
    return;
  regions.insert(regions.end(), type.regions.begin(), type.regions.end());
  const std::size_t first =
      type.erased.kind == Kind::Lambda ? firstCapture(type.erased) : 0;
  for (std::size_t i = first; i < type.arguments.size(); ++i)
    flatten(type.arguments[i], regions);
}

std::optional<Typed> TypeTable::concrete(const RegionType &type,
                                         const SemanticType &actual) {
  Typed result{.type = actual};
  flatten(type, result.regions);
  if (!sameShape(type.erased, actual) ||
      result.regions.size() != slots(actual)) {
    fail("a scheme that does not describe the concrete type");
    return std::nullopt;
  }
  return result;
}

const TypeTable::Members &TypeTable::memberShape(const SemanticType &type) {
  const auto known = memberShapes.find(type);
  if (known == memberShapes.end()) {
    std::set<std::string> failures;
    const Report outer = std::exchange(report, [&](std::string reason) {
      failures.insert(std::move(reason));
    });
    Members made = makeMembers(type);
    report = outer;
    if (!failures.empty())
      typeFailures.emplace(type, std::move(failures));
    memberShapes.emplace(type, std::move(made));
  }
  if (const auto failures = typeFailures.find(type);
      failures != typeFailures.end())
    for (const std::string &reason : failures->second)
      fail(reason);
  return memberShapes.at(type);
}

TypeTable::Members TypeTable::makeMembers(const SemanticType &type) {
  Members result;
  const RegionScheme *scheme = declaration(type);
  if (!scheme || !scheme->receiver || scheme->members.empty())
    return result;
  Region next = 0;
  const RegionSource fresh = [&] { return ++next; };
  const RegionTypes actual = schemes.freshRegionType(type, fresh);
  if (actual.incomplete) {
    fail("a type without lifetimes: " + *actual.incomplete);
    return result;
  }
  if (!actual.bounds.empty()) {
    fail("a specialization whose lifetimes have several sources");
    return result;
  }
  // The object's slots by the number `fresh` gave them. A specialization's
  // own slot can repeat one of its argument's; every signature that takes or
  // makes the object joins the two.
  std::vector<Region> numbers;
  flatten(actual.types.front(), numbers);
  if (numbers.size() != slots(type)) {
    fail("a scheme that does not describe the concrete type");
    return result;
  }
  RegionSubstitution substitution;
  if (!bindRegionType(*scheme->receiver, actual.types.front(), substitution)) {
    fail("a class scheme that does not describe its application");
    return result;
  }
  // A region only a signature mentions belongs to no slot.
  for (SchemeRegion region = 1; region < scheme->regions.size(); ++region)
    substitution.regions.try_emplace(region, staticRegion);
  std::vector<Region> slotOf;
  const auto toSlots = [&](Typed &value) {
    for (Region &region : value.regions)
      region = region < slotOf.size() ? slotOf[region] : staticRegion;
  };
  for (const SchemeMember &member : scheme->members) {
    const RegionTypes applied =
        schemes.substituteRegionTypes({member.type}, substitution, {}, fresh);
    if (applied.incomplete || applied.types.size() != 1) {
      fail("a member without lifetimes" +
           (applied.incomplete ? ": " + *applied.incomplete : std::string()));
      continue;
    }
    if (!applied.bounds.empty()) {
      fail("a field whose specialization has lifetimes of its own");
      continue;
    }
    Typed value{.type = applied.types.front().erased};
    flatten(applied.types.front(), value.regions);
    if (value.regions.size() != slots(value.type)) {
      fail("a scheme that does not describe the concrete type");
      continue;
    }
    slotOf.assign(next + 1, staticRegion);
    for (std::size_t i = 0; i < numbers.size(); ++i)
      slotOf[numbers[i]] = static_cast<Region>(i + 1);
    for (const Region region : value.regions)
      if (region != staticRegion && slotOf[region] == staticRegion)
        fail("a field whose type comes from a callable's signature");
    toSlots(value);
    result.emplace_back(member, std::move(value));
  }
  return result;
}

const SignatureShape *TypeTable::signature(
    SchemeOwner owner, MirBodyKind kind, std::size_t instance,
    const SemanticType *object, const std::vector<SemanticType> &typeArguments,
    const std::vector<SemanticType> &parameters, const SemanticType *result) {
  const std::pair key{kind, instance};
  const auto known = signatures.find(key);
  if (known == signatures.end()) {
    std::set<std::string> failures;
    const Report outer = std::exchange(report, [&](std::string reason) {
      failures.insert(std::move(reason));
    });
    const RegionScheme *found = scheme(owner.kind, owner.id);
    signatures.emplace(key, found ? makeSignature(*found, object, typeArguments,
                                                  parameters, result)
                                  : std::nullopt);
    report = outer;
    if (!failures.empty())
      signatureFailures.emplace(key, std::move(failures));
  }
  if (const auto failures = signatureFailures.find(key);
      failures != signatureFailures.end())
    for (const std::string &reason : failures->second)
      fail(reason);
  const std::optional<SignatureShape> &shape = signatures.at(key);
  return shape ? &*shape : nullptr;
}

std::optional<SignatureShape>
TypeTable::makeSignature(const RegionScheme &scheme, const SemanticType *object,
                         const std::vector<SemanticType> &typeArguments,
                         const std::vector<SemanticType> &parameters,
                         const SemanticType *result) {
  Region next = 0;
  const RegionSource fresh = [&] { return ++next; };
  RegionSubstitution substitution;
  // What the slots of a specialization that the arguments selected require.
  std::vector<std::pair<Region, Region>> bounds;
  const auto require = [&](const RegionTypes &types) {
    for (const SchemeOutlives &bound : types.bounds) {
      const auto *longer = std::get_if<SchemeRegion>(&bound.longer);
      if (!longer) {
        fail("a specialization bounded by a type parameter");
        return false;
      }
      bounds.emplace_back(*longer, bound.shorter);
    }
    return true;
  };

  // The instance says what the type parameters stand for: the class's first,
  // then the declaration's own. The object also says which of the class's
  // lifetimes are one: `Box<int&>` may name its argument's in its own slots.
  if (object)
    if (const RegionScheme *owner = declaration(*object)) {
      const RegionType *open = owner->receiver ? &*owner->receiver : nullptr;
      if (scheme.receiver)
        open = scheme.receiver->erased.kind == Kind::Reference
                   ? &scheme.receiver->arguments.front()
                   : &*scheme.receiver;
      const RegionTypes self = schemes.freshRegionType(*object, fresh);
      if (self.incomplete) {
        fail("a type without lifetimes: " + *self.incomplete);
        return std::nullopt;
      }
      if (!open || !bindRegionType(*open, self.types.front(), substitution)) {
        fail("a class scheme that does not describe its application");
        return std::nullopt;
      }
      if (!scheme.receiver)
        substitution.regions.clear();
      else if (!require(self))
        return std::nullopt;
    }

  // LC-7: a constructor's object is an input, and its lifetimes are written
  // only where a parameter names them.
  std::unordered_set<SchemeRegion> named;
  const std::function<void(const RegionType &)> name =
      [&](const RegionType &type) {
        named.insert(type.regions.begin(), type.regions.end());
        for (const RegionType &argument : type.arguments)
          name(argument);
      };
  for (const RegionType &parameter : scheme.parameters)
    name(parameter);

  // Regions bound by a signature belong to no slot. The rest have a number
  // before any type is applied, so the first occurrence does not decide.
  struct Own {
    Region region = staticRegion;
    bool written = false;
    std::string name;
  };
  std::vector<Own> own;
  for (SchemeRegion region = 1; region < scheme.regions.size(); ++region) {
    const SchemeRegionInfo &info = scheme.regions[region];
    if (info.kind == SchemeRegionKind::Bound) {
      substitution.regions[region] = staticRegion;
      continue;
    }
    const auto known = substitution.regions.find(region);
    const Region number =
        known == substitution.regions.end() ? fresh() : known->second;
    substitution.regions[region] = number;
    const bool written = info.kind != SchemeRegionKind::Elided &&
                         (scheme.owner.kind != SchemeOwner::Kind::Constructor ||
                          named.contains(region));
    const auto same =
        std::find_if(own.begin(), own.end(),
                     [&](const Own &other) { return other.region == number; });
    if (same == own.end()) {
      own.push_back({number, written, info.name});
      continue;
    }
    same->written |= written;
    if (same->name.empty())
      same->name = info.name;
  }

  std::unordered_set<GenericParameterId> packIds;
  const std::function<void(const RegionType &)> findPacks =
      [&](const RegionType &part) {
        if (isParameter(part.erased))
          packIds.insert(part.erased.genericParameterId);
        for (const RegionType &argument : part.arguments)
          findPacks(argument);
      };
  for (const RegionType &parameter : scheme.parameters)
    if (parameter.packExpansion)
      findPacks(parameter);
  std::size_t taken = 0;
  for (const SchemeTypeParameter &parameter : scheme.typeParameters) {
    if (substitution.types.contains(parameter.id))
      continue;
    SemanticType actual;
    if (packIds.contains(parameter.id)) {
      actual = SemanticType::concreteTypePack(
          parameter.id,
          {typeArguments.begin() + static_cast<std::ptrdiff_t>(taken),
           typeArguments.end()});
      taken = typeArguments.size();
    } else if (taken < typeArguments.size()) {
      actual = typeArguments[taken++];
    } else {
      fail("an instance without all its type arguments");
      return std::nullopt;
    }
    const RegionTypes numbered = schemes.freshRegionType(actual, fresh);
    if (numbered.incomplete) {
      fail("a type without lifetimes: " + *numbered.incomplete);
      return std::nullopt;
    }
    if (!require(numbered))
      return std::nullopt;
    substitution.types.emplace(parameter.id, numbered.types.front());
  }

  // Matching the concrete types adds the compile-time values, and only them:
  // the lifetimes and types are known.
  const auto bind = [&](const RegionType &open, const SemanticType &actual) {
    const RegionTypes numbered = schemes.freshRegionType(actual, fresh);
    if (numbered.incomplete) {
      fail("a type without lifetimes: " + *numbered.incomplete);
      return false;
    }
    RegionSubstitution matched{.regions = {},
                               .types = substitution.types,
                               .values = substitution.values};
    if (bindRegionType(open, numbered.types.front(), matched))
      substitution.values = std::move(matched.values);
    return true;
  };
  std::optional<SemanticType> receiver;
  if (scheme.receiver && object) {
    receiver = scheme.receiver->erased.kind == Kind::Reference
                   ? SemanticType::referenceTo(
                         *object, scheme.receiver->erased.referenceAccess)
                   : *object;
    if (!bind(*scheme.receiver, *receiver))
      return std::nullopt;
  }

  // A pack parameter stands for as many parameters as the others leave.
  const auto packs = static_cast<std::size_t>(std::count_if(
      scheme.parameters.begin(), scheme.parameters.end(),
      [](const RegionType &parameter) { return parameter.packExpansion; }));
  if (packs > 1 || parameters.size() + packs < scheme.parameters.size() ||
      (packs == 0 && parameters.size() != scheme.parameters.size())) {
    fail("a scheme with a different number of parameters");
    return std::nullopt;
  }
  std::size_t position = 0;
  for (const RegionType &parameter : scheme.parameters)
    if (parameter.packExpansion)
      position += parameters.size() + 1 - scheme.parameters.size();
    else if (!bind(parameter, parameters[position++]))
      return std::nullopt;
  if (scheme.result && result) {
    if (!bind(*scheme.result, *result))
      return std::nullopt;
  } else if (result && slots(*result) != 0) {
    fail("a result its scheme does not describe");
  }

  // An unwritten region inside a repeated parameter differs per element.
  std::unordered_set<SchemeRegion> shared;
  std::unordered_set<SchemeRegion> perElement;
  const std::function<void(const RegionType &,
                           std::unordered_set<SchemeRegion> &)>
      collect =
          [&](const RegionType &type, std::unordered_set<SchemeRegion> &into) {
            into.insert(type.regions.begin(), type.regions.end());
            for (const RegionType &argument : type.arguments)
              collect(argument, into);
          };
  if (scheme.receiver)
    collect(*scheme.receiver, shared);
  for (const RegionType &parameter : scheme.parameters)
    collect(parameter, parameter.packExpansion ? perElement : shared);
  std::erase_if(perElement, [&](SchemeRegion region) {
    return region == staticSchemeRegion || shared.contains(region) ||
           scheme.regions[region].kind != SchemeRegionKind::Elided;
  });
  std::vector<SchemeRegion> laneOrder(perElement.begin(), perElement.end());
  std::sort(laneOrder.begin(), laneOrder.end());
  std::map<SchemeRegion, std::vector<Region>> laneRegions;
  std::size_t laneCalls = 0;
  const RegionSource laneFresh = [&] {
    const Region made = fresh();
    if (!laneOrder.empty())
      laneRegions[laneOrder[laneCalls++ % laneOrder.size()]].push_back(made);
    own.push_back({made, false, {}});
    return made;
  };

  SignatureShape shape;
  const auto apply =
      [&](const RegionType &pattern) -> std::optional<std::vector<RegionType>> {
    RegionTypes applied = schemes.substituteRegionTypes({pattern}, substitution,
                                                        perElement, laneFresh);
    if (applied.incomplete) {
      fail("a signature type without lifetimes: " + *applied.incomplete);
      return std::nullopt;
    }
    if (!applied.bounds.empty() && !laneOrder.empty()) {
      // `laneFresh` cannot tell these slots from the elements' own.
      fail("a specialization whose lifetimes come from a parameter pack");
      return std::nullopt;
    }
    if (!require(applied))
      return std::nullopt;
    return std::move(applied.types);
  };
  if (receiver) {
    const auto types = apply(*scheme.receiver);
    if (!types || types->size() != 1)
      return std::nullopt;
    shape.receiver = concrete(types->front(), *receiver);
    if (!shape.receiver)
      return std::nullopt;
  }
  for (const RegionType &pattern : scheme.parameters) {
    const auto types = apply(pattern);
    if (!types)
      return std::nullopt;
    if (pattern.packExpansion)
      shape.pack.emplace(shape.parameters.size(), types->size());
    for (const RegionType &type : *types) {
      if (shape.parameters.size() == parameters.size()) {
        fail("a scheme with a different number of parameters");
        return std::nullopt;
      }
      auto value = concrete(type, parameters[shape.parameters.size()]);
      if (!value)
        return std::nullopt;
      shape.parameters.push_back(std::move(*value));
    }
  }
  if (shape.parameters.size() != parameters.size()) {
    fail("a scheme with a different number of parameters");
    return std::nullopt;
  }
  if (scheme.result && result) {
    const auto types = apply(*scheme.result);
    if (!types || types->size() != 1)
      return std::nullopt;
    shape.result = concrete(types->front(), *result);
    if (!shape.result)
      return std::nullopt;
  }

  // Number the lifetimes in signature order.
  std::vector<Region> positionOf(next + 1, staticRegion);
  const auto number = [&](Region region, bool unwritten) {
    if (region == staticRegion || positionOf[region] != staticRegion)
      return;
    shape.unwritten.push_back(unwritten);
    positionOf[region] = static_cast<Region>(shape.unwritten.size());
  };
  for (const Own &one : own) {
    number(one.region, !one.written);
    shape.names.push_back(one.name);
  }
  const auto slotsOf = [&](GenericParameterId id) {
    std::vector<Region> regions;
    if (const auto bound = substitution.types.find(id);
        bound != substitution.types.end())
      flatten(bound->second, regions);
    return regions;
  };
  for (const SchemeTypeParameter &parameter : scheme.typeParameters)
    for (const Region region : slotsOf(parameter.id))
      number(region, true);
  const auto finish = [&](Typed &value) {
    for (Region &region : value.regions) {
      // A lifetime of a callable's signature that reaches a parameter.
      if (region != staticRegion && positionOf[region] == staticRegion) {
        shape.callable = true;
        number(region, true);
      }
      region = positionOf[region];
    }
  };
  if (shape.receiver)
    finish(*shape.receiver);
  for (Typed &value : shape.parameters)
    finish(value);
  if (shape.result)
    finish(*shape.result);
  for (const auto &[longer, shorter] : bounds) {
    if (positionOf[shorter] == staticRegion ||
        (longer != staticRegion && positionOf[longer] == staticRegion)) {
      fail("a specialization bounded by a lifetime without a slot");
      return std::nullopt;
    }
    shape.declared.emplace_back(positionOf[longer], positionOf[shorter]);
  }
  for (const SchemeOutlives &relation : scheme.declared) {
    const auto regionsOf = [&](SchemeRegion region) -> std::vector<Region> {
      if (const auto lanes = laneRegions.find(region);
          lanes != laneRegions.end())
        return lanes->second;
      return {substitution.regions[region]};
    };
    const std::vector<Region> longer =
        std::holds_alternative<SchemeRegion>(relation.longer)
            ? regionsOf(std::get<SchemeRegion>(relation.longer))
            : slotsOf(std::get<GenericParameterId>(relation.longer));
    for (const Region from : longer)
      for (const Region to : regionsOf(relation.shorter))
        if (positionOf[from] != positionOf[to])
          shape.declared.emplace_back(positionOf[from], positionOf[to]);
  }
  return shape;
}

Typed renamed(const Typed &shape, const std::vector<Region> &regions) {
  Typed result = shape;
  for (Region &region : result.regions)
    region = region == staticRegion ? staticRegion : regions[region - 1];
  return result;
}

std::vector<std::pair<SchemeMember, Typed>>
TypeTable::members(const Typed &object) {
  Members result = memberShape(object.type);
  for (auto &[member, value] : result)
    value = renamed(value, object.regions);
  return result;
}

Typed TypeTable::field(const Typed &object, SymbolId symbol) {
  if (object.type.kind != Kind::Class && object.type.kind != Kind::Enum)
    return {};
  const Members &shapes = memberShape(object.type);
  for (const auto &[member, shape] : shapes)
    if (member.kind == SchemeMember::Kind::Field && member.selection == symbol)
      return renamed(shape, object.regions);
  if (object.type.kind == Kind::Enum)
    if (const auto element = payloadOf(symbol))
      return payload(object, element->first, element->second);
  for (const auto &[member, shape] : shapes)
    if (member.kind == SchemeMember::Kind::Base)
      if (Typed found = field(renamed(shape, object.regions), symbol);
          found.type.kind != Kind::Unknown)
        return found;
  return {};
}

std::optional<std::pair<std::size_t, std::size_t>>
TypeTable::payloadOf(SymbolId symbol) const {
  const auto found = payloads.find(symbol);
  if (found == payloads.end())
    return std::nullopt;
  return found->second;
}

Typed TypeTable::payload(const Typed &object, std::size_t variant,
                         std::size_t element) {
  for (const auto &[member, shape] : memberShape(object.type))
    if (member.kind == SchemeMember::Kind::Payload &&
        member.selection == variant && member.element == element)
      return renamed(shape, object.regions);
  fail("a payload its enum's scheme does not list");
  return {};
}

Typed TypeTable::base(const Typed &object, std::size_t position) {
  for (const auto &[member, shape] : memberShape(object.type))
    if (member.kind == SchemeMember::Kind::Base && member.selection == position)
      return renamed(shape, object.regions);
  fail("a base its class's scheme does not list");
  return {};
}

void TypeTable::observe(const Typed &value,
                        const std::function<void(Region)> &mark,
                        std::vector<std::size_t> &path) {
  if (value.regions.empty())
    return;
  const auto everything = [&] {
    for (const Region region : value.regions)
      mark(region);
  };
  switch (value.type.kind) {
  case Kind::Array:
  case Kind::UniqueOwner:
  case Kind::SharedPointer:
  case Kind::TypePack:
    for (std::size_t i = 0; i < value.type.arguments.size(); ++i)
      observe(argument(value, i), mark, path);
    return;
  case Kind::Lambda:
    // Captures are destroyed one by one; a captured reference is not.
    for (std::size_t i = 0; i < captures(value.type); ++i)
      observe(capture(value, i), mark, path);
    return;
  case Kind::Class:
  case Kind::Enum: {
    const RegionScheme *scheme = declaration(value.type);
    if (!scheme ||
        (scheme->destructor.written && !scheme->destructor.unobserved)) {
      everything();
      return;
    }
    const auto instance = value.type.kind == Kind::Class
                              ? program.findClassByType(value.type)
                              : program.classInstances().end();
    const bool open = instance != program.classInstances().end() &&
                      (instance->polymorphic || instance->abstract);
    const std::size_t id = value.type.kind == Kind::Class
                               ? value.type.classId * 2
                               : value.type.enumId * 2 + 1;
    // Another class may stand behind a polymorphic one.
    if (open || path.size() >= depthLimit ||
        std::count(path.begin(), path.end(), id) > 2) {
      everything();
      return;
    }
    path.push_back(id);
    for (const auto &[member, inner] : members(value))
      observe(inner, mark, path);
    // A destructor that promises not to look at the elements still destroys
    // them, and they are judged by their own destructors.
    if (scheme->destructor.written)
      for (std::size_t i = 0; i < value.type.arguments.size(); ++i)
        observe(argument(value, i), mark, path);
    path.pop_back();
    return;
  }
  default:
    // References, views, pointers and scalars are not destroyed.
    return;
  }
}

const std::vector<bool> &TypeTable::observed(const SemanticType &type) {
  const auto found = observations.find(type);
  if (found != observations.end())
    return found->second;
  const std::size_t count = slots(type);
  std::vector<bool> result(count, false);
  if (count != 0) {
    // Slot numbers stand for regions.
    Typed value{.type = type};
    for (Region i = 0; i < count; ++i)
      value.regions.push_back(i + 1);
    std::vector<std::size_t> path;
    observe(
        value,
        [&](Region region) {
          if (region != staticRegion && region <= count)
            result[region - 1] = true;
        },
        path);
  }
  return observations.try_emplace(type, std::move(result)).first->second;
}

void TypeTable::findWriters(const Typed &value, std::vector<Projection> &path,
                            std::vector<std::size_t> &classes,
                            std::vector<std::vector<Projection>> &found) {
  const auto inner = [&](const Typed &child, Projection step) {
    path.push_back(step);
    findWriters(child, path, classes, found);
    path.pop_back();
  };
  switch (value.type.kind) {
  case Kind::Array:
  case Kind::TypePack:
    for (std::size_t i = 0; i < value.type.arguments.size(); ++i)
      inner(argument(value, i), {.kind = Projection::Kind::Element});
    return;
  case Kind::UniqueOwner:
  case Kind::SharedPointer:
    if (!value.type.arguments.empty())
      inner(argument(value, 0), {.kind = Projection::Kind::Owner});
    return;
  case Kind::Lambda:
    for (std::size_t i = 0; i < captures(value.type); ++i)
      inner(capture(value, i), {.kind = Projection::Kind::Part, .id = i});
    return;
  case Kind::Class:
  case Kind::Enum: {
    const RegionScheme *scheme = declaration(value.type);
    if (!scheme)
      return;
    const std::size_t id = value.type.kind == Kind::Class
                               ? value.type.classId * 2
                               : value.type.enumId * 2 + 1;
    if ((scheme->destructor.written && !scheme->destructor.unobserved) ||
        classes.size() >= depthLimit ||
        std::find(classes.begin(), classes.end(), id) != classes.end()) {
      found.push_back(path);
      return;
    }
    classes.push_back(id);
    for (const auto &[member, child] : members(value))
      inner(child, member.kind == SchemeMember::Kind::Base
                       ? basePart(member.selection)
                   : member.kind == SchemeMember::Kind::Field
                       ? fieldPart(member.selection)
                       : payloadPart(member.selection, member.element));
    classes.pop_back();
    return;
  }
  default:
    return;
  }
}

const std::vector<std::vector<Projection>> &
TypeTable::writingParts(const SemanticType &type) {
  const auto known = writers.find(type);
  if (known != writers.end())
    return known->second;
  std::vector<std::vector<Projection>> found;
  Typed value{.type = type};
  value.regions.assign(slots(type), staticRegion);
  std::vector<Projection> path;
  std::vector<std::size_t> classes;
  findWriters(value, path, classes, found);
  return writers.try_emplace(type, std::move(found)).first->second;
}

bool sameShape(const SemanticType &a, const SemanticType &b) {
  if (a.kind != b.kind || a.classId != b.classId || a.enumId != b.enumId ||
      a.lambdaId != b.lambdaId || a.arguments.size() != b.arguments.size())
    return false;
  if (a.kind == Kind::FunctionSignature || a.kind == Kind::Lambda ||
      a.kind == Kind::Function || a.kind == Kind::FunctionItem ||
      a.kind == Kind::NativeFunction)
    return true;
  for (std::size_t i = 0; i < a.arguments.size(); ++i)
    if (!sameShape(a.arguments[i], b.arguments[i]))
      return false;
  return true;
}

} // namespace lang::regions
