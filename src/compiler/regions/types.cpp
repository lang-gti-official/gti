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

// How a class such as `function_ptr<R(Args...)>` depends on the whole
// signature. One that lets it be changed uses its parameters both ways.
RegionVariance signatureVariance(const RegionScheme &scheme,
                                 const RegionType &pattern) {
  const auto varianceOf = [&](const SemanticType &type) {
    for (const SchemeTypeParameter &parameter : scheme.typeParameters)
      if (isParameter(type) && parameter.id == type.genericParameterId)
        return parameter.variance;
    return RegionVariance::Invariant;
  };
  if (pattern.arguments.size() < 2)
    return pattern.arguments.empty()
               ? RegionVariance::Invariant
               : varianceOf(pattern.arguments.front().erased);
  for (std::size_t i = 1; i < pattern.arguments.size(); ++i)
    if (varianceOf(pattern.arguments[i].erased) !=
        RegionVariance::Contravariant)
      return RegionVariance::Invariant;
  return RegionVariance::Covariant;
}

// Semantic variance analysis follows fields, bases, payloads and storage
// capabilities. Use its positive signature fact; !held alone also includes
// unused parameters and opaque polymorphic dependencies.
bool onlyInSignatures(const RegionScheme &scheme,
                      GenericParameterId parameter) {
  return std::ranges::any_of(
      scheme.typeParameters, [&](const SchemeTypeParameter &use) {
        return use.id == parameter && use.signature && !use.held &&
               use.variance != RegionVariance::Unused;
      });
}

// Gives each place of a signature a number of its own. False if each had one.
bool splitSignatures(RegionType &type, const RegionSource &fresh) {
  bool found = false;
  std::unordered_set<Region> seen;
  const std::function<void(RegionType &, bool)> visit = [&](RegionType &part,
                                                            bool inside) {
    if (isSignature(part.erased.kind)) {
      if (part.erased.kind != Kind::FunctionSignature)
        return;
      inside = true;
    }
    if (inside)
      for (Region &region : part.regions)
        if (region != staticRegion && !seen.insert(region).second) {
          region = fresh();
          found = true;
        }
    for (RegionType &argument : part.arguments)
      visit(argument, inside);
  };
  visit(type, false);
  return found;
}

// Where a closure type lists its captures.
std::size_t firstCapture(const SemanticType &closure) {
  return 1 + closure.lambdaParameterCount;
}

// Nesting past this depth belongs to a type that keeps growing (`Node<T>`
// holding `Node<Two<T>>`); the answer then assumes the worst. A class
// with a destructor of its own is answered before the limit is asked, so such
// a chain may be one class longer than one without.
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

TypeTable::TypeTable(const MirProgram &program, RegionSchemeProvider &schemes,
                     bool observe)
    : program(program), schemes(schemes), invocationContexts(observe) {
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
  return remember(layouts, layoutFailures, type,
                  [&] { return makeLayout(type); });
}

