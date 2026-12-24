#include "types.h"

#include <algorithm>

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

// The regions a class or enum scheme gives its type, in order.
bool ownRegion(const RegionScheme &scheme, std::size_t index) {
  return scheme.regions[index].kind == SchemeRegionKind::Declared ||
         scheme.regions[index].kind == SchemeRegionKind::Elided;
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

TypeTable::TypeTable(const MirProgram &program,
                     const RegionSchemeSource &schemes)
    : program(program), schemes(schemes) {
  for (const MirPayloadEnum &payload : program.payloadEnums())
    for (const MirPayloadEnumVariant &variant : payload.variants)
      for (std::size_t i = 0; i < variant.payloadSymbols.size(); ++i)
        payloads.try_emplace(variant.payloadSymbols[i], variant.variantIndex,
                             i);
}

const RegionScheme *TypeTable::scheme(SchemeOwner::Kind kind, std::size_t id) {
  const RegionScheme *found = schemes.find({.kind = kind, .id = id});
  if (!found) {
    static constexpr std::string_view names[] = {
        "function", "constructor", "destructor", "class",
        "enum",     "lambda",      "variable"};
    fail("no lifetime scheme for a " +
         std::string(names[static_cast<std::size_t>(kind)]));
    return nullptr;
  }
  if (found->incomplete) {
    fail("incomplete lifetime scheme: " + *found->incomplete);
    return nullptr;
  }
  return found;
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
      nested(type.arguments.front(),
             type.referenceAccess == AccessMode::Mutable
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
    for (std::size_t i = 0; i < scheme->regions.size(); ++i)
      if (ownRegion(*scheme, i))
        own(scheme->regions[i].variance == RegionVariance::Unused
                ? RegionVariance::Invariant
                : scheme->regions[i].variance);
    for (std::size_t i = 0; i < type.arguments.size(); ++i) {
      // A pack is the last parameter and takes the remaining arguments.
      const auto &parameters = scheme->typeParameters;
      nested(type.arguments[i],
             parameters.empty()
                 ? RegionVariance::Invariant
                 : parameters[std::min(i, parameters.size() - 1)].variance);
    }
    break;
  }
  case Kind::Lambda: {
    const MirLambdaInstance *lambda = program.findLambdaForType(type);
    if (!lambda) {
      fail("a closure without its definition");
      break;
    }
    for (std::size_t i = 0; i < lambda->captureTypes.size(); ++i) {
      SemanticType capture = lambda->captureTypes[i];
      const LambdaCaptureMode mode = i < lambda->captureModes.size()
                                         ? lambda->captureModes[i]
                                         : LambdaCaptureMode::Copy;
      if ((mode == LambdaCaptureMode::BorrowRead ||
           mode == LambdaCaptureMode::BorrowMut) &&
          capture.kind != Kind::Reference)
        capture = SemanticType::referenceTo(
            std::move(capture), mode == LambdaCaptureMode::BorrowMut
                                    ? AccessMode::Mutable
                                    : AccessMode::ReadOnly);
      nested(capture, RegionVariance::Covariant);
    }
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

Substitution TypeTable::within(const Typed &object,
                               const RegionScheme &scheme) {
  Substitution result;
  result.regions.assign(scheme.regions.size(), staticRegion);
  std::size_t next = 0;
  for (std::size_t i = 0; i < scheme.regions.size(); ++i)
    if (ownRegion(scheme, i) && next < object.regions.size())
      result.regions[i] = object.regions[next++];
  const std::size_t count = scheme.typeParameters.size();
  for (std::size_t i = 0; i < object.type.arguments.size() && count != 0; ++i)
    result.parameters[scheme.typeParameters[std::min(i, count - 1)].id]
        .push_back(argument(object, i));
  for (const SchemeTypeParameter &parameter : scheme.typeParameters)
    // An empty pack still has a binding.
    result.parameters.try_emplace(parameter.id);
  return result;
}

void TypeTable::bind(const RegionType &pattern, const SemanticType &actual,
                     Substitution &substitution,
                     const std::function<Region()> &fresh) {
  const auto bindParameter = [&](GenericParameterId id,
                                 const SemanticType &type,
                                 std::size_t element) {
    auto &bound = substitution.parameters[id];
    if (bound.size() > element)
      return;
    if (bound.size() != element) {
      fail("a parameter pack bound out of order");
      return;
    }
    Typed value{.type = type};
    const std::size_t count = slots(type);
    for (std::size_t i = 0; i < count; ++i)
      value.regions.push_back(fresh());
    bound.push_back(std::move(value));
  };
  const SemanticType &type = pattern.erased;
  if (type.kind == Kind::TypeParameter) {
    bindParameter(type.genericParameterId, actual,
                  pattern.packExpansion ? substitution.element : 0);
    return;
  }
  if (type.kind == Kind::TypePack && !type.concretePack) {
    if (actual.kind == Kind::TypePack)
      for (std::size_t i = 0; i < actual.arguments.size(); ++i)
        bindParameter(type.genericParameterId, actual.arguments[i], i);
    else
      bindParameter(type.genericParameterId, actual, substitution.element);
    return;
  }
  for (std::size_t i = 0; i < pattern.arguments.size(); ++i) {
    const SemanticType &inner = pattern.arguments[i].erased;
    if (inner.kind == Kind::TypePack && !inner.concretePack) {
      substitution.parameters.try_emplace(inner.genericParameterId);
      for (std::size_t j = i; j < actual.arguments.size(); ++j)
        bindParameter(inner.genericParameterId, actual.arguments[j], j - i);
      return;
    }
    if (i < actual.arguments.size() && type.kind == actual.kind)
      bind(pattern.arguments[i], actual.arguments[i], substitution, fresh);
  }
}

Typed TypeTable::instantiate(const RegionType &pattern,
                             const Substitution &substitution) {
  const SemanticType &type = pattern.erased;
  const auto parameter = [&](GenericParameterId id) -> Typed {
    const auto found = substitution.parameters.find(id);
    if (found == substitution.parameters.end() || found->second.empty()) {
      fail("a type parameter without a type");
      return {};
    }
    const std::size_t element =
        found->second.size() > 1 ? substitution.element : 0;
    if (element >= found->second.size()) {
      fail("a parameter pack without the element");
      return {};
    }
    return found->second[element];
  };
  if (type.kind == Kind::TypeParameter ||
      (type.kind == Kind::TypePack && !type.concretePack)) {
    if (type.projectionConcept != 0)
      fail("a projected type parameter");
    return parameter(type.genericParameterId);
  }

  Typed result;
  result.type = type;
  if (type.kind == Kind::FunctionSignature || type.kind == Kind::Function ||
      type.kind == Kind::FunctionItem || type.kind == Kind::NativeFunction)
    return result;
  for (const SchemeRegion region : pattern.regions)
    result.regions.push_back(region < substitution.regions.size()
                                 ? substitution.regions[region]
                                 : staticRegion);
  result.type.arguments = {};
  for (std::size_t i = 0; i < type.arguments.size(); ++i) {
    const RegionType plain{.erased = type.arguments[i]};
    const RegionType &inner =
        i < pattern.arguments.size() ? pattern.arguments[i] : plain;
    const auto append = [&](Typed value) {
      result.type.arguments.emplace_back(std::move(value.type));
      result.regions.insert(result.regions.end(), value.regions.begin(),
                            value.regions.end());
    };
    if (inner.erased.kind == Kind::TypePack && !inner.erased.concretePack) {
      const auto found =
          substitution.parameters.find(inner.erased.genericParameterId);
      if (found == substitution.parameters.end())
        fail("a parameter pack without its types");
      else
        for (const Typed &element : found->second)
          append(element);
      continue;
    }
    append(instantiate(inner, substitution));
  }
  if (result.regions.size() != slots(result.type)) {
    fail("a scheme type whose slots differ from its concrete type");
    result.regions.resize(slots(result.type), staticRegion);
  }
  return result;
}

std::vector<std::pair<SchemeMember, Typed>>
TypeTable::members(const Typed &object) {
  std::vector<std::pair<SchemeMember, Typed>> result;
  const RegionScheme *scheme = declaration(object.type);
  if (!scheme)
    return result;
  const Substitution substitution = within(object, *scheme);
  for (const SchemeMember &member : scheme->members)
    result.emplace_back(member, instantiate(member.type, substitution));
  return result;
}

Typed TypeTable::field(const Typed &object, SymbolId symbol) {
  const RegionScheme *scheme = declaration(object.type);
  if (!scheme)
    return {};
  for (const SchemeMember &member : scheme->members)
    if (member.kind == SchemeMember::Kind::Field && member.selection == symbol)
      return instantiate(member.type, within(object, *scheme));
  if (object.type.kind == Kind::Enum)
    if (const auto element = payloadOf(symbol))
      return payload(object, element->first, element->second);
  for (const SchemeMember &member : scheme->members)
    if (member.kind == SchemeMember::Kind::Base) {
      const Typed inner = instantiate(member.type, within(object, *scheme));
      const RegionScheme *base = declaration(inner.type);
      if (base &&
          std::any_of(base->members.begin(), base->members.end(),
                      [&](const SchemeMember &other) {
                        return other.kind != SchemeMember::Kind::Payload &&
                               (other.kind == SchemeMember::Kind::Base ||
                                other.selection == symbol);
                      })) {
        Typed found = field(inner, symbol);
        if (found.type.kind != Kind::Unknown)
          return found;
      }
    }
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
  const RegionScheme *scheme = declaration(object.type);
  if (!scheme)
    return {};
  for (const SchemeMember &member : scheme->members)
    if (member.kind == SchemeMember::Kind::Payload &&
        member.selection == variant && member.element == element)
      return instantiate(member.type, within(object, *scheme));
  fail("a payload its enum's scheme does not list");
  return {};
}

Typed TypeTable::base(const Typed &object, std::size_t position) {
  const RegionScheme *scheme = declaration(object.type);
  if (!scheme)
    return {};
  for (const SchemeMember &member : scheme->members)
    if (member.kind == SchemeMember::Kind::Base && member.selection == position)
      return instantiate(member.type, within(object, *scheme));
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
  case Kind::Lambda: {
    // Captures are destroyed one by one.
    const MirLambdaInstance *lambda = program.findLambdaForType(value.type);
    const TypeLayout outer = layout(value.type);
    for (std::size_t i = 0; lambda && i < outer.offsets.size(); ++i) {
      if (i < lambda->captureModes.size() &&
          (lambda->captureModes[i] == LambdaCaptureMode::BorrowRead ||
           lambda->captureModes[i] == LambdaCaptureMode::BorrowMut))
        continue;
      Typed capture{.type = lambda->captureTypes[i]};
      const std::size_t count = slots(capture.type);
      capture.regions.assign(
          value.regions.begin() + static_cast<std::ptrdiff_t>(outer.offsets[i]),
          value.regions.begin() +
              static_cast<std::ptrdiff_t>(outer.offsets[i] + count));
      observe(capture, mark, path);
    }
    return;
  }
  case Kind::Class:
  case Kind::Enum: {
    const RegionScheme *scheme = declaration(value.type);
    if (!scheme || (scheme->destructor.written &&
                    !scheme->destructor.unobserved)) {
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