TypeLayout TypeTable::makeLayout(const SemanticType &type) {
  TypeLayout result;
  const auto own = [&](RegionVariance variance) {
    ++result.own;
    ++result.count;
    result.variance.push_back(variance);
    result.kinds.push_back(SlotKind::Value);
    result.carriers.push_back(0);
  };
  const auto nested = [&](const SemanticType &child, RegionVariance outer) {
    const TypeLayout inner = layout(child);
    result.offsets.push_back(result.count);
    result.count += inner.count;
    for (const RegionVariance variance : inner.variance)
      result.variance.push_back(compose(outer, variance));
    for (const SlotKind kind : inner.kinds)
      result.kinds.push_back(kind != SlotKind::Value &&
                                     outer != RegionVariance::Covariant
                                 ? SlotKind::FixedCallable
                                 : kind);
    for (const std::size_t carrier : inner.carriers)
      result.carriers.push_back(outer == RegionVariance::Covariant ? carrier
                                                                   : 0);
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
  // A function without captures borrows nothing.
  case Kind::Function:
  case Kind::FunctionItem:
  case Kind::NativeFunction:
    break;
  case Kind::FunctionSignature:
    for (const SemanticType &argument : type.arguments)
      nested(argument, RegionVariance::Invariant);
    for (SlotKind &kind : result.kinds)
      kind = kind == SlotKind::Value ? SlotKind::Callable
                                     : SlotKind::FixedCallable;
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
              // Nothing depends on such an argument, so LC-4 sets no limit for
              // it. Covariant is stricter, and enough for the types around it.
              variance = scheme->storesNothing &&
                                 parameter.variance == RegionVariance::Unused
                             ? RegionVariance::Covariant
                             : parameter.variance;
      if (!open.empty() && type.arguments[i].kind == Kind::FunctionSignature)
        if (const RegionType &pattern = open[std::min(i, open.size() - 1)];
            pattern.erased.kind == Kind::FunctionSignature)
          variance = signatureVariance(*scheme, pattern);
      nested(type.arguments[i], variance);
      if (!open.empty() && !this->open(type))
        if (const SemanticType &pattern =
                open[std::min(i, open.size() - 1)].erased;
            isParameter(pattern) && !pattern.isAssociatedTypeProjection() &&
            onlyInSignatures(*scheme, pattern.genericParameterId)) {
          carriers.push_back(type);
          for (std::size_t slot = result.offsets.back(); slot < result.count;
               ++slot)
            if (result.kinds[slot] == SlotKind::Value) {
              const RegionVariance slotVariance = result.variance[slot];
              result.kinds[slot] =
                  slotVariance == RegionVariance::Covariant
                      ? SlotKind::CovariantCallable
                  : slotVariance == RegionVariance::Contravariant
                      ? SlotKind::ContravariantCallable
                      : SlotKind::FixedCallable;
              result.carriers[slot] =
                  result.kinds[slot] == SlotKind::FixedCallable
                      ? carriers.size()
                      : 0;
            }
        }
      if (type.arguments[i].kind == Kind::FunctionSignature &&
          variance != RegionVariance::Covariant) {
        carriers.push_back(type);
        for (std::size_t slot = result.offsets.back(); slot < result.count;
             ++slot)
          result.carriers[slot] = carriers.size();
      }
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

void TypeTable::flatten(const RegionType &type, std::vector<Region> &regions,
                        bool numbered) const {
  const std::function<void(const RegionType &, std::unordered_set<Region>)>
      visit = [&](const RegionType &part, std::unordered_set<Region> bound) {
        if (isSignature(part.erased.kind)) {
          if (part.erased.kind != Kind::FunctionSignature)
            return;
          const auto &own = part.binder.printable().regions;
          if (!numbered)
            bound.insert(own.begin(), own.end());
        }
        for (const Region region : part.regions)
          regions.push_back(bound.contains(region) ? boundRegion : region);
        const std::size_t first =
            part.erased.kind == Kind::Lambda ? firstCapture(part.erased) : 0;
        for (std::size_t i = first; i < part.arguments.size(); ++i)
          visit(part.arguments[i], bound);
      };
  visit(type, {});
}

namespace {

std::unordered_set<Region> boundRegions(const RegionType &type) {
  std::unordered_set<Region> found;
  const std::function<void(const RegionType &)> visit =
      [&](const RegionType &part) {
        const auto &regions = part.binder.printable().regions;
        found.insert(regions.begin(), regions.end());
        for (const RegionType &argument : part.arguments)
          visit(argument);
      };
  visit(type);
  return found;
}

// What a signature says, without the numbers of its lifetimes. In generic code
// an unwritten result has a lifetime of its own, and everything the arguments
// hold bounds it. What is behind a reference outlives the reference's own, so
// that one says enough; and with one supplier the result's is the supplier's.
std::string spelled(const RegionType &signature) {
  std::unordered_map<Region, Region> supplier;
  std::set<std::pair<Region, Region>> implied;
  const auto stronger = [&](const std::vector<SchemeOutlives> &bounds,
                            const SchemeOutlives &bound) {
    const Region *longer = std::get_if<SchemeRegion>(&bound.longer);
    return longer &&
           std::ranges::any_of(bounds, [&](const SchemeOutlives &other) {
             const Region *through = std::get_if<SchemeRegion>(&other.longer);
             return through && other.shorter == bound.shorter &&
                    implied.contains({*longer, *through});
           });
  };
  const std::function<void(const RegionType &)> collect =
      [&](const RegionType &part) {
        if (isSignature(part.erased.kind) && !part.arguments.empty()) {
          std::unordered_set<Region> given;
          const std::function<void(const RegionType &)> names =
              [&](const RegionType &one) {
                given.insert(one.regions.begin(), one.regions.end());
                if (one.erased.kind == Kind::Reference && !one.regions.empty())
                  for (const Region inner : one.arguments.front().regions)
                    if (inner != one.regions.front())
                      implied.emplace(inner, one.regions.front());
                for (const RegionType &argument : one.arguments)
                  names(argument);
              };
          for (std::size_t i = 1; i < part.arguments.size(); ++i)
            names(part.arguments[i]);
          const auto &regions = part.binder.printable().regions;
          const auto &bounds = part.binder.printable().bounds;
          for (const Region region : regions) {
            const SchemeOutlives *only = nullptr;
            std::size_t count = 0;
            for (const SchemeOutlives &bound : bounds) {
              const Region *longer = std::get_if<SchemeRegion>(&bound.longer);
              if (bound.shorter == region && stronger(bounds, bound))
                continue;
              if (bound.shorter == region || (longer && *longer == region)) {
                ++count;
                only = bound.shorter == region && longer ? &bound : nullptr;
              }
            }
            if (count == 1 && only && !given.contains(region))
              supplier.emplace(region, std::get<SchemeRegion>(only->longer));
          }
        }
        for (const RegionType &argument : part.arguments)
          collect(argument);
      };
  collect(signature);
  std::unordered_map<Region, std::size_t> numbers;
  const auto number = [&](Region region) {
    if (const auto found = supplier.find(region); found != supplier.end())
      region = found->second;
    if (region == staticRegion)
      return std::string("static");
    return std::to_string(
        numbers.emplace(region, numbers.size()).first->second);
  };
  const std::function<std::string(const RegionType &)> spell =
      [&](const RegionType &part) {
        std::string text = "(";
        for (const Region region : part.regions)
          text += number(region) + " ";
        for (const RegionType &argument : part.arguments)
          text += spell(argument);
        std::set<std::string> bounds;
        for (const SchemeOutlives &bound : part.binder.printable().bounds) {
          const Region *longer = std::get_if<SchemeRegion>(&bound.longer);
          if (longer && (supplier.contains(bound.shorter) ||
                         stronger(part.binder.printable().bounds, bound)))
            continue;
          // A type parameter has no lifetimes to compare here.
          bounds.insert((longer ? number(*longer) : std::string("?")) + ":" +
                        number(bound.shorter));
        }
        // A lifetime of one call is not one of each call inside it. What the
        // whole signature binds can be missing there, where its type comes from
        // a pattern.
        if (&part != &signature)
          for (const Region region : part.binder.printable().regions)
            if (!supplier.contains(region))
              bounds.insert("binds " + number(region));
        for (const std::string &bound : bounds)
          text += bound + " ";
        return text + ")";
      };
  return spell(signature);
}

// The pattern of a specialization names a signature's lifetimes, but not what
// the signature says about them. `object` is the type that it matched.
void completePattern(RegionType &type, const RegionType &object) {
  const auto &own = type.binder.printable();
  const auto &all = object.binder.printable().regions;
  if (isSignature(type.erased.kind) && !own.regions.empty() &&
      own.bounds.empty() &&
      std::ranges::all_of(own.regions, [&](Region region) {
        return std::ranges::find(all, region) != all.end();
      }))
    type.binder = object.binder;
  for (std::size_t i = 0;
       i < std::min(type.arguments.size(), object.arguments.size()); ++i)
    completePattern(type.arguments[i], object.arguments[i]);
}

} // namespace

void TypeTable::checkSignatures(const RegionType &type,
                                const std::unordered_set<Region> &fresh,
                                bool outside) {
  if (type.erased.kind == Kind::Lambda || !isSignature(type.erased.kind)) {
    // The scheme of a closure states its call.
    const std::size_t first =
        type.erased.kind == Kind::Lambda ? firstCapture(type.erased) : 0;
    for (std::size_t i = first; i < type.arguments.size(); ++i)
      checkSignatures(type.arguments[i], fresh, outside);
    return;
  }
  // The same type with nothing written. Its signatures bind every lifetime
  // that they name, except those that are `static` there as well.
  Region next = 0;
  const RegionTypes plain =
      schemes.freshRegionType(type.erased, [&] { return ++next; });
  if (plain.incomplete || plain.types.size() != 1) {
    fail("a signature without lifetimes" +
         (plain.incomplete ? ": " + *plain.incomplete : std::string()));
    return;
  }
  bool same = true;
  // What the unwritten signature has where this one names a lifetime.
  std::unordered_map<Region, std::unordered_set<Region>> named;
  const std::function<void(const RegionType &, const RegionType &,
                           std::unordered_set<Region>)>
      visit = [&](const RegionType &own, const RegionType &other,
                  std::unordered_set<Region> bound) {
        if (own.regions.size() != other.regions.size() ||
            own.arguments.size() != other.arguments.size()) {
          same = false;
          return;
        }
        if (isSignature(own.erased.kind)) {
          const auto &regions = own.binder.printable().regions;
          bound.insert(regions.begin(), regions.end());
        }
        for (std::size_t i = 0; i < own.regions.size(); ++i)
          if (own.regions[i] != boundRegion &&
              (own.regions[i] == staticRegion
                   ? other.regions[i] != staticRegion
                   : !bound.contains(own.regions[i]))) {
            same &= outside;
            named[other.regions[i]].insert(own.regions[i]);
          }
        for (std::size_t i = 0; i < own.arguments.size(); ++i)
          visit(own.arguments[i], other.arguments[i], bound);
      };
  visit(type, plain.types.front(), fresh);
  // What a signature says about the lifetimes that it binds itself.
  if (named.empty()) {
    if (!type.binder.empty() && spelled(type) != spelled(plain.types.front()))
      same = false;
  } else {
    // Calls through the callable provide what the unwritten signature says. A
    // result that names a lifetime can do with less.
    std::unordered_set<Region> once;
    const std::function<void(const RegionType &)> repeats =
        [&](const RegionType &part) {
          const auto &own = type.binder.printable().regions;
          for (const Region region : part.regions)
            if (std::ranges::find(own, region) != own.end() &&
                !once.insert(region).second)
              same = false;
          for (const RegionType &argument : part.arguments)
            repeats(argument);
        };
    repeats(type);
    for (const SchemeOutlives &bound :
         plain.types.front().binder.printable().bounds)
      if (named.contains(bound.shorter))
        same = false;
  }
  if (!same)
    fail("a callable's signature that names a lifetime from outside or relates "
         "its own");
}

std::optional<Typed> TypeTable::written(const SignatureShape &body,
                                        const RegionType &type) {
  // Away from every number that a body writes.
  Region next = Region{1} << 30;
  const RegionTypes applied = schemes.substituteRegionTypes(
      {type}, body.substitution, {}, [&] { return ++next; });
  if (applied.incomplete || applied.types.size() != 1) {
    fail("a written type without lifetimes" +
         (applied.incomplete ? ": " + *applied.incomplete : std::string()));
    return std::nullopt;
  }
  checkSignatures(applied.types.front(), {}, true);
  Typed result{.type = applied.types.front().erased};
  flatten(applied.types.front(), result.regions);
  return result;
}

std::optional<Typed>
TypeTable::concrete(const RegionType &type, const SemanticType &actual,
                    const std::unordered_set<Region> &fresh) {
  checkSignatures(type, fresh, true);
  Typed result{.type = actual};
  flatten(type, result.regions, true);
  if (!sameShape(type.erased, actual) ||
      result.regions.size() != slots(actual)) {
    fail("a scheme that does not describe the concrete type");
    return std::nullopt;
  }
  return result;
}

const TypeTable::Members &TypeTable::memberShape(const SemanticType &type) {
  return remember(memberShapes, typeFailures, type,
                  [&] { return makeMembers(type); });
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
  // The object's slots by the number `fresh` gave them. A specialization's
  // own slot can repeat one of its argument's. Its constructors' signatures
  // join the two, so either one stands for both here.
  std::vector<Region> numbers;
  flatten(actual.types.front(), numbers, true);
  if (numbers.size() != slots(type)) {
    fail("a scheme that does not describe the concrete type");
    return result;
  }
  RegionSubstitution substitution;
  RegionBindingRemainder remainder;
  if (!bindRegionType(*scheme->receiver, actual.types.front(), substitution,
                      remainder)) {
    fail("a class scheme that does not describe its application");
    return result;
  }
  if (!remainder.bounds.empty()) {
    fail("a class argument whose signature relates its own lifetimes");
    return result;
  }
  // The type's own signatures bind these, and its members may name them.
  const std::unordered_set<Region> bound = boundRegions(actual.types.front());
  // A region that a member's signature binds belongs to no slot.
  for (SchemeRegion region = 1; region < scheme->regions.size(); ++region)
    if (!substitution.regions.contains(region)) {
      if (scheme->regions[region].kind != SchemeRegionKind::Bound)
        defect("a class lifetime that its own type does not list");
      substitution.regions.emplace(region, fresh());
    }
  std::vector<Region> slotOf;
  const std::vector<SlotKind> kinds = layout(type).kinds;
  // A lifetime that several places of the signature share: an object can have
  // another one in each, so the members are read with one number for each.
  RegionType split = actual.types.front();
  RegionSubstitution apart = substitution;
  const bool shared = splitSignatures(split, fresh);
  if (shared) {
    numbers.clear();
    flatten(split, numbers, true);
    apart = {};
    RegionBindingRemainder joined;
    if (!bindRegionType(*scheme->receiver, split, apart, joined)) {
      fail("a class scheme that does not describe its application");
      return result;
    }
    // A class written for one lifetime in two places can't tell them apart.
    const auto slotIn = [&](Region number) {
      return static_cast<std::size_t>(std::ranges::find(numbers, number) -
                                      numbers.begin());
    };
    for (const auto &[first, second] : joined.differing)
      if (slotIn(first) < numbers.size() && slotIn(second) < numbers.size() &&
          kinds[slotIn(first)] != SlotKind::Value)
        joinedSlots[type].emplace_back(slotIn(first), slotIn(second));
    for (const auto &[region, number] : substitution.regions)
      apart.regions.emplace(region, number);
  }
  for (const SchemeMember &member : scheme->members) {
    const RegionTypes applied =
        schemes.substituteRegionTypes({member.type}, substitution, {}, fresh);
    if (applied.incomplete || applied.types.size() != 1) {
      fail("a member without lifetimes" +
           (applied.incomplete ? ": " + *applied.incomplete : std::string()));
      continue;
    }
    checkSignatures(applied.types.front(), bound, true);
    Typed value{.type = applied.types.front().erased};
    if (shared) {
      const RegionTypes places =
          schemes.substituteRegionTypes({member.type}, apart, {}, fresh);
      if (places.incomplete || places.types.size() != 1) {
        fail("a member without lifetimes");
        continue;
      }
      flatten(places.types.front(), value.regions, true);
    } else {
      flatten(applied.types.front(), value.regions, true);
    }
    if (value.regions.size() != slots(value.type)) {
      fail("a scheme that does not describe the concrete type");
      continue;
    }
    slotOf.assign(next + 1, staticRegion);
    for (std::size_t i = 0; i < numbers.size(); ++i)
      slotOf[numbers[i]] = static_cast<Region>(i + 1);
    const std::vector<SlotKind> places = layout(value.type).kinds;
    for (std::size_t i = 0; i < value.regions.size(); ++i) {
      Region &region = value.regions[i];
      if (region == staticRegion)
        continue;
      region = slotOf[region];
      if (region != staticRegion)
        continue;
      // The signature of the member itself binds it.
      if (places[i] == SlotKind::Value)
        fail("a field whose type comes from a callable's signature");
      else
        region = boundRegion;
    }
    result.emplace_back(member, std::move(value));
  }
  return result;
}

std::vector<std::pair<Region, Region>> TypeTable::bounds(const Typed &object) {
  std::vector<std::pair<Region, Region>> result;
  const RegionScheme *scheme = declaration(object.type);
  if (!scheme || !scheme->receiver || scheme->declared.empty())
    return result;
  Region next = 0;
  const RegionTypes actual =
      schemes.freshRegionType(object.type, [&] { return ++next; });
  if (actual.incomplete) {
    defect("a type without lifetimes: " + *actual.incomplete);
    return result;
  }
  std::vector<Region> numbers;
  flatten(actual.types.front(), numbers, true);
  RegionSubstitution use;
  RegionBindingRemainder remainder;
  if (numbers.size() != object.regions.size() ||
      !bindRegionType(*scheme->receiver, actual.types.front(), use,
                      remainder)) {
    defect("a class scheme that does not describe its application");
    return result;
  }
  // Slots of the object by their number, and those of a term.
  const auto slot = [&](Region number) -> std::optional<Region> {
    const auto found = std::find(numbers.begin(), numbers.end(), number);
    if (number == staticRegion)
      return staticRegion;
    if (found == numbers.end())
      return std::nullopt;
    return object.regions[static_cast<std::size_t>(found - numbers.begin())];
  };
  const auto own = [&](SchemeRegion region) -> std::optional<Region> {
    if (region == staticSchemeRegion)
      return staticRegion;
    const auto bound = use.regions.find(region);
    return bound == use.regions.end() ? std::nullopt : slot(bound->second);
  };
  for (const SchemeOutlives &relation : scheme->declared) {
    const auto shorter = own(relation.shorter);
    if (!shorter)
      continue;
    std::vector<Region> longer;
    if (const auto *region = std::get_if<SchemeRegion>(&relation.longer)) {
      if (const auto one = own(*region))
        longer.push_back(*one);
    } else if (const auto type = use.types.find(
                   std::get<GenericParameterId>(relation.longer));
               type != use.types.end()) {
      std::vector<Region> inside;
      flatten(type->second, inside, true);
      for (const Region number : inside)
        if (const auto one = slot(number))
          longer.push_back(*one);
    }
    // Whatever a signature binds, the callable itself lives as long.
    for (const Region one : longer)
      if (one != boundRegion && *shorter != boundRegion)
        result.emplace_back(one, *shorter);
  }
  return result;
}

const SignatureShape *TypeTable::signature(const MirLambdaInstance &closure) {
  return signature({MirBodyKind::Lambda, closure.id}, [&] {
    const RegionScheme &found = schemes.lambdaScheme(closure.type);
    if (!found.incomplete)
      return makeSignature(found, &closure.type, {}, closure.parameterTypes,
                           &closure.returnType,
                           bindsCallables(MirBodyKind::Lambda, closure.id));
    fail("incomplete scheme of a lambda: " + *found.incomplete);
    return std::optional<SignatureShape>{};
  });
}

const SignatureShape *TypeTable::signature(
    SchemeOwner owner, MirBodyKind kind, std::size_t instance,
    const SemanticType *object, const std::vector<SemanticType> &typeArguments,
    const std::vector<SemanticType> &parameters, const SemanticType *result) {
  // A dispatch cache entry belongs to one concrete MIR method. Validate
  // the request even on a hit: sibling declarations can have identical
  // erased parameters and different lifetime obligations.
  const auto *method = kind == MirBodyKind::Function
                           ? program.findFunctionInstance(instance)
                           : nullptr;
  if (method && (method->virtualMethod || method->pureVirtual ||
                 method->overrideMethod)) {
    const auto *declaring =
        method->owner ? program.findClassInstance(*method->owner) : nullptr;
    if (method->id != instance || !declaring ||
        declaring->id != *method->owner || !object || !result ||
        owner.kind != SchemeOwner::Kind::Function ||
        owner.id != method->declaration || *object != declaring->type ||
        typeArguments != method->typeArguments ||
        parameters != method->parameterTypes || *result != method->returnType) {
      // Invalid requests are not extraction failures for the real method.
      fail("a dispatch signature for a different method");
      return nullptr;
    }
  }
  return signature({kind, instance}, [&] {
    const RegionScheme *found = scheme(owner.kind, owner.id);
    return found ? makeSignature(*found, object, typeArguments, parameters,
                                 result, bindsCallables(kind, instance))
                 : std::nullopt;
  });
}

std::optional<RankSignature> TypeTable::signatureInContext(
    SchemeOwner owner, MirBodyKind kind, std::size_t instance,
    const SemanticType *object, const std::vector<SemanticType> &typeArguments,
    const std::vector<SemanticType> &parameters, const SemanticType *result,
    const std::vector<bool> &pattern) {
  const SignatureShape *ordinary = signature(owner, kind, instance, object,
                                             typeArguments, parameters, result);
  const RegionScheme *declared = scheme(owner.kind, owner.id);
  if (!ordinary || !declared)
    return std::nullopt;
  auto shape = makeSignature(*declared, object, typeArguments, parameters,
                             result, bindsCallables(kind, instance), &pattern);
  if (!shape)
    return std::nullopt;
  if (shape->rankInputs != ordinary->rankInputs ||
      shape->sourcePositions.size() != ordinary->sourcePositions.size()) {
    defect("a rank context changed the identities of its signature");
    return std::nullopt;
  }
  RankSignature context{
      .address = {.kind = kind, .owner = instance},
      .ordinaryBindsCallables = bindsCallables(kind, instance),
      .pattern = pattern,
      .shape = std::move(*shape),
      .ordinaryPositions = std::vector<Region>(ordinary->unwritten.size())};
  for (std::size_t i = 0; i < ordinary->sourcePositions.size(); ++i) {
    const Region before = ordinary->sourcePositions[i];
    if (before == staticRegion || before == boundRegion)
      continue;
    const Region after = context.shape.sourcePositions[i];
    Region &mapped = context.ordinaryPositions[before - 1];
    if (after == staticRegion || after == boundRegion ||
        (mapped != staticRegion && mapped != after)) {
      defect("a rank context lost an ordinary lifetime obligation");
      return std::nullopt;
    }
    mapped = after;
  }
  if (std::ranges::find(context.ordinaryPositions, staticRegion) !=
      context.ordinaryPositions.end()) {
    defect("a rank context omitted an ordinary signature position");
    return std::nullopt;
  }
  return context;
}

void TypeTable::bindCallables(MirBodyKind kind, std::size_t instance) {
  binding.emplace(kind, instance);
}
bool TypeTable::bindsCallables(MirBodyKind kind, std::size_t instance) const {
  if (binding.contains({kind, instance}))
    return true;
  // Whoever calls a virtual method doesn't know which body runs.
  if (kind != MirBodyKind::Function)
    return false;
  const MirFunctionInstance *function = program.findFunctionInstance(instance);
  return function && (function->virtualMethod || function->overrideMethod ||
                      function->pureVirtual);
}

const SignatureShape *TypeTable::signature(
    const BodyKey &body,
    const std::function<std::optional<SignatureShape>()> &make) {
  const std::pair key{body, bindsCallables(body.first, body.second)};
  const auto known = signatures.find(key);
  if (known == signatures.end()) {
    std::set<std::string> failures;
    const Report outer = std::exchange(report, [&](std::string reason) {
      failures.insert(std::move(reason));
    });
    signatures.emplace(key, make());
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
                         const SemanticType *result, bool binds,
                         const std::vector<bool> *pattern) {
  const bool closure = object && object->kind == Kind::Lambda;
  Region next = 0;
  const RegionSource fresh = [&] { return ++next; };
  RegionSubstitution substitution;
  // Lifetimes that are new at each call, because a signature in the object's
  // type binds them.
  std::unordered_set<Region> perCall;
  // What binding the object's type leaves: slots that have to be one, and
  // what callable signatures inside it require.
  std::vector<std::pair<Region, Region>> bounds;
  std::optional<RegionType> whole;
  const RegionScheme *objectScheme = nullptr;

  // The instance says what the type parameters stand for: the class's first,
  // then the declaration's own. The object also says which of the class's
  // lifetimes are one: `Box<int&>` may name its argument's in its own slots.
  if (object)
    if (const RegionScheme *owner = closure ? &scheme : declaration(*object)) {
      objectScheme = owner;
      const RegionType *open = owner->receiver ? &*owner->receiver : nullptr;
      // The type of a closure states its call as well, so it also says what
      // the type parameters around it stand for.
      if (scheme.receiver)
        open = scheme.receiver->erased.kind == Kind::Reference
                   ? &scheme.receiver->arguments.front()
                   : &*scheme.receiver;
      const RegionTypes self = schemes.freshRegionType(*object, fresh);
      if (self.incomplete) {
        fail("a type without lifetimes: " + *self.incomplete);
        return std::nullopt;
      }
      whole = self.types.front();
      perCall = boundRegions(self.types.front());
      RegionBindingRemainder remainder;
      if (!open ||
          !bindRegionType(*open, self.types.front(), substitution, remainder)) {
        fail("a class scheme that does not describe its application");
        return std::nullopt;
      }
      if (!scheme.receiver) {
        substitution.regions.clear();
      } else {
        for (const auto &[first, second] : remainder.differing) {
          bounds.emplace_back(first, second);
          bounds.emplace_back(second, first);
        }
        for (const SchemeOutlives &bound : remainder.bounds) {
          const auto *longer = std::get_if<SchemeRegion>(&bound.longer);
          if (!longer) {
            fail("a class argument bounded by a type parameter");
            return std::nullopt;
          }
          bounds.emplace_back(*longer, bound.shorter);
        }
      }
    }

  // LC-7: a constructor's object is an input. An unwritten lifetime may have
  // to outlive one of its class's that no parameter names; a written one says
  // that itself.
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
  enum class Writing { None, Class, Signature };
  struct Own {
    Region region = staticRegion;
    Writing writing = Writing::None;
    std::string name;
  };
  std::vector<Own> own;
  std::unordered_set<Region> unmatched;
  for (SchemeRegion region = 1; region < scheme.regions.size(); ++region) {
    const SchemeRegionInfo &info = scheme.regions[region];
    if (info.kind == SchemeRegionKind::Bound) {
      // One in the pattern of a specialization, as the result's in
      // `function_ptr<R&(Args...)>`, is what the object's own type has there.
      if (!substitution.regions.contains(region)) {
        substitution.regions[region] = fresh();
        unmatched.insert(substitution.regions[region]);
      }
      continue;
    }
    const auto known = substitution.regions.find(region);
    const Region number =
        known == substitution.regions.end() ? fresh() : known->second;
    substitution.regions[region] = number;
    const Writing writing =
        info.kind == SchemeRegionKind::Elided ? Writing::None
        : scheme.owner.kind == SchemeOwner::Kind::Constructor &&
                !named.contains(region)
            ? Writing::Class
            : Writing::Signature;
    const auto same =
        std::find_if(own.begin(), own.end(),
                     [&](const Own &other) { return other.region == number; });
    if (same == own.end()) {
      own.push_back({number, writing, info.name});
      continue;
    }
    // What the signature names is written for both, and what has no name
    // anywhere else is unwritten.
    if (same->writing == Writing::Class || writing == Writing::Signature)
      same->writing = writing;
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
  std::vector<GenericParameterId> ownParameters;
  for (const SchemeTypeParameter &parameter : scheme.typeParameters) {
    if (substitution.types.contains(parameter.id))
      continue;
    ownParameters.push_back(parameter.id);
    SemanticType actual;
    if (packIds.contains(parameter.id)) {
      actual = SemanticType::concreteTypePack(
          parameter.id,
          {typeArguments.begin() + static_cast<std::ptrdiff_t>(taken),
           typeArguments.end()});
      taken = typeArguments.size();
    } else if (taken < typeArguments.size()) {
      actual = typeArguments[taken++];
    } else if (closure) {
      // Nothing in the closure names it.
      continue;
    } else {
      fail("an instance without all its type arguments");
      return std::nullopt;
    }
    const RegionTypes numbered = schemes.freshRegionType(actual, fresh);
    if (numbered.incomplete) {
      fail("a type without lifetimes: " + *numbered.incomplete);
      return std::nullopt;
    }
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
    RegionBindingRemainder unused;
    if (bindRegionType(open, numbered.types.front(), matched, unused))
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
    own.push_back({made, Writing::None, {}});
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
    return std::move(applied.types);
  };
  if (receiver) {
    auto types = apply(*scheme.receiver);
    if (!types || types->size() != 1)
      return std::nullopt;
    if (whole)
      completePattern(scheme.receiver->erased.kind == Kind::Reference
                          ? types->front().arguments.front()
                          : types->front(),
                      *whole);
    shape.receiver = concrete(types->front(), *receiver, perCall);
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
      auto value = concrete(type, parameters[shape.parameters.size()], perCall);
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
    shape.result = concrete(types->front(), *result, perCall);
    if (!shape.result)
      return std::nullopt;
    // One that no parameter has either would say nothing about the result.
    for (const Typed &parameter : shape.parameters)
      for (const Region region : parameter.regions)
        unmatched.erase(region);
  }

  // Number the lifetimes in signature order.
  std::vector<Region> positionOf(next + 1, staticRegion);
  const auto number = [&](Region region, bool unwritten) {
    if (region == staticRegion || region == boundRegion ||
        positionOf[region] != staticRegion)
      return;
    shape.unwritten.push_back(unwritten);
    positionOf[region] = static_cast<Region>(shape.unwritten.size());
  };
  for (const Own &one : own) {
    number(one.region, one.writing == Writing::None);
    shape.names.push_back(one.name);
    shape.ofClass.push_back(one.writing == Writing::Class);
  }
  const auto slotsOf = [&](GenericParameterId id) {
    std::vector<Region> regions;
    if (const auto bound = substitution.types.find(id);
        bound != substitution.types.end())
      flatten(bound->second, regions, true);
    return regions;
  };
  // Retain interface origins before any callable identities become bound.
  // Reuse the already-read object scheme: observing metadata must not add a
  // scheme request, a diagnostic, a fresh lifetime or a judgment constraint.
  if (object && object->kind == Kind::Class &&
      scheme.owner.kind == SchemeOwner::Kind::Function) {
    const auto instance = program.findClassByType(*object);
    if (instance != program.classInstances().end() &&
        instance->kind == ClassKind::Interface) {
      shape.interfaceDeclaration = object->classId;
      shape.interfaceOriginsComplete = objectScheme != nullptr;
      if (objectScheme) {
        for (std::size_t argument = 0;
             argument < objectScheme->typeParameters.size(); ++argument) {
          const auto id = objectScheme->typeParameters[argument].id;
          const auto supplied = substitution.types.find(id);
          // ownParameters contains only generics not bound from the receiver.
          if (!id || supplied == substitution.types.end() ||
              std::ranges::find(ownParameters, id) != ownParameters.end()) {
            shape.interfaceOriginsComplete = false;
            continue;
          }
          const auto local = boundRegions(supplied->second);
          const auto &parameter = objectScheme->typeParameters[argument];
          const auto &type = supplied->second;
          const bool pack =
              type.erased.kind == Kind::TypePack && type.erased.concretePack;
          auto &lanes = shape.interfaceLanes.emplace_back();
          lanes.ordinal = argument;
          lanes.pack = pack;
          lanes.held = parameter.held;
          lanes.signature = parameter.signature;
          std::vector<Region> regions;
          if (pack) {
            if (!type.regions.empty() ||
                type.arguments.size() != type.erased.arguments.size())
              shape.interfaceOriginsComplete = false;
            for (const auto &element : type.arguments) {
              const auto first = regions.size();
              flatten(element, regions, true);
              lanes.widths.push_back(regions.size() - first);
            }
          } else {
            flatten(type, regions, true);
            lanes.widths.push_back(regions.size());
          }
          for (std::size_t slot = 0; slot < regions.size(); ++slot) {
            const Region identity = regions[slot];
            const bool written = std::ranges::any_of(own, [&](const Own &one) {
              return one.region == identity &&
                     one.writing == Writing::Signature;
            });
            shape.interfaceArguments.push_back({id, argument, slot, identity,
                                                local.contains(identity),
                                                written});
            if (identity == staticRegion || identity == boundRegion ||
                identity >= positionOf.size())
              shape.interfaceOriginsComplete = false;
          }
        }
      }
      std::unordered_map<Region, std::vector<std::size_t>> origins;
      for (std::size_t i = 0; i < shape.interfaceArguments.size(); ++i)
        origins[shape.interfaceArguments[i].identity].push_back(i);
      const auto observe = [&](const Typed &value,
                               SignatureShape::InterfaceOccurrence::Place place,
                               std::size_t parameter) {
        for (std::size_t slot = 0; slot < value.regions.size(); ++slot) {
          const Region identity = value.regions[slot];
          // A shared sentinel says nothing about which argument supplied it.
          if (identity == staticRegion || identity == boundRegion)
            continue;
          if (const auto found = origins.find(identity); found != origins.end())
            for (const auto origin : found->second)
              shape.interfaceOccurrences.push_back(
                  {place, parameter, slot, origin, identity});
        }
      };
      using Place = SignatureShape::InterfaceOccurrence::Place;
      if (shape.receiver)
        observe(*shape.receiver, Place::Receiver, 0);
      for (std::size_t parameter = 0; parameter < shape.parameters.size();
           ++parameter)
        observe(shape.parameters[parameter], Place::Parameter, parameter);
      if (shape.result)
        observe(*shape.result, Place::Result, 0);
    }
  }
  // A lifetime that a signature binds is a position only if the parameters or
  // the result have it as well: then it is new at each call. The caller also
  // decides what the callable of a constructor gets, and what those that come
  // as type arguments have.
  std::unordered_set<Region> ordinary;
  std::vector<Region> made;
  const auto eachPlace = [&](const auto &visit) {
    if (shape.receiver)
      visit(*shape.receiver, true);
    for (const Typed &value : shape.parameters)
      visit(value, false);
    if (shape.result)
      visit(*shape.result, false);
  };
  eachPlace([&](const Typed &value, bool) {
    const std::vector<SlotKind> &kinds = layout(value.type).kinds;
    for (std::size_t i = 0; i < kinds.size(); ++i)
      if (kinds[i] == SlotKind::Value)
        ordinary.insert(value.regions[i]);
  });
  // Keep identities before numbering. A generic occurrence can vary in rank;
  // a lifetime spelled by the declaration or quantified within the actual
  // argument cannot. Specialization binders stay conservative for now.
  std::unordered_set<Region> eligible;
  for (const auto &[id, type] : substitution.types) {
    const auto local = boundRegions(type);
    std::vector<Region> regions;
    flatten(type, regions, true);
    for (const Region region : regions)
      if (region != staticRegion && region != boundRegion &&
          positionOf[region] == staticRegion && !local.contains(region) &&
          !perCall.contains(region))
        eligible.insert(region);
  }
  const auto rankInputs = [&](const Typed &value, std::size_t input) {
    const auto &kinds = layout(value.type).kinds;
    for (std::size_t slot = 0; slot < kinds.size(); ++slot)
      if (kinds[slot] != SlotKind::Value &&
          eligible.contains(value.regions[slot]))
        shape.rankInputs.push_back({input, slot, value.regions[slot]});
  };
  if (shape.receiver && scheme.owner.kind != SchemeOwner::Kind::Constructor)
    rankInputs(*shape.receiver, 0);
  for (std::size_t i = 0; i < shape.parameters.size(); ++i)
    rankInputs(shape.parameters[i], i + 1);
  if (pattern)
    for (const auto &input : shape.rankInputs)
      ordinary.insert(input.identity);
  const bool constructor = scheme.owner.kind == SchemeOwner::Kind::Constructor;
  const auto isBound = [&](Region region) {
    return region != staticRegion && positionOf[region] == staticRegion &&
           !ordinary.contains(region);
  };
  std::vector<Region> passed;
  for (const SchemeTypeParameter &parameter : scheme.typeParameters)
    if (const auto type = substitution.types.find(parameter.id);
        type != substitution.types.end()) {
      const std::vector<SlotKind> kinds = layout(type->second.erased).kinds;
      const std::vector<Region> regions = slotsOf(parameter.id);
      for (std::size_t i = 0; i < std::min(kinds.size(), regions.size()); ++i)
        if (kinds[i] != SlotKind::Value && isBound(regions[i]))
          passed.push_back(regions[i]);
    }
  eachPlace([&](const Typed &value, bool object) {
    const std::vector<SlotKind> &kinds = layout(value.type).kinds;
    for (std::size_t i = 0; object && i < kinds.size(); ++i)
      if (const Region region = value.regions[i];
          kinds[i] != SlotKind::Value && isBound(region)) {
        if (closure)
          passed.push_back(region);
        else if (constructor &&
                 std::ranges::find(passed, region) == passed.end())
          made.push_back(region);
      }
  });
  shape.passesCallables = !passed.empty();
  if (!binds)
    made.insert(made.end(), passed.begin(), passed.end());
  for (const Region region : made)
    if (positionOf[region] == staticRegion) {
      number(region, true);
      shape.generic.push_back(positionOf[region]);
    }
  eachPlace([&](const Typed &value, bool) {
    const std::vector<SlotKind> &kinds = layout(value.type).kinds;
    for (std::size_t i = 0; i < kinds.size(); ++i)
      if (kinds[i] != SlotKind::Value && isBound(value.regions[i]))
        positionOf[value.regions[i]] = boundRegion;
  });
  for (const auto &[id, type] : substitution.types) {
    std::vector<Region> numbers;
    flatten(type, numbers, true);
    const std::vector<SlotKind> &kinds = layout(type.erased).kinds;
    for (std::size_t i = 0; i < std::min(kinds.size(), numbers.size()); ++i)
      if (kinds[i] != SlotKind::Value && isBound(numbers[i]))
        positionOf[numbers[i]] = boundRegion;
  }
  for (const SchemeTypeParameter &parameter : scheme.typeParameters)
    for (const Region region : slotsOf(parameter.id))
      number(region, true);
  // A nested callable can bind a result slot without an ordinary supplier.
  // Decide its rank first: a generic or material occurrence can instead make
  // that same slot an outside lifetime, which still needs a supplier.
  if (shape.result &&
      std::ranges::any_of(shape.result->regions, [&](Region region) {
        return unmatched.contains(region) && positionOf[region] != boundRegion;
      })) {
    fail("a result with a lifetime that nothing else has");
    return std::nullopt;
  }
  // A nested signature can bind lifetimes used only in the implementation's
  // receiver. They are not storage lifetimes, and the caller of the base
  // method never supplies them. Record only identities whose entire scope
  // is known here, before finish() replaces them by a shared sentinel.
  if (shape.receiver && shape.receiver->type.kind == Kind::Reference && whole &&
      !closure && (!pattern || invocationContexts) && !constructor &&
      !scheme.written && objectScheme && !objectScheme->written &&
      !perCall.empty() && scheme.owner.kind == SchemeOwner::Kind::Function) {
    const auto &receiver = *shape.receiver;
    const auto &kinds = layout(receiver.type).kinds;
    std::unordered_set<Region> excluded;
    const auto exclude = [&](const Typed &value) {
      excluded.insert(value.regions.begin(), value.regions.end());
    };
    std::unordered_set<Region> parameterRegions;
    for (const auto &parameter : shape.parameters)
      parameterRegions.insert(parameter.regions.begin(),
                              parameter.regions.end());
    if (shape.result)
      exclude(*shape.result);
    for (const auto &[a, b] : bounds) {
      excluded.insert(a);
      excluded.insert(b);
    }
    // An implied T:borrow speaks only about storage in T. Resolve
    // substitutions before removing identities local to each signature.
    const auto independent = [&](const RegionScheme &decl,
                                 const RegionSubstitution &use, bool lanes) {
      const auto external = [&](SchemeRegion id) {
        if (id == staticSchemeRegion)
          return true;
        if (lanes && laneRegions.contains(id)) {
          const auto &values = laneRegions.at(id);
          excluded.insert(values.begin(), values.end());
          return !values.empty();
        }
        const auto it = use.regions.find(id);
        if (it == use.regions.end())
          return false;
        excluded.insert(it->second);
        return true;
      };
      for (const auto &bound : decl.declared) {
        if (!external(bound.shorter))
          return false;
        if (const auto *id = std::get_if<SchemeRegion>(&bound.longer)) {
          if (!external(*id))
            return false;
        } else {
          const auto value =
              use.types.find(std::get<GenericParameterId>(bound.longer));
          if (value == use.types.end())
            return false;
          std::vector<Region> storage;
          flatten(value->second, storage, false);
          // A method's implied T:receiver still applies to the ordinary
          // parameter at every call. Do not count it as stored data when
          // checking the corresponding quantified receiver occurrence.
          for (const auto region : storage)
            if (!lanes || !parameterRegions.contains(region) ||
                !use.regions.contains(bound.shorter) ||
                use.regions.at(bound.shorter) != receiver.regions.front())
              excluded.insert(region);
        }
      }
      return true;
    };
    RegionSubstitution ownerUse;
    RegionBindingRemainder ownerRest;
    std::unordered_set<Region> binders;
    const std::function<bool(const RegionType &)> closed =
        [&](const RegionType &type) {
          const auto &scope = type.binder.printable();
          for (Region q : scope.regions)
            if (!binders.insert(q).second)
              return false;
          const auto local = [&](Region q) {
            return std::ranges::find(scope.regions, q) != scope.regions.end();
          };
          for (const auto &bound : scope.bounds) {
            const auto *from = std::get_if<SchemeRegion>(&bound.longer);
            if (!from || !local(*from) || !local(bound.shorter))
              return false;
          }
          return std::ranges::all_of(type.arguments, closed);
        };
    std::vector<Region> storage;
    flatten(*whole, storage, false);
    std::vector<Region> raw;
    flatten(*whole, raw, true);
    if (kinds.size() == receiver.regions.size() &&
        storage.size() + 1 == kinds.size() && raw.size() == storage.size() &&
        closed(*whole) && objectScheme->receiver &&
        bindRegionType(*objectScheme->receiver, *whole, ownerUse, ownerRest) &&
        ownerRest.differing.empty() && ownerRest.bounds.empty() &&
        independent(*objectScheme, ownerUse, false)) {
      for (std::size_t i = 0; i < kinds.size(); ++i)
        if (!i || kinds[i] == SlotKind::Value ||
            storage[i - 1] != boundRegion || raw[i - 1] != receiver.regions[i])
          excluded.insert(receiver.regions[i]);
      if (!independent(scheme, substitution, true))
        excluded.insert(perCall.begin(), perCall.end());
      for (std::size_t slot = 1; slot < kinds.size(); ++slot) {
        const Region q = receiver.regions[slot];
        if (q == staticRegion || q == boundRegion || q >= positionOf.size() ||
            !perCall.contains(q) || !binders.contains(q) ||
            excluded.contains(q) || eligible.contains(q))
          continue;
        if (!pattern && positionOf[q] == boundRegion && !ordinary.contains(q) &&
            !parameterRegions.contains(q))
          shape.privateReceiverBinders.push_back({0, slot, q});
        // The caller may quantify this occurrence only. Keep actual parameter
        // positions ordinary, including requirements transferred by dispatch.
        if (invocationContexts && positionOf[q] != staticRegion &&
            positionOf[q] != boundRegion &&
            positionOf[q] <= shape.unwritten.size() &&
            shape.unwritten[positionOf[q] - 1] && ordinary.contains(q) &&
            parameterRegions.contains(q)) {
          shape.invocationInputs.push_back({0, slot, q});
          shape.rankInputs.push_back({0, slot, q});
        }
      }
    }
    if (!shape.privateReceiverBinders.empty())
      shape.privateReceiverObject = std::move(raw);
  }

  if (pattern && pattern->size() != shape.rankInputs.size()) {
    fail("a rank context without an exact input pattern");
    return std::nullopt;
  }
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
  if (pattern)
    for (std::size_t i = 0; i < pattern->size(); ++i)
      if ((*pattern)[i]) {
        const auto &input = shape.rankInputs[i];
        Typed &value = input.input == 0 ? *shape.receiver
                                        : shape.parameters[input.input - 1];
        value.regions[input.slot] = boundRegion;
      }
  // What the body and its calls can write.
  const std::function<void(RegionType &)> renumber = [&](RegionType &type) {
    for (Region &region : type.regions)
      if (region != boundRegion && region < positionOf.size())
        region = positionOf[region];
    for (RegionType &argument : type.arguments)
      renumber(argument);
  };
  for (const GenericParameterId id : ownParameters) {
    SignatureShape::Argument &argument = shape.arguments.emplace_back();
    argument.pack = packIds.contains(id);
    for (const Region region : slotsOf(id))
      argument.regions.push_back(positionOf[region]);
  }
  const RegionScheme *owner =
      object && !closure ? declaration(*object) : nullptr;
  const std::size_t owners =
      owner && owner->receiver ? owner->receiver->regions.size() : 0;
  for (SchemeRegion region = 1; region < scheme.regions.size(); ++region) {
    const SchemeRegionInfo &info = scheme.regions[region];
    if (info.kind == SchemeRegionKind::Bound)
      continue;
    const Region known = positionOf[substitution.regions.at(region)];
    shape.substitution.regions.emplace(region, known);
    if (region > owners && info.kind == SchemeRegionKind::Declared &&
        info.name != "this")
      shape.lifetimes.push_back(known);
  }
  for (const auto &[id, type] : substitution.types)
    renumber(shape.substitution.types.emplace(id, type).first->second);
  shape.substitution.values = substitution.values;
  if (owner && owner->receiver && !scheme.receiver)
    if (const RegionTypes self = schemes.substituteRegionTypes(
            {*owner->receiver}, shape.substitution, {}, fresh);
        !self.incomplete && self.types.size() == 1)
      flatten(self.types.front(), shape.owner.emplace());
  if (shape.owner && std::ranges::any_of(*shape.owner, [&](Region region) {
        return region != boundRegion && region > shape.unwritten.size();
      }))
    shape.owner.reset();
  shape.input.assign(shape.unwritten.size(), false);
  const auto bring = [&](const Typed &value) {
    for (const Region region : value.regions)
      if (region != staticRegion && region != boundRegion)
        shape.input[region - 1] = true;
  };
  if (shape.receiver)
    bring(*shape.receiver);
  for (const Typed &value : shape.parameters)
    bring(value);
  // The object that a constructor makes shows its type only to whoever takes
  // it.
  std::unordered_set<Region> brought;
  if (shape.receiver && scheme.owner.kind != SchemeOwner::Kind::Constructor)
    brought.insert(shape.receiver->regions.begin(),
                   shape.receiver->regions.end());
  for (const Typed &value : shape.parameters)
    brought.insert(value.regions.begin(), value.regions.end());
  for (const auto &[longer, shorter] : bounds) {
    if ((shorter != staticRegion && positionOf[shorter] == staticRegion) ||
        (longer != staticRegion && positionOf[longer] == staticRegion)) {
      fail("an object's type that relates a lifetime without a slot");
      return std::nullopt;
    }
    if (positionOf[longer] != boundRegion && positionOf[shorter] != boundRegion)
      shape.declared.emplace_back(positionOf[longer], positionOf[shorter]);
  }
  // What the result of a closure may hold is not written anywhere, and its
  // body says more than the rule for unwritten results.
  std::unordered_set<SchemeRegion> inputs;
  if (closure) {
    collect(*scheme.receiver, inputs);
    for (const RegionType &parameter : scheme.parameters)
      collect(parameter, inputs);
  }
  for (const SchemeOutlives &relation : scheme.declared) {
    if (closure && !inputs.contains(relation.shorter) &&
        scheme.regions[relation.shorter].kind == SchemeRegionKind::Elided)
      continue;
    // One that a signature binds is related at its calls.
    const auto *longerRegion = std::get_if<SchemeRegion>(&relation.longer);
    const auto bound = [&](SchemeRegion region) {
      return scheme.regions[region].kind == SchemeRegionKind::Bound;
    };
    const bool longerBound = longerRegion && bound(*longerRegion);
    if (bound(relation.shorter) || longerBound) {
      if (longerRegion && longerBound != bound(relation.shorter))
        defect("a relation between a lifetime that a signature binds and one "
               "from outside");
      continue;
    }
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
        if (positionOf[from] != positionOf[to] &&
            positionOf[from] != boundRegion && positionOf[to] != boundRegion)
          shape.declared.emplace_back(positionOf[from], positionOf[to]);
    if (&relation - scheme.declared.data() <
        static_cast<std::ptrdiff_t>(scheme.written))
      for (const Region from : longer)
        if (positionOf[from] > shape.names.size() &&
            positionOf[from] != boundRegion &&
            !brought.contains(positionOf[from]))
          shape.hidden.push_back(positionOf[from]);
  }
  // A contextual rank can replace one occurrence with boundRegion while
  // leaving another occurrence of its source identity ordinary. Record the
  // actual final occurrence, not just positionOf[source identity].
  for (auto &occurrence : shape.interfaceOccurrences) {
    using Place = SignatureShape::InterfaceOccurrence::Place;
    const Typed *value = nullptr;
    switch (occurrence.place) {
    case Place::Receiver:
      if (shape.receiver)
        value = &*shape.receiver;
      break;
    case Place::Parameter:
      if (occurrence.parameter < shape.parameters.size())
        value = &shape.parameters[occurrence.parameter];
      break;
    case Place::Result:
      if (shape.result)
        value = &*shape.result;
      break;
    }
    if (!value || occurrence.slot >= value->regions.size()) {
      shape.interfaceOriginsComplete = false;
      continue;
    }
    occurrence.position = value->regions[occurrence.slot];
  }
  shape.sourcePositions = std::move(positionOf);
  return shape;
}

std::optional<InferredRelations>
TypeTable::interfaceRelations(std::size_t instance) {
  const auto *method = program.findFunctionInstance(instance);
  if (!method || !method->owner)
    return std::nullopt;
  const auto *owner = program.findClassInstance(*method->owner);
  if (!owner || owner->kind != ClassKind::Interface)
    return std::nullopt;
  const auto *scheme = declaration(owner->type);
  const auto *shape = signature(
      {SchemeOwner::Kind::Function, method->declaration}, MirBodyKind::Function,
      instance, &owner->type, method->typeArguments, method->parameterTypes,
      &method->returnType);
  // A diagnostic can accompany a populated shape. The cache replays it
  // on every lookup, even when there is no consumer recording reports.
  const BodyKey body{MirBodyKind::Function, instance};
  if (signatureFailures.contains(
          {body, bindsCallables(body.first, instance)}) ||
      !scheme || !shape || !shape->interfaceOriginsComplete ||
      shape->interfaceDeclaration != owner->type.classId ||
      shape->interfaceLanes.size() != scheme->typeParameters.size())
    return std::nullopt;

  // Reconcile the original identities with the numbered substitution.
  // A missing pack lane, even one with no regions, changes the projection.
  std::unordered_map<Region, std::size_t> origins;
  for (std::size_t i = 0; i < shape->interfaceLanes.size(); ++i) {
    const auto &parameter = scheme->typeParameters[i];
    const auto &lane = shape->interfaceLanes[i];
    const auto &types = shape->substitution.types;
    const auto supplied = types.find(parameter.id);
    if (supplied == types.end() || lane.ordinal != i ||
        lane.held != parameter.held || lane.signature != parameter.signature)
      return std::nullopt;
    const auto &type = supplied->second;
    const bool pack =
        type.erased.kind == Kind::TypePack && type.erased.concretePack;
    if (lane.pack != pack ||
        lane.widths.size() != (pack ? type.arguments.size() : 1))
      return std::nullopt;
    std::size_t slot = 0;
    for (std::size_t j = 0; j < lane.widths.size(); ++j) {
      std::vector<Region> positions;
      flatten(pack ? type.arguments[j] : type, positions, true);
      if (positions.size() != lane.widths[j])
        return std::nullopt;
      for (const auto position : positions) {
        const auto index = origins.size();
        if (index >= shape->interfaceArguments.size())
          return std::nullopt;
        const auto &origin = shape->interfaceArguments[index];
        if (origin.parameter != parameter.id || origin.argument != i ||
            origin.slot != slot++ || origin.locallyBound || origin.written ||
            origin.identity >= shape->sourcePositions.size() ||
            shape->sourcePositions[origin.identity] != position ||
            position == staticRegion || position == boundRegion ||
            position > shape->unwritten.size() ||
            !shape->unwritten[position - 1] ||
            !origins.emplace(position, index).second)
          return std::nullopt;
      }
    }
  }
  if (origins.size() != shape->interfaceArguments.size())
    return std::nullopt;

  using Occurrence = SignatureShape::InterfaceOccurrence;
  using Place = Occurrence::Place;
  std::size_t next = 0;
  std::set<std::size_t> inputs, outputs;
  const auto collect = [&](const Typed &value, Place place,
                           std::size_t parameter) {
    const auto &slots = layout(value.type);
    if (layoutFailures.contains(value.type) ||
        slots.count != value.regions.size())
      return false;
    for (std::size_t i = 0; i < value.regions.size(); ++i) {
      const Region position = value.regions[i];
      const auto found = origins.find(position);
      if (found == origins.end())
        continue;
      if (next >= shape->interfaceOccurrences.size() ||
          shape->interfaceOccurrences[next++] !=
              Occurrence{place, parameter, i, found->second, position})
        return false;
      if (place == Place::Receiver)
        continue;
      if (slots.kinds[i] != SlotKind::Value ||
          (slots.variance[i] != RegionVariance::Covariant &&
           slots.variance[i] != RegionVariance::Invariant))
        return false;
      if (place == Place::Parameter)
        inputs.insert(position - 1);
      // Invariance approximates possible writes. It cannot prove that
      // storage is reachable or that the implementation may write it.
      if (place == Place::Result ||
          slots.variance[i] == RegionVariance::Invariant)
        outputs.insert(position - 1);
    }
    return true;
  };
  if (shape->receiver && !collect(*shape->receiver, Place::Receiver, 0))
    return std::nullopt;
  for (std::size_t i = 0; i < shape->parameters.size(); ++i)
    if (!collect(shape->parameters[i], Place::Parameter, i))
      return std::nullopt;
  if ((shape->result && !collect(*shape->result, Place::Result, 0)) ||
      next != shape->interfaceOccurrences.size())
    return std::nullopt;
  InferredRelations relations;
  for (const auto input : inputs)
    for (const auto output : outputs)
      if (input != output)
        relations.emplace_back(input, output);
  return relations;
}

const SignatureShape *TypeTable::callable(const SemanticType &signature) {
  const std::optional<SignatureShape> &known =
      remember(callables, callableFailures, signature,
               [&] { return makeCallable(signature); });
  return known ? &*known : nullptr;
}

std::optional<SignatureShape>
TypeTable::makeCallable(const SemanticType &signature) {
  if (signature.kind != Kind::FunctionSignature ||
      signature.arguments.empty()) {
    fail("a callable without its signature");
    return std::nullopt;
  }
  Region next = 0;
  const RegionTypes made =
      schemes.freshRegionType(signature, [&] { return ++next; });
  if (made.incomplete || made.types.size() != 1) {
    fail("a signature without lifetimes" +
         (made.incomplete ? ": " + *made.incomplete : std::string()));
    return std::nullopt;
  }
  return projectCallable(made.types.front());
}

std::optional<SignatureShape>
TypeTable::boundCallable(const RegionType &source) {
  // Only flatten introduces boundRegion, for a slot inside another binder.
  // It is never a scheme ID, even if it would fit in a SchemeRegion.
  const auto wellFormed = [&](auto &&visit, const RegionType &part) -> bool {
    const auto &binder = part.binder.printable();
    if ((isSignature(part.erased.kind) && !binder.written) ||
        binder.written.value_or(0) > binder.regions.size())
      return false;
    if (std::ranges::find(part.regions, boundRegion) != part.regions.end() ||
        part.arguments.size() != part.erased.arguments.size())
      return false;
    for (std::size_t i = 0; i < part.arguments.size(); ++i)
      if (part.arguments[i].erased != part.erased.arguments[i] ||
          !visit(visit, part.arguments[i]))
        return false;
    return true;
  };
  if (!wellFormed(wellFormed, source)) {
    fail("a callable with an invalid lexical slot or argument");
    return std::nullopt;
  }
  std::set<std::string> reasons;
  const Report outer = std::exchange(
      report, [&](std::string reason) { reasons.insert(std::move(reason)); });
  auto shape = projectCallable(source);
  report = outer;
  for (const auto &reason : reasons)
    fail(reason);
  if (!reasons.empty())
    return std::nullopt;
  return shape;
}

std::optional<SignatureShape>
TypeTable::projectCallable(const RegionType &source) {
  const SemanticType &signature = source.erased;
  if (signature.kind != Kind::FunctionSignature ||
      signature.arguments.empty() || !source.regions.empty() ||
      signature.arguments.size() != source.arguments.size()) {
    fail("a callable without its complete signature");
    return std::nullopt;
  }
  SignatureShape shape;
  std::unordered_map<Region, Region> numbers{{staticRegion, staticRegion}};
  std::vector<SchemeOutlives> required;
  bool complete = true;
  // Keep scheme IDs until flattening so a free region cannot accidentally
  // coincide with a freshly allocated position. Number only this binder.
  const RegionType one = instantiateSignature(
      source,
      [&](SchemeRegion id) {
        const auto position = shape.unwritten.size();
        const auto written = source.binder.printable().written.value_or(0);
        shape.unwritten.push_back(position >= written);
        if (id == boundRegion ||
            !numbers.emplace(id, static_cast<Region>(shape.unwritten.size()))
                 .second)
          complete = false;
        return id;
      },
      required);
  const auto numbered = [&](Region region) {
    const auto found = numbers.find(region);
    if (found == numbers.end()) {
      complete = false;
      return staticRegion;
    }
    return found->second;
  };
  // A result that no argument lends is `static`, unless the callable's own type
  // names a lifetime there. It has a number like any other, which nothing
  // relates to the arguments: a function has to give what lives long enough
  // for any choice, and a call gets what the callable's slot says.
  const auto unlent = [&] {
    shape.unwritten.push_back(true);
    shape.input.push_back(false);
    return static_cast<Region>(shape.unwritten.size());
  };
  shape.input.assign(shape.unwritten.size(), false);
  for (std::size_t i = 0; i < one.arguments.size(); ++i) {
    checkSignatures(one.arguments[i]);
    Typed value{.type = signature.arguments[i]};
    flatten(one.arguments[i], value.regions);
    if (!sameShape(one.arguments[i].erased, value.type) ||
        value.regions.size() != slots(value.type)) {
      fail("a scheme that does not describe the concrete type");
      return std::nullopt;
    }
    for (Region &region : value.regions) {
      if (region == boundRegion)
        continue;
      region = numbered(region);
      if (i == 0 && region == staticRegion)
        region = unlent();
      if (i != 0 && region != staticRegion)
        shape.input[region - 1] = true;
    }
    // What the types themselves imply, for the call and for the target.
    Typed part = value;
    while (part.type.kind == Kind::Reference) {
      // A nested call binds its own slots at invocation. Only the
      // referent's stored lifetimes have to outlive the outer reference.
      for (std::size_t j = 1; j < part.regions.size(); ++j)
        if (part.regions[j] != boundRegion)
          shape.declared.emplace_back(part.regions[j], part.regions.front());
      part = referent(part);
    }
    for (const auto &bound : bounds(part))
      shape.declared.push_back(bound);
    // The result comes first.
    if (i != 0)
      shape.parameters.push_back(std::move(value));
    else
      shape.result = std::move(value);
  }
  for (const SchemeOutlives &relation : required) {
    const auto *longer = std::get_if<SchemeRegion>(&relation.longer);
    if (!longer) {
      fail("a signature bounded by a type parameter");
      return std::nullopt;
    }
    shape.declared.emplace_back(numbered(*longer), numbered(relation.shorter));
  }
  if (!complete) {
    fail("a signature without distinct bindings for its local lifetimes");
    return std::nullopt;
  }
  // All positions belong to the callable itself, including the synthetic
  // result positions. A missing spelling is still an own slot. Otherwise
  // inferableStatic treats it as a caller-chosen type argument.
  shape.names.resize(shape.unwritten.size());
  shape.ofClass.resize(shape.unwritten.size(), false);
  return shape;
}

const IntrinsicShape &
TypeTable::intrinsic(IntrinsicKind kind,
                     const std::vector<SemanticType> &parameters,
                     const SemanticType &result) {
  SemanticType key(Kind::TypePack);
  key.arguments = parameters;
  key.arguments.push_back(result);
  auto &known = intrinsics[kind];
  if (const auto found = known.find(key); found != known.end())
    return found->second;
  // A reason is kept with the shape: most uses borrow nothing.
  std::string reason;
  const Report outer = std::exchange(report, [&](std::string text) {
    if (reason.empty())
      reason = std::move(text);
  });
  IntrinsicShape shape = makeIntrinsic(kind, parameters, result);
  report = outer;
  if (!shape.incomplete && !reason.empty())
    shape.incomplete = std::move(reason);
  return known.emplace(std::move(key), std::move(shape)).first->second;
}

IntrinsicShape
TypeTable::makeIntrinsic(IntrinsicKind kind,
                         const std::vector<SemanticType> &parameters,
                         const SemanticType &result) {
  IntrinsicShape shape;
  // The declaration takes any arguments. The pointer's signature says what a
  // call gives and gets, as it does for a direct call of any function.
  if (kind == IntrinsicKind::FunctionPointerInvoke) {
    const SemanticType *pointer =
        parameters.empty() ? nullptr : &parameters.front();
    if (pointer && pointer->kind == Kind::Reference)
      pointer = &pointer->arguments.at(0);
    const SignatureShape *called = pointer && !pointer->arguments.empty()
                                       ? callable(pointer->arguments.front())
                                       : nullptr;
    if (!called) {
      fail("a call through a callable");
      return shape;
    }
    shape.result.type = result;
    shape.signature = *called;
    // The pointer's slots are what the call takes and gives.
    Typed holder{.type = parameters.front()};
    std::vector<Region> places;
    if (called->result)
      places = called->result->regions;
    for (const Typed &parameter : called->parameters)
      places.insert(places.end(), parameter.regions.begin(),
                    parameter.regions.end());
    std::size_t place = 0;
    for (const SlotKind slot : layout(holder.type).kinds) {
      if (slot != SlotKind::Value && place < places.size()) {
        holder.regions.push_back(places[place++]);
        continue;
      }
      shape.signature->unwritten.push_back(true);
      shape.signature->input.push_back(true);
      holder.regions.push_back(
          static_cast<Region>(shape.signature->unwritten.size()));
    }
    if (place != places.size())
      fail("a pointer whose slots are not its signature's");
    shape.signature->parameters.insert(shape.signature->parameters.begin(),
                                       std::move(holder));
    for (const SemanticType &type : parameters)
      shape.parameters.push_back({.type = type});
    return shape;
  }
  Region next = 0;
  const RegionSource fresh = [&] { return ++next; };
  // The number of each region among the slots. A region that only a signature
  // inside a type binds has none.
  std::vector<Region> numbers{staticRegion};
  Region slot = 0;
  const auto describe = [&](const SemanticType &type,
                            Typed &into) -> std::optional<RegionType> {
    const RegionTypes made = schemes.freshRegionType(type, fresh);
    if (made.incomplete) {
      fail("a type without lifetimes: " + *made.incomplete);
      return std::nullopt;
    }
    into.type = type;
    flatten(made.types.front(), into.regions, true);
    numbers.resize(next + 1, staticRegion);
    if (into.regions.size() != slots(type)) {
      fail("a scheme that does not describe the concrete type");
      return std::nullopt;
    }
    for (Region &region : into.regions)
      region = numbers[region] = ++slot;
    return made.types.front();
  };
  IntrinsicUse use{.kind = kind};
  for (const SemanticType &type : parameters) {
    auto parameter = describe(type, shape.parameters.emplace_back());
    if (!parameter)
      return shape;
    use.parameters.push_back(std::move(*parameter));
  }
  auto described = describe(result, shape.result);
  if (!described)
    return shape;
  use.result = std::move(*described);

  const IntrinsicFlow flow = describeIntrinsicFlow(schemes, use);
  if (flow.incomplete) {
    fail(*flow.incomplete);
    return shape;
  }
  const auto numberOf = [&](SchemeOutlives::Term term) {
    const auto *region = std::get_if<SchemeRegion>(&term);
    if (region && *region == staticSchemeRegion)
      return staticRegion;
    if (!region || *region >= numbers.size() ||
        numbers[*region] == staticRegion) {
      fail("a relation of a lifetime without a slot");
      return staticRegion;
    }
    return numbers[*region];
  };
  switch (flow.basis) {
  case IntrinsicFlow::Basis::Folded:
    fail("a call the front end should have replaced");
    return shape;
  case IntrinsicFlow::Basis::Operation:
    break;
  case IntrinsicFlow::Basis::Signature:
    if (const RegionScheme *declared =
            flow.declaration
                ? scheme(flow.declaration->kind, flow.declaration->id)
                : nullptr)
      shape.signature = declarationShape(*declared, use);
    if (!shape.signature) {
      fail("an operation without its declaration");
      return shape;
    }
    break;
  }
  for (const SchemeOutlives &relation : flow.relations)
    shape.relations.emplace_back(numberOf(relation.longer),
                                 numberOf(relation.shorter));
  for (const SchemeOutlives::Term &term : flow.unverified)
    shape.unverified.push_back(numberOf(term));
  if (flow.construction) {
    Typed object{.type = flow.construction->object.erased};
    flatten(flow.construction->object, object.regions, true);
    for (Region &region : object.regions)
      region = numberOf(region);
    shape.construction = std::move(object);
    shape.firstArgument = flow.construction->firstArgument;
  }
  if (!flow.invocations.empty())
    fail("a call through a callable");
  if (flow.conversion)
    fail("a conversion to a function pointer");
  return shape;
}

// The declaration's own signature for the types of one use.
std::optional<SignatureShape>
TypeTable::declarationShape(const RegionScheme &declared,
                            const IntrinsicUse &use) {
  RegionSubstitution bound;
  RegionBindingRemainder unused;
  const auto stripped = [](const RegionType &type) -> const RegionType & {
    return type.erased.kind == Kind::Reference ? type.arguments.at(0) : type;
  };
  std::map<GenericParameterId, std::vector<SemanticType>> packs;
  std::vector<SemanticType> parameters;
  std::size_t next = 0;
  for (const RegionType &parameter : declared.parameters) {
    if (parameter.packExpansion) {
      // Each element is an argument of the pack.
      RegionType element = parameter;
      element.packExpansion = false;
      for (; next < use.parameters.size(); ++next) {
        RegionSubstitution one;
        parameters.push_back(use.parameters[next].erased);
        // An element that is not declared as a reference can be one.
        const bool reference = element.erased.kind == Kind::Reference;
        if (!bindRegionType(stripped(element),
                            reference ? stripped(use.parameters[next])
                                      : use.parameters[next],
                            one, unused)) {
          fail("an argument its declaration does not describe");
          return std::nullopt;
        }
        for (const auto &[id, type] : one.types)
          packs[id].push_back(type.erased);
      }
      continue;
    }
    // The front end can record the object where a reference is declared.
    const RegionType &actual = use.parameters.at(next++);
    if (!bindRegionType(stripped(parameter), stripped(actual), bound, unused)) {
      fail("an argument its declaration does not describe");
      return std::nullopt;
    }
    parameters.push_back(
        parameter.erased.kind == Kind::Reference
            ? SemanticType::referenceTo(stripped(actual).erased,
                                        parameter.erased.referenceAccess)
        : stripped(parameter).erased == parameter.erased
            ? actual.erased
            : stripped(actual).erased);
  }
  if (declared.result)
    (void)bindRegionType(stripped(*declared.result), stripped(use.result),
                         bound, unused);
  std::vector<SemanticType> arguments;
  for (const SchemeTypeParameter &parameter : declared.typeParameters) {
    if (const auto one = bound.types.find(parameter.id);
        one != bound.types.end())
      arguments.push_back(one->second.erased);
    else if (const auto pack = packs.find(parameter.id); pack != packs.end())
      arguments.insert(arguments.end(), pack->second.begin(),
                       pack->second.end());
  }
  return makeSignature(declared, nullptr, arguments, parameters,
                       &use.result.erased);
}

Typed renamed(const Typed &shape, const std::vector<Region> &regions) {
  Typed result = shape;
  for (Region &region : result.regions)
    if (region != staticRegion && region != boundRegion)
      region = regions[region - 1];
  return result;
}

Typed TypeTable::memberOf(const Typed &object, const Typed &shape) {
  if (const auto joined = joinedSlots.find(object.type);
      joined != joinedSlots.end())
    for (const auto &[first, second] : joined->second)
      if (object.regions[first] != object.regions[second])
        fail("a member whose signature has one lifetime for two of its object");
  return renamed(shape, object.regions);
}

std::vector<std::pair<SchemeMember, Typed>>
TypeTable::members(const Typed &object) {
  Members result = memberShape(object.type);
  for (auto &[member, value] : result)
    value = memberOf(object, value);
  return result;
}

Typed TypeTable::field(const Typed &object, SymbolId symbol) {
  if (object.type.kind != Kind::Class && object.type.kind != Kind::Enum)
    return {};
  const Members &shapes = memberShape(object.type);
  for (const auto &[member, shape] : shapes)
    if (member.kind == SchemeMember::Kind::Field && member.selection == symbol)
      return memberOf(object, shape);
  if (object.type.kind == Kind::Enum)
    if (const auto element = payloadOf(symbol))
      return payload(object, element->first, element->second);
  for (const auto &[member, shape] : shapes)
    if (member.kind == SchemeMember::Kind::Base)
      if (Typed found = field(memberOf(object, shape), symbol);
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
      return memberOf(object, shape);
  fail("a payload its enum's scheme does not list");
  return {};
}

Typed TypeTable::base(const Typed &object, std::size_t position) {
  for (const auto &[member, shape] : memberShape(object.type))
    if (member.kind == SchemeMember::Kind::Base && member.selection == position)
      return memberOf(object, shape);
  fail("a base its class's scheme does not list");
  return {};
}

// Another class may stand behind an owner of a polymorphic one. A variable, a
// field, a base and an element are of exactly their type.
bool TypeTable::open(const SemanticType &type) const {
  if (type.kind != Kind::Class)
    return false;
  const auto instance = program.findClassByType(type);
  return instance != program.classInstances().end() &&
         (instance->polymorphic || instance->abstract);
}

// A callable for any lifetime can be used as one for some lifetime unless the
// two uses could then share a place that takes such a value. That is what a
// `mut` pointer or reference inside it leads to. Its class may only have a
// virtual method in the way (LC-4): then every class of the program that
// derives from the interface shows what its objects keep.
bool TypeTable::fixes(std::size_t carrier) {
  if (const auto known = fixing.find(carrier); known != fixing.end())
    return known->second;
  const SemanticType type = carriers[carrier - 1];
  Typed value{.type = type};
  const std::vector<SlotKind> kinds = layout(type).kinds;
  for (std::size_t i = 0; i < kinds.size(); ++i)
    value.regions.push_back(static_cast<Region>(i + 1));
  bool found = false;
  std::vector<Typed> met;
  // Nothing is known about a class whose members can't be described. That is
  // no fault of the body that asks.
  const Report outer =
      std::exchange(report, [&](const std::string &) { found = true; });
  findFixed(value, false, met, [&](Region region) {
    if (region != staticRegion && region <= kinds.size())
      found = found || kinds[region - 1] != SlotKind::Value;
  });
  report = outer;
  fixing.emplace(carrier, found);
  return found;
}

void TypeTable::findFixed(const Typed &value, bool base,
                          std::vector<Typed> &met,
                          const std::function<void(Region)> &mark) {
  const auto everything = [&] { std::ranges::for_each(value.regions, mark); };
  if (value.regions.empty())
    return;
  if (met.size() >= depthLimit)
    return everything();
  switch (value.type.kind) {
  case Kind::StringView:
  case Kind::CString:
  case Kind::FunctionSignature:
    return;
  case Kind::Reference:
  case Kind::RawPointer:
    if ((value.type.kind == Kind::Reference
             ? value.type.referenceAccess
             : value.type.pointerAccess) == AccessMode::Mutable)
      return everything();
    break;
  case Kind::Array:
  case Kind::UniqueOwner:
  case Kind::SharedPointer:
  case Kind::TypePack:
    break;
  case Kind::Lambda:
    for (std::size_t i = 0; i < captures(value.type); ++i)
      findFixed(capture(value, i), false, met, mark);
    return;
  case Kind::Class:
  case Kind::Enum: {
    if (const auto outer = std::ranges::find(met, value.type, &Typed::type);
        !base && outer != met.end())
      return outer->regions == value.regions ? void() : everything();
    const MirClassInstance *instance = nullptr;
    if (value.type.kind == Kind::Class)
      if (const auto found = program.findClassByType(value.type);
          found != program.classInstances().end())
        instance = &*found;
    if (value.type.kind == Kind::Class && !instance)
      return everything();
    if (instance && instance->compilerCapability ==
                        CompilerCapabilityTypeKind::PolymorphicStorage)
      break;
    // A function pointer keeps nothing of what its signature names.
    if (instance && instance->compilerCapability ==
                        CompilerCapabilityTypeKind::FunctionPointer)
      return;
    if (instance &&
        instance->compilerCapability != CompilerCapabilityTypeKind::None)
      return everything();
    met.push_back(value);
    // What the class's own scheme settles, such as the elements that a buffer
    // owns behind its pointer.
    const std::vector<RegionVariance> variance = layout(value.type).variance;
    const std::function<void(Region)> own = [&](Region region) {
      for (std::size_t i = 0; i < value.regions.size(); ++i)
        if (value.regions[i] == region &&
            variance[i] == RegionVariance::Invariant)
          mark(region);
    };
    for (const auto &[member, child] : members(value))
      findFixed(child, member.kind == SchemeMember::Kind::Base, met, own);
    if (!base && open(value.type))
      findFixedBelow(value, met, mark);
    met.pop_back();
    return;
  }
  default:
    return everything();
  }
  for (std::size_t i = 0; i < value.type.arguments.size(); ++i)
    findFixed(argument(value, i), false, met, mark);
}

// The same for what the classes that derive from the object's class add.
void TypeTable::findFixedBelow(const Typed &value, std::vector<Typed> &met,
                               const std::function<void(Region)> &mark) {
  for (const MirClassInstance &derived : program.classInstances()) {
    if (std::ranges::none_of(derived.bases, [&](const HirBaseInstance &base) {
          return base.type == value.type;
        }))
      continue;
    Typed object{.type = derived.type};
    for (std::size_t i = slots(derived.type); i > 0; --i)
      object.regions.push_back(static_cast<Region>(object.regions.size() + 1));
    for (const auto &[member, base] : members(object)) {
      if (member.kind != SchemeMember::Kind::Base || base.type != value.type)
        continue;
      // Its lifetimes that the interface does not name don't matter here.
      Typed seen{.type = derived.type,
                 .regions = std::vector(object.regions.size(), staticRegion)};
      for (std::size_t i = 0; i < base.regions.size(); ++i)
        if (base.regions[i] != staticRegion && base.regions[i] != boundRegion)
          seen.regions[base.regions[i] - 1] = value.regions[i];
      findFixed(seen, false, met, mark);
    }
  }
}

void TypeTable::observe(const Typed &value, bool exact, Observation &into) {
  if (value.regions.empty())
    return;
  const auto everything = [&] {
    for (const Region region : value.regions)
      into.mark(region);
  };
  switch (value.type.kind) {
  case Kind::Array:
  case Kind::TypePack:
    for (std::size_t i = 0; i < value.type.arguments.size(); ++i)
      observe(argument(value, i), exact, into);
    return;
  case Kind::UniqueOwner:
  case Kind::SharedPointer:
    for (std::size_t i = 0; i < value.type.arguments.size(); ++i)
      observe(argument(value, i), false, into);
    return;
  case Kind::Lambda:
    // Captures are destroyed one by one; a captured reference is not.
    for (std::size_t i = 0; i < captures(value.type); ++i)
      observe(capture(value, i), true, into);
    return;
  case Kind::Class:
  case Kind::Enum: {
    const RegionScheme *scheme = declaration(value.type);
    if (!scheme ||
        (scheme->destructor.written && !scheme->destructor.unobserved)) {
      everything();
      return;
    }
    if (!exact && open(value.type)) {
      everything();
      return;
    }
    if (into.tooDeep || into.depth >= depthLimit) {
      into.tooDeep = true;
      everything();
      fail("a type whose parts nest too deeply to judge its destruction");
      return;
    }
    std::tuple state{value.type, value.regions, exact};
    if (std::find(into.met.begin(), into.met.end(), state) != into.met.end())
      return;
    into.met.push_back(std::move(state));
    ++into.depth;
    for (const auto &[member, inner] : members(value))
      observe(inner, true, into);
    // A destructor that promises not to look at the elements still destroys
    // them, and they are judged by their own destructors.
    if (scheme->destructor.written)
      for (std::size_t i = 0; i < value.type.arguments.size(); ++i)
        observe(argument(value, i), false, into);
    --into.depth;
    return;
  }
  default:
    // References, views, pointers and scalars are not destroyed.
    return;
  }
}

const std::vector<bool> &TypeTable::observed(const SemanticType &type) {
  return remember(observations, observationFailures, type, [&] {
    const std::size_t count = slots(type);
    std::vector<bool> result(count, false);
    // Slot numbers stand for regions.
    Typed value{.type = type};
    for (Region i = 0; i < count; ++i)
      value.regions.push_back(i + 1);
    Observation into{.mark = [&](Region region) {
      if (region != staticRegion && region <= count)
        result[region - 1] = true;
    }};
    observe(value, true, into);
    return result;
  });
}

bool TypeTable::runsDestructor(const Typed &value,
                               std::vector<SemanticType> &met,
                               std::size_t depth) {
  if (depth >= depthLimit)
    return true;
  switch (value.type.kind) {
  case Kind::Array:
  case Kind::TypePack:
  case Kind::UniqueOwner:
  case Kind::SharedPointer:
    for (std::size_t i = 0; i < value.type.arguments.size(); ++i)
      if (const Typed owned = argument(value, i);
          ((value.type.kind == Kind::UniqueOwner ||
            value.type.kind == Kind::SharedPointer) &&
           open(owned.type)) ||
          runsDestructor(owned, met, depth + 1))
        return true;
    return false;
  case Kind::Lambda:
    for (std::size_t i = 0; i < captures(value.type); ++i)
      if (runsDestructor(capture(value, i), met, depth + 1))
        return true;
    return false;
  case Kind::Class:
  case Kind::Enum: {
    const RegionScheme *scheme = declaration(value.type);
    if (!scheme ||
        (scheme->destructor.written && !scheme->destructor.unobserved))
      return true;
    if (std::find(met.begin(), met.end(), value.type) != met.end())
      return false;
    met.push_back(value.type);
    for (const auto &[member, child] : members(value))
      if (runsDestructor(child, met, depth + 1))
        return true;
    return false;
  }
  default:
    return false;
  }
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
    if (!value.type.arguments.empty()) {
      const Typed owned = argument(value, 0);
      if (open(owned.type)) {
        path.push_back({.kind = Projection::Kind::Owner});
        found.push_back(path);
        path.pop_back();
      } else {
        inner(owned, {.kind = Projection::Kind::Owner});
      }
    }
    return;
  case Kind::Lambda:
    for (std::size_t i = 0; i < captures(value.type); ++i)
      inner(capture(value, i), capturePart(i));
    return;
  case Kind::Class:
  case Kind::Enum: {
    const RegionScheme *scheme = declaration(value.type);
    if (!scheme)
      return;
    const std::size_t id = value.type.kind == Kind::Class
                               ? value.type.classId * 2
                               : value.type.enumId * 2 + 1;
    if (scheme->destructor.written && !scheme->destructor.unobserved) {
      found.push_back(path);
      return;
    }
    // Further objects of the class are parts of this one as a whole.
    if (classes.size() >= depthLimit ||
        std::find(classes.begin(), classes.end(), id) != classes.end()) {
      std::vector<SemanticType> met;
      if (runsDestructor(value, met, 0))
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
  return remember(writers, writerFailures, type, [&] {
    std::vector<std::vector<Projection>> found;
    Typed value{.type = type};
    value.regions.assign(slots(type), staticRegion);
    std::vector<Projection> path;
    std::vector<std::size_t> classes;
    findWriters(value, path, classes, found);
    return found;
  });
}

std::string numbering(const SignatureShape &signature) {
  std::string text;
  const auto number = [&](std::size_t value) {
    text += std::to_string(value) + ' ';
  };
  const auto part = [&](const auto &list, char name) {
    text += name;
    number(list.size());
    for (const auto item : list)
      number(static_cast<std::size_t>(item));
  };
  if (signature.receiver)
    part(signature.receiver->regions, 'r');
  for (const Typed &parameter : signature.parameters)
    part(parameter.regions, 'p');
  if (signature.result)
    part(signature.result->regions, 'o');
  part(signature.unwritten, 'u');
  part(signature.ofClass, 'c');
  part(signature.input, 'i');
  part(signature.generic, 'g');
  // Persist the occurrence relation, including pre-collapse alias identity.
  // Concrete instance/type identity is also part of the enclosing record key.
  if (signature.interfaceDeclaration) {
    text += 'I';
    number(*signature.interfaceDeclaration);
    number(signature.interfaceOriginsComplete);
    number(signature.interfaceLanes.size());
    for (const auto &lanes : signature.interfaceLanes) {
      number(lanes.ordinal);
      number(lanes.pack);
      number(lanes.held);
      number(lanes.signature);
      part(lanes.widths, 'w');
    }
    number(signature.interfaceArguments.size());
    for (const auto &origin : signature.interfaceArguments) {
      number(origin.parameter);
      number(origin.argument);
      number(origin.slot);
      number(origin.identity);
      number(origin.locallyBound);
      number(origin.written);
    }
    number(signature.interfaceOccurrences.size());
    for (const auto &occurrence : signature.interfaceOccurrences) {
      number(static_cast<std::size_t>(occurrence.place));
      number(occurrence.parameter);
      number(occurrence.slot);
      number(occurrence.origin);
      number(occurrence.position);
    }
  }
  text += 'n';
  number(signature.names.size());
  for (const auto &[longer, shorter] : signature.declared) {
    text += 'd';
    number(longer);
    number(shorter);
  }
  return text;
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
