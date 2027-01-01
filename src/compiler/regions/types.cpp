#include "types.h"
#include "../region_binder_contents.h"

#include "gti/mir_effects.h"

#include <algorithm>
#include <unordered_set>
#include <utility>

namespace lang::regions {

bool isOpenType(const SemanticType &type) {
  bool open = false;
  const auto known = [&](const auto &self, const SemanticType &part) -> bool {
    if (part.kind == SemanticType::TypeParameter) {
      open = true;
      return part.genericParameterId != 0 &&
             !part.isAssociatedTypeProjection() && part.arguments.empty();
    }
    return part.kind != SemanticType::Unknown &&
           std::ranges::all_of(part.arguments,
                               [&](const SemanticType &argument) {
                                 return self(self, argument);
                               });
  };
  return known(known, type) && open;
}

std::string lifetimeName(const SignatureShape &signature,
                         std::size_t position) {
  if (position < signature.names.size() && !signature.names[position].empty())
    return "'" + signature.names[position] + "'";
  const auto number = static_cast<Region>(position + 1);
  const auto in = [&](const Typed &typed) {
    return std::ranges::find(typed.regions, number) != typed.regions.end();
  };
  if (signature.receiver && in(*signature.receiver))
    return "a lifetime in the type of 'this'";
  for (std::size_t i = 0; i < signature.parameters.size(); ++i)
    if (in(signature.parameters[i]))
      return "a lifetime in the type of parameter " + std::to_string(i + 1);
  if (signature.result && in(*signature.result))
    return "a lifetime in the type of the result";
  return "lifetime #" + std::to_string(position);
}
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

// Whether a class uses what the callables of such a pattern give in no other
// way.
bool givesOnly(const RegionScheme &scheme, const RegionType &pattern) {
  return !pattern.arguments.empty() &&
         std::ranges::any_of(
             scheme.typeParameters, [&](const SchemeTypeParameter &parameter) {
               const SemanticType &given = pattern.arguments.front().erased;
               return isParameter(given) &&
                      parameter.id == given.genericParameterId &&
                      parameter.variance == RegionVariance::Covariant;
             });
}

// Whether a member uses another signature than that of the pattern, as in
// `std::function_ref`, which gives the object that it calls to the function as
// well. Such a class gets no direction, like `dyn Fn` in Rust. That is a choice
// and no safety boundary: this looks only at the members themselves, and one
// that hides the other signature in a class of its own has a direction.
bool hasOtherSignature(const RegionType &member, const RegionType &pattern) {
  if (member.erased.kind == Kind::FunctionSignature)
    return member.erased != pattern.erased;
  return std::ranges::any_of(member.arguments, [&](const RegionType &argument) {
    return hasOtherSignature(argument, pattern);
  });
}

// Lifetimes from outside have to be the same there.
SlotKind withoutDirection(SlotKind kind) {
  return kind == SlotKind::Value ? kind
         : isFixed(kind)         ? SlotKind::FixedCallable
                                 : SlotKind::Callable;
}

// What a slot of a parameter or of the result is in the signature.
SlotKind inSignature(SlotKind kind, RegionVariance variance, bool taken) {
  const bool value = kind == SlotKind::Value;
  const bool longer =
      value ? variance == RegionVariance::Covariant : isCovariant(kind);
  const bool shorter =
      value ? variance == RegionVariance::Contravariant : isContravariant(kind);
  if (taken ? shorter : longer)
    return value ? SlotKind::CovariantCallable
                 : SlotKind::FixedCovariantCallable;
  if (taken ? longer : shorter)
    return value ? SlotKind::ContravariantCallable
                 : SlotKind::FixedContravariantCallable;
  return value ? SlotKind::Callable : SlotKind::FixedCallable;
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
// How many types behind raw pointers one destruction looks at.
constexpr std::size_t mostUnseen = 256;

// One number for each declaration of a class or an enum.
std::size_t declarationOf(const SemanticType &type) {
  return type.kind == Kind::Class ? type.classId * 2 : type.enumId * 2 + 1;
}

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

const std::optional<RegionStorageDeclaration> &
TypeTable::globalStorage(SymbolId symbol, const HirProgram &hir) {
  const auto [entry, fresh] = globalStorages.try_emplace(symbol);
  if (!fresh)
    return entry->second;
  entry->second = schemes.storageDeclaration(symbol);
  if (!entry->second)
    return entry->second;
  // MIR Symbol roots do not carry an owner instance. Never alias two concrete
  // static fields when one declaration has more than one owner here.
  std::set<HirClassInstanceId> owners;
  for (const auto &step : program.programInitializationPlan().steps)
    if (step.symbol == symbol && step.ownerClass)
      owners.insert(step.ownerClass);
  if (owners.size() > 1) {
    entry->second->identity.clear();
  } else if (!owners.empty() && !entry->second->identity.empty()) {
    if (!storageInstances)
      storageInstances = schemes.instanceIdentities(hir);
    const auto owner = *owners.begin();
    if (owner > storageInstances->classes.size() ||
        storageInstances->classes[owner - 1].empty()) {
      entry->second->identity.clear();
    } else {
      const auto &identity = storageInstances->classes[owner - 1];
      entry->second->identity +=
          ":owner:" + std::to_string(identity.size()) + ":" + identity;
    }
  }
  return entry->second;
}

std::optional<RegionGlobalProjection>
TypeTable::globalProjection(const Projection &projection) {
  using P = RegionGlobalProjection;
  switch (projection.kind) {
  case Projection::Kind::Part:
    switch (projection.id % 4) {
    case 0: {
      const auto symbol = static_cast<SymbolId>(projection.id / 4);
      const auto [entry, fresh] = globalMembers.try_emplace(symbol);
      if (fresh)
        entry->second = schemes.storageMemberIdentity(symbol);
      if (!entry->second || entry->second->empty())
        return std::nullopt;
      return P{P::Kind::Field, *entry->second};
    }
    case 1:
      return P{P::Kind::Base, std::to_string(projection.id / 4)};
    case 2:
      return P{P::Kind::Payload, std::to_string(projection.id / 4)};
    default:
      // A closure capture has no stable member identity in this inventory.
      return std::nullopt;
    }
  case Projection::Kind::ConstantElement:
    return P{P::Kind::ConstantIndex, std::to_string(projection.id)};
  case Projection::Kind::Owner:
    return P{P::Kind::Owner, {}};
  default:
    return std::nullopt;
  }
}

TypeTable::TypeTable(const MirProgram &program, RegionSchemeProvider &schemes,
                     bool trackClasses)
    : program(program), schemes(schemes), trackClasses(trackClasses) {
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

bool TypeTable::sameCaptures(const SemanticType &one,
                             const SemanticType &other) const {
  if (one.kind != Kind::Lambda || other.kind != Kind::Lambda)
    return false;
  const MirLambdaInstance *first = program.findLambdaForType(one);
  const MirLambdaInstance *second = program.findLambdaForType(other);
  return first && second && first->captureSymbols == second->captureSymbols &&
         first->captureModes == second->captureModes &&
         first->captureTypes == second->captureTypes;
}

bool TypeTable::isTask(const SemanticType &type) const {
  if (type.kind != Kind::Class)
    return false;
  const auto owner = program.findClassByType(type);
  return owner != program.classInstances().end() &&
         owner->compilerCapability == CompilerCapabilityTypeKind::AsyncTask;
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
    result.whole.push_back(SlotKind::Value);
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
    for (const SlotKind kind : inner.whole)
      result.whole.push_back(
          outer == RegionVariance::Covariant ? kind : withoutDirection(kind));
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
    for (std::size_t i = 0; i < type.arguments.size(); ++i) {
      nested(type.arguments[i], RegionVariance::Invariant);
      const TypeLayout inner = layout(type.arguments[i]);
      for (std::size_t slot = 0; slot < inner.count; ++slot)
        result.kinds[result.offsets.back() + slot] =
            inSignature(inner.carriers[slot] != 0 ? SlotKind::FixedCallable
                                                  : inner.kinds[slot],
                        inner.variance[slot], i != 0);
    }
    result.whole = result.kinds;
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
      {
        // What reflection gives names types that nothing has to make concrete.
        const Report outer = report;
        if (scheme->describesType && isOpenType(type.arguments[i]))
          report = [&](std::string reason) {
            if (outer && reason != openType)
              outer(std::move(reason));
          };
        nested(type.arguments[i], variance);
        report = outer;
      }
      // A class can use a signature for more than calls, and so can one that
      // derives from it.
      if (type.arguments[i].kind == Kind::FunctionSignature &&
          variance == RegionVariance::Covariant) {
        const std::size_t start = result.offsets.back();
        const std::vector<std::size_t> places =
            layout(type.arguments[i]).offsets;
        const std::size_t taken =
            places.size() > 1 ? start + places[1] : result.count;
        const RegionType &pattern = open[std::min(i, open.size() - 1)];
        const bool all = this->open(type) ||
                         std::ranges::any_of(
                             scheme->members, [&](const SchemeMember &member) {
                               return hasOtherSignature(member.type, pattern);
                             });
        const bool given = !givesOnly(*scheme, pattern);
        for (std::size_t slot = start; slot < result.count; ++slot)
          if (all || (given && slot < taken))
            result.kinds[slot] = result.whole[slot] =
                withoutDirection(result.kinds[slot]);
      }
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
              result.whole[slot] = SlotKind::Callable;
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
    if (!lambda) {
      // A program can name a closure without its definition. Its scheme says
      // how many lifetimes it has, but not what they are for.
      Region next = 0;
      const RegionTypes known =
          schemes.instanceRegionType(type, [&] { return ++next; });
      std::vector<Region> regions;
      if (!known.incomplete)
        flatten(known.types.front(), regions, true);
      for (std::size_t i = 0; i < regions.size(); ++i)
        own(RegionVariance::Invariant);
      fail(std::string(undefinedClosure));
      break;
    }
    if (type.arguments.size() < first ||
        lambda->captureModes.size() != type.arguments.size() - first) {
      fail("a closure whose captures its type does not describe");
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
    fail(std::string(openType));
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
    fail("the capture of a closure without its definition");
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
                        bool numbered) {
  const std::function<void(const RegionType &, std::unordered_set<Region>)>
      visit = [&](const RegionType &part, std::unordered_set<Region> bound) {
        if (isSignature(part.erased.kind)) {
          if (part.erased.kind != Kind::FunctionSignature)
            return;
          const auto &own = part.binder.printable().regions;
          if (!numbered)
            bound.insert(own.begin(), own.end());
        }
        for (const Region region : part.regions) {
          if (isLost(region))
            fail("a slot with a lifetime that the body does not know");
          regions.push_back(bound.contains(region) ? boundRegion
                            : isLost(region)       ? staticRegion
                                                   : region);
        }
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
// References that share a lifetime can each have a longer one, which gives the
// result the same choices: it lives as long as all of them. So can the other
// types that hold one lifetime, which `shortens` knows, while the result does
// not name it.
std::string spelled(const RegionType &signature,
                    const std::function<bool(const SemanticType &)> &shortens) {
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
          const auto &[regions, bounds] = part.binder.printable();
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
  // The lifetimes that references share so, with one for each reference.
  std::unordered_map<Region, std::vector<Region>> apart;
  std::unordered_map<const RegionType *, Region> own;
  Region next = 0;
  const std::function<void(const RegionType &)> last =
      [&](const RegionType &part) {
        for (const auto *regions :
             {&part.regions, &part.binder.printable().regions})
          for (const Region region : *regions)
            if (region != boundRegion && !isLost(region))
              next = std::max(next, region);
        for (const RegionType &argument : part.arguments)
          last(argument);
      };
  last(signature);
  const std::function<std::size_t(const RegionType &, Region)> uses =
      [&](const RegionType &part, Region region) {
        auto count =
            static_cast<std::size_t>(std::ranges::count(part.regions, region));
        for (const RegionType &argument : part.arguments)
          count += uses(argument, region);
        return count;
      };
  const std::function<void(const RegionType &)> separate =
      [&](const RegionType &part) {
        if (isSignature(part.erased.kind) && !part.arguments.empty())
          for (const Region region : part.binder.printable().regions) {
            std::vector<const RegionType *> sharing;
            std::size_t all = 0;
            for (std::size_t i = 1; i < part.arguments.size(); ++i) {
              const RegionType &parameter = part.arguments[i];
              all += uses(parameter, region);
              if (!parameter.packExpansion && !parameter.regions.empty() &&
                  parameter.regions.front() == region &&
                  (parameter.erased.kind == Kind::Reference ||
                   (!uses(part.arguments.front(), region) &&
                    parameter.regions.size() == 1 &&
                    shortens(parameter.erased))))
                sharing.push_back(&parameter);
            }
            if (sharing.size() < 2 || sharing.size() != all ||
                std::ranges::any_of(part.binder.printable().bounds,
                                    [&](const SchemeOutlives &bound) {
                                      const Region *longer =
                                          std::get_if<SchemeRegion>(
                                              &bound.longer);
                                      return bound.shorter == region ||
                                             (longer && *longer == region);
                                    }))
              continue;
            for (const RegionType *parameter : sharing)
              own.emplace(parameter, apart[region].emplace_back(++next));
          }
        for (const RegionType &argument : part.arguments)
          separate(argument);
      };
  separate(signature);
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
        const auto alone = own.find(&part);
        for (const Region region : part.regions)
          text += number(alone != own.end() ? alone->second : region) + " ";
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
        const auto resultUses = [&](Region region) {
          return uses(part.arguments.front(), region) != 0;
        };
        for (const Region region : part.binder.printable().regions)
          if (const auto shared = apart.find(region);
              shared != apart.end() && resultUses(region))
            for (const Region longer : shared->second)
              bounds.insert(number(longer) + ":" + number(region));
        // A lifetime of one call is not one of each call inside it. What the
        // whole signature binds can be missing there, where its type comes from
        // a pattern.
        if (&part != &signature)
          for (const Region region : part.binder.printable().regions) {
            const auto shared = apart.find(region);
            if (shared != apart.end())
              for (const Region one : shared->second)
                bounds.insert("binds " + number(one));
            if (shared != apart.end() ? resultUses(region)
                                      : !supplier.contains(region))
              bounds.insert("binds " + number(region));
          }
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

// Gives signatures beside each other numbers of their own. A type argument that
// holds a signature brings the same ones to each place where it stands. A
// signature that repeats those of one around it keeps them.
void separateSignatures(RegionType &signature) {
  Region next = 0;
  const std::function<void(const RegionType &)> last =
      [&](const RegionType &part) {
        for (const auto *regions :
             {&part.regions, &part.binder.printable().regions})
          for (const Region region : *regions)
            if (region != boundRegion && !isLost(region))
              next = std::max(next, region);
        for (const RegionType &argument : part.arguments)
          last(argument);
      };
  last(signature);
  std::unordered_set<Region> seen;
  const std::function<void(RegionType &,
                           const std::unordered_map<Region, Region> &)>
      rename = [&](RegionType &part,
                   const std::unordered_map<Region, Region> &changed) {
        const auto change = [&](Region &region) {
          if (const auto found = changed.find(region); found != changed.end())
            region = found->second;
        };
        std::ranges::for_each(part.regions, change);
        auto &[regions, bounds] = contentsOf(part.binder);
        std::ranges::for_each(regions, change);
        for (SchemeOutlives &bound : bounds) {
          change(bound.shorter);
          if (Region *const longer = std::get_if<SchemeRegion>(&bound.longer))
            change(*longer);
        }
        for (RegionType &argument : part.arguments)
          rename(argument, changed);
      };
  const std::function<void(RegionType &, std::unordered_set<Region>)> visit =
      [&](RegionType &part, std::unordered_set<Region> around) {
        const auto &own = part.binder.printable().regions;
        std::unordered_map<Region, Region> changed;
        for (const Region region : own)
          if (!around.contains(region) && !seen.insert(region).second)
            changed.emplace(region, ++next);
        if (!changed.empty())
          rename(part, changed);
        around.insert(own.begin(), own.end());
        for (RegionType &argument : part.arguments)
          visit(argument, around);
      };
  visit(signature, {});
}

bool onlyBound(const RegionType &part) {
  return std::ranges::all_of(
             part.regions,
             [](Region region) { return region == boundRegion; }) &&
         std::ranges::all_of(part.arguments, onlyBound);
}

bool holds(const RegionType &part, Region region) {
  return std::ranges::find(part.regions, region) != part.regions.end() ||
         std::ranges::any_of(part.arguments, [&](const RegionType &argument) {
           return holds(argument, region);
         });
}

// Whether two signatures bind as many lifetimes and say the same about them.
bool bindAlike(const RegionType &first, const RegionType &second) {
  using Pairs = std::set<std::pair<std::ptrdiff_t, std::ptrdiff_t>>;
  const auto said = [](const RegionType &type) -> std::optional<Pairs> {
    const auto &[regions, bounds] = type.binder.printable();
    const auto place = [&](Region region) -> std::ptrdiff_t {
      return region == staticRegion
                 ? -1
                 : std::ranges::find(regions, region) - regions.begin();
    };
    Pairs result;
    for (const SchemeOutlives &bound : bounds) {
      const auto *const longer = std::get_if<SchemeRegion>(&bound.longer);
      if (!longer || place(*longer) == std::ssize(regions) ||
          place(bound.shorter) == std::ssize(regions))
        return std::nullopt;
      result.emplace(place(*longer), place(bound.shorter));
    }
    return result;
  };
  const std::optional<Pairs> one = said(first);
  return one && one == said(second) &&
         first.binder.printable().regions.size() ==
             second.binder.printable().regions.size();
}

} // namespace

void TypeTable::checkSignatures(const RegionType &shown,
                                const std::unordered_set<Region> &fresh,
                                bool outside) {
  if (shown.erased.kind == Kind::Lambda || !isSignature(shown.erased.kind)) {
    // The scheme of a closure states its call.
    const std::size_t first =
        shown.erased.kind == Kind::Lambda ? firstCapture(shown.erased) : 0;
    for (std::size_t i = first; i < shown.arguments.size(); ++i)
      checkSignatures(shown.arguments[i], fresh, outside);
    return;
  }
  RegionType type = shown;
  separateSignatures(type);
  // The same type with nothing written. Its signatures bind every lifetime
  // that they name, except those that are `static` there as well.
  const auto matches = [&](const RegionTypes &plain) {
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
            if (isLost(own.regions[i]))
              same = false;
            else if (own.regions[i] != boundRegion &&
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
      const auto shortens = [&](const SemanticType &one) {
        const TypeLayout &known = layout(one);
        return known.count == 1 && known.kinds.front() == SlotKind::Value &&
               known.variance.front() == RegionVariance::Covariant;
      };
      // One in the body's own type parameter has no numbers left to compare.
      // `makeSignature` made it from the type without lifetimes, so it has
      // nothing that the program wrote. Whoever makes such a callable is asked
      // about what was written.
      if (!type.binder.empty() &&
          (onlyBound(type) ? !bindAlike(type, plain.types.front())
                           : spelled(type, shortens) !=
                                 spelled(plain.types.front(), shortens)))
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
      // Without numbers, that shows only in how many it binds.
      if (holds(type, boundRegion) &&
          type.binder.printable().regions.size() + named.size() !=
              plain.types.front().binder.printable().regions.size())
        same = false;
      for (const SchemeOutlives &bound :
           plain.types.front().binder.printable().bounds)
        if (named.contains(bound.shorter))
          same = false;
    }
    return same;
  };
  // A result that the signature leaves unwritten borrows from the arguments;
  // the type of an instance does not say so. Calls treat both alike.
  Region next = 0;
  const RegionSource number = [&] { return ++next; };
  bool same = false;
  for (const RegionTypes &plain :
       {schemes.freshRegionType(type.erased, number),
        schemes.instanceRegionType(type.erased, number)}) {
    if (plain.incomplete || plain.types.size() != 1) {
      fail("a signature without lifetimes" +
           (plain.incomplete ? ": " + *plain.incomplete : std::string()));
      return;
    }
    same = same || matches(plain);
  }
  if (!same)
    fail("a callable's signature that names a lifetime from outside or relates "
         "its own");
}

std::optional<Typed> TypeTable::written(const SignatureShape &body,
                                        const RegionType &type,
                                        const SemanticType *local) {
  Region next = unwrittenRegion;
  const RegionSource fresh = [&] { return ++next; };
  RegionSubstitution substitution = body.substitution;
  // The signature of a lambda need not name a type parameter that its body
  // does. The local's own type says what it stands for, and the lifetimes in
  // there are as open as without the written type.
  if (local) {
    const RegionTypes numbered = schemes.instanceRegionType(*local, fresh);
    RegionSubstitution matched{.regions = {},
                               .types = body.substitution.types,
                               .values = body.substitution.values};
    RegionBindingRemainder unused;
    if (!numbered.incomplete && numbered.types.size() == 1 &&
        bindRegionType(type, numbered.types.front(), matched, unused))
      substitution.types.merge(matched.types);
  }
  const RegionTypes applied =
      schemes.substituteRegionTypes({type}, substitution, {}, fresh);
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

std::vector<std::pair<Region, Region>>
TypeTable::writtenBounds(const SignatureShape &body,
                         const std::vector<SchemeOutlives> &bounds) {
  std::vector<std::pair<Region, Region>> result;
  const auto own = [&](SchemeRegion region) {
    const auto known = body.substitution.regions.find(region);
    return known == body.substitution.regions.end() ? region : known->second;
  };
  for (const SchemeOutlives &bound : bounds) {
    std::vector<Region> longer;
    if (const auto *region = std::get_if<SchemeRegion>(&bound.longer)) {
      longer.push_back(own(*region));
    } else {
      const auto type = body.substitution.types.find(
          std::get<GenericParameterId>(bound.longer));
      if (type == body.substitution.types.end()) {
        fail("a lifetime written for a type parameter without its type");
        continue;
      }
      flatten(type->second, longer);
    }
    // Whatever a signature binds, the callable itself lives as long.
    for (const Region one : longer)
      if (one != boundRegion)
        result.emplace_back(one, own(bound.shorter));
  }
  return result;
}

namespace {

// A closure's own scheme has a parameter pack in one place, where the concrete
// type has each of its elements.
void spreadPacks(RegionType &type, const SemanticType &actual) {
  if (type.erased.kind != actual.kind)
    return;
  if (actual.kind == Kind::Lambda && type.erased.lambdaId == actual.lambdaId) {
    std::vector<RegionType> arguments;
    for (RegionType &argument : type.arguments) {
      const std::size_t next = arguments.size();
      if (argument.erased.concretePack &&
          (next >= actual.arguments.size() ||
           !actual.arguments[next].concretePack))
        std::ranges::move(argument.arguments, std::back_inserter(arguments));
      else
        arguments.push_back(std::move(argument));
    }
    type.arguments = std::move(arguments);
    if (type.arguments.size() != actual.arguments.size())
      return;
    type.erased = actual;
  }
  if (type.arguments.size() != actual.arguments.size())
    return;
  for (std::size_t i = 0; i < type.arguments.size(); ++i)
    spreadPacks(type.arguments[i], actual.arguments[i]);
  if (type.erased.arguments.size() == actual.arguments.size())
    for (std::size_t i = 0; i < type.arguments.size(); ++i)
      type.erased.arguments[i] = type.arguments[i].erased;
}

} // namespace

std::optional<Typed>
TypeTable::concrete(const RegionType &type, const SemanticType &actual,
                    const std::unordered_set<Region> &fresh) {
  checkSignatures(type, fresh, true);
  Typed result{.type = actual};
  RegionType spread = type;
  spreadPacks(spread, actual);
  flatten(spread, result.regions, true);
  if (!sameShape(spread.erased, actual) ||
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
  const RegionTypes actual = schemes.instanceRegionType(type, fresh);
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
      schemes.instanceRegionType(object.type, [&] { return ++next; });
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
  return signature({kind, instance}, [&] {
    const RegionScheme *found = scheme(owner.kind, owner.id);
    return found ? makeSignature(*found, object, typeArguments, parameters,
                                 result, bindsCallables(kind, instance),
                                 dispatches(kind, instance))
                 : std::nullopt;
  });
}

void TypeTable::bindCallables(MirBodyKind kind, std::size_t instance) {
  binding.emplace(kind, instance);
}
void TypeTable::unbindCallables(MirBodyKind kind, std::size_t instance) {
  binding.erase({kind, instance});
}
bool TypeTable::bindsCallables(MirBodyKind kind, std::size_t instance) const {
  if (binding.contains({kind, instance}))
    return true;
  // Whoever calls a virtual method doesn't know which body runs, and nobody
  // calls a destructor.
  return (kind == MirBodyKind::Destructor || dispatches(kind, instance)) &&
         asCreated != BodyKey{kind, instance};
}
void TypeTable::eachCreationNeeds(
    HirClassInstanceId object,
    const std::function<void(const CreationNeeds &)> &visit) {
  const auto known = creationNeeds.find(object);
  if (known == creationNeeds.end())
    return;
  for (const auto &[body, needs] : known->second)
    visit(needs);
}
bool TypeTable::demands(HirClassInstanceId id) {
  if (!demanding) {
    demanding.emplace();
    for (const MirDestructorInstance &destructor :
         program.destructorInstances())
      demanding->insert(destructor.owner);
    for (const MirFunctionInstance &method : program.functionInstances())
      if (method.owner && dispatches(MirBodyKind::Function, method.id))
        demanding->insert(*method.owner);
  }
  return demanding->contains(id);
}
const std::vector<TypeTable::NamedObject> &
TypeTable::namedObjects(const SemanticType &type) {
  return remember(named, namedFailures, type, [&] {
    Typed value{.type = type};
    for (std::size_t i = slots(type); i > 0; --i)
      value.regions.push_back(static_cast<Region>(value.regions.size() + 1));
    NamedSearch search;
    findNamed(value, search);
    return std::move(search.found);
  });
}

void TypeTable::findNamed(const Typed &value, NamedSearch &search) {
  // A type without lifetimes can have a member with one, such as `static`.
  // Function pointers are left out: one that returns an object by value cannot
  // be written (GTI-S2093). If that changes, their results belong here.
  switch (value.type.kind) {
  case Kind::Array:
  case Kind::TypePack:
  case Kind::Reference:
  case Kind::RawPointer:
  case Kind::UniqueOwner:
  case Kind::SharedPointer:
    for (std::size_t i = 0; i < value.type.arguments.size(); ++i)
      findNamed(argument(value, i), search);
    return;
  case Kind::Lambda:
    for (std::size_t i = 0; i < captures(value.type); ++i)
      findNamed(capture(value, i), search);
    return;
  case Kind::Class:
  case Kind::Enum:
    break;
  default:
    return;
  }
  if (!search.seen[value.type].insert(value.regions).second)
    return;
  if (value.type.kind == Kind::Class) {
    const auto found = program.findClassByType(value.type);
    if (found != program.classInstances().end()) {
      if (found->compilerCapability ==
          CompilerCapabilityTypeKind::FunctionPointer)
        return;
      if (demands(found->id))
        search.found.push_back({found->id, value.regions});
    }
  }
  // A type that keeps growing comes back to the same declaration. A chain of
  // different ones has an end, however long it is.
  const std::size_t id = declarationOf(value.type);
  std::size_t &around = search.around[id];
  constexpr std::size_t mostObjects = 1 << 16;
  if (around >= depthLimit || ++search.objects > mostObjects)
    return fail("a type whose parts nest too deeply to find its objects");
  ++around;
  for (const auto &[member, child] : members(value))
    findNamed(child, search);
  --search.around[id];
}

const TypeTable::OwnedObjects &
TypeTable::ownedObjects(const SemanticType &type) {
  return remember(owned, ownedFailures, type, [&] {
    Typed value{.type = type};
    for (std::size_t i = slots(type); i > 0; --i)
      value.regions.push_back(static_cast<Region>(value.regions.size() + 1));
    NamedSearch search;
    findOwned(value, search, false);
    OwnedObjects result;
    for (const NamedObject &object : search.found) {
      result.classes.insert(object.id);
      for (const auto &bound :
           bounds({.type = program.findClassInstance(object.id)->type,
                   .regions = object.regions}))
        if (bound.first != bound.second && bound.first != staticRegion &&
            std::ranges::find(result.bounds, bound) == result.bounds.end())
          result.bounds.push_back(bound);
    }
    return result;
  });
}

// MIR lists the destructors of a cleanup without asking this table. One that
// the walk of `findOwned` misses would count on what nobody showed.
void TypeTable::checkOwned(const MirDropType &dropped) {
  const OwnedObjects &known = ownedObjects(dropped.type);
  const auto check = [&](HirClassInstanceId id) {
    const MirClassInstance *instance = program.findClassInstance(id);
    if (instance && slots(instance->type) != 0 && !known.classes.contains(id))
      fail("a destructor of a class that its owner does not show");
  };
  for (const HirDestructorInstanceId id : mirDropDestructorTargets(dropped))
    if (const auto *destructor = program.findDestructorInstance(id))
      check(destructor->owner);
  const auto owners = [&](const auto &self, const MirDropType &step) -> void {
    if (step.polymorphicCleanup && step.uniquePointeeClass &&
        demands(*step.uniquePointeeClass))
      check(*step.uniquePointeeClass);
    for (const MirDropType &part : step.aggregate)
      self(self, part);
  };
  owners(owners, dropped);
}

// A class without a destructor and virtual methods counts for nothing itself:
// no body of it runs that no call names.
void TypeTable::findOwned(const Typed &value, NamedSearch &search,
                          bool destroyed) {
  const auto inside = [&] {
    for (std::size_t i = 0; i < value.type.arguments.size(); ++i)
      findOwned(argument(value, i), search, destroyed);
  };
  switch (value.type.kind) {
  case Kind::RawPointer:
    // Nothing is destroyed through a read-only pointer.
    if (destroyed && value.type.pointerAccess == AccessMode::Mutable)
      inside();
    return;
  case Kind::Array:
  case Kind::TypePack:
  case Kind::UniqueOwner:
  case Kind::SharedPointer:
    return inside();
  case Kind::Lambda:
    for (std::size_t i = 0; i < captures(value.type); ++i)
      findOwned(capture(value, i), search, destroyed);
    return;
  case Kind::Class:
  case Kind::Enum:
    break;
  default:
    return;
  }
  if (const RegionScheme *scheme = declaration(value.type))
    destroyed |= scheme->destructor.written;
  // The same part counts for more inside a class with a destructor.
  if (!(destroyed ? search.seenDestroyed : search.seen)[value.type]
           .insert(value.regions)
           .second)
    return;
  if (value.type.kind == Kind::Class) {
    const auto found = program.findClassByType(value.type);
    if (found != program.classInstances().end()) {
      if (found->compilerCapability ==
          CompilerCapabilityTypeKind::FunctionPointer)
        return;
      if (demands(found->id))
        search.found.push_back({found->id, value.regions});
      // Storage can keep objects that no member shows.
      if (found->compilerCapability != CompilerCapabilityTypeKind::None)
        inside();
    }
  }
  const std::size_t id = declarationOf(value.type);
  std::size_t &around = search.around[id];
  constexpr std::size_t mostObjects = 1 << 16;
  if (around >= depthLimit || ++search.objects > mostObjects)
    return fail("a type whose parts nest too deeply to find what it owns");
  ++around;
  for (const auto &[member, child] : members(value))
    findOwned(child, search, destroyed);
  --search.around[id];
}

std::optional<HirClassInstanceId>
TypeTable::ownerOf(const BodyKey &method) const {
  if (method.first == MirBodyKind::Destructor) {
    const auto *destructor = program.findDestructorInstance(method.second);
    return destructor ? std::optional(destructor->owner) : std::nullopt;
  }
  const auto *function = method.first == MirBodyKind::Function
                             ? program.findFunctionInstance(method.second)
                             : nullptr;
  return function ? function->owner : std::nullopt;
}
bool TypeTable::dispatches(MirBodyKind kind, std::size_t instance) const {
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
                         bool dispatched) {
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

  // The instance says what the type parameters stand for: the class's first,
  // then the declaration's own. The object also says which of the class's
  // lifetimes are one: `Box<int&>` may name its argument's in its own slots.
  if (object)
    if (const RegionScheme *owner = closure ? &scheme : declaration(*object)) {
      const RegionType *open = owner->receiver ? &*owner->receiver : nullptr;
      // The type of a closure states its call as well, so it also says what
      // the type parameters around it stand for.
      if (scheme.receiver)
        open = scheme.receiver->erased.kind == Kind::Reference
                   ? &scheme.receiver->arguments.front()
                   : &*scheme.receiver;
      const RegionTypes self = schemes.instanceRegionType(*object, fresh);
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
  for (const SchemeTypeParameter &parameter : scheme.typeParameters)
    if (parameter.pack)
      packIds.insert(parameter.id);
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
    const RegionTypes numbered = schemes.instanceRegionType(actual, fresh);
    if (numbered.incomplete) {
      fail("a type without lifetimes: " + *numbered.incomplete);
      return std::nullopt;
    }
    substitution.types.emplace(parameter.id, numbered.types.front());
  }

  // Matching the concrete types adds the compile-time values, and only them:
  // the lifetimes and types are known.
  const auto bind = [&](const RegionType &open, const SemanticType &actual) {
    const RegionTypes numbered = schemes.instanceRegionType(actual, fresh);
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

  // What the object's type only names in the signature of a callable is chosen
  // anew by each call. So a parameter's lifetime is not the object's, even if
  // one type argument brings both; a body that needs more has to say so. The
  // interface behind an erased callable names such a lifetime like any other,
  // so its virtual methods do the same.
  // An argument still has to have the lifetime that the object's type names
  // (`askedOfCall`). Where a callable is for any, that asks for nothing.
  std::vector<Region> perObject;
  std::vector<Region> perCallable;
  std::vector<std::pair<Region, Region>> asked;
  std::unordered_map<Region, Region> objects;
  if (shape.receiver && !closure &&
      scheme.owner.kind != SchemeOwner::Kind::Constructor) {
    std::unordered_set<Region> tied;
    for (const Own &one : own)
      tied.insert(one.region);
    if (shape.result)
      tied.insert(shape.result->regions.begin(), shape.result->regions.end());
    // Whether an argument gives a borrow of that lifetime, and takes one.
    struct Use {
      bool given = false;
      bool taken = false;
    };
    std::unordered_map<Region, Use> passedIn;
    for (const Typed &parameter : shape.parameters) {
      const TypeLayout &slots = layout(parameter.type);
      for (std::size_t i = 0; i < slots.kinds.size(); ++i)
        if (slots.kinds[i] == SlotKind::Value) {
          Use &use = passedIn[parameter.regions[i]];
          use.given |= slots.variance[i] != RegionVariance::Contravariant;
          use.taken |= slots.variance[i] != RegionVariance::Covariant;
        } else {
          tied.insert(parameter.regions[i]);
        }
    }
    const std::vector<SlotKind> &kinds = layout(shape.receiver->type).kinds;
    for (std::size_t i = 0; i < kinds.size(); ++i)
      if (kinds[i] == SlotKind::Value && !dispatched)
        tied.insert(shape.receiver->regions[i]);
    const auto apart = [&](Region region) {
      return region != staticRegion && region != boundRegion &&
             passedIn.contains(region) && !tied.contains(region);
    };
    // What the signature says about two of them holds for both pairs.
    for (bool changed = true; changed;) {
      changed = false;
      for (const auto &[longer, shorter] : bounds)
        if (apart(longer) != apart(shorter)) {
          tied.insert({longer, shorter});
          changed = true;
        }
    }
    for (std::size_t i = 0; i < kinds.size(); ++i) {
      Region &region = shape.receiver->regions[i];
      if (!apart(region))
        continue;
      const auto [known, added] = objects.try_emplace(region, staticRegion);
      if (added) {
        known->second = fresh();
        (kinds[i] == SlotKind::Value ? perObject : perCallable)
            .push_back(known->second);
        const Use use = passedIn.at(region);
        if (use.given)
          asked.emplace_back(region, known->second);
        if (use.taken)
          asked.emplace_back(known->second, region);
      }
      region = known->second;
    }
    for (std::size_t i = 0, count = bounds.size(); i < count; ++i) {
      const auto longer = objects.find(bounds[i].first);
      const auto shorter = objects.find(bounds[i].second);
      if (longer != objects.end() && shorter != objects.end())
        bounds.emplace_back(longer->second, shorter->second);
    }
  }

  if (shape.receiver) {
    const std::vector<SlotKind> &kinds = layout(shape.receiver->type).kinds;
    for (const Region region : perCallable) {
      std::vector<std::size_t> places;
      bool value = false;
      for (std::size_t i = 0; i < kinds.size(); ++i)
        if (shape.receiver->regions[i] == region) {
          places.push_back(i);
          value |= kinds[i] == SlotKind::Value;
        }
      if (!value)
        shape.chosenSlots.insert(shape.chosenSlots.end(), places.begin(),
                                 places.end());
    }
  }

  // LC-6: a task that a callable or an interface's type argument returns is
  // new at each call. It holds what the call is given, the receiver included.
  if (shape.receiver && shape.result && !closure &&
      scheme.owner.kind != SchemeOwner::Kind::Constructor &&
      isTask(shape.result->type) && !shape.result->regions.empty()) {
    Region &task = shape.result->regions.front();
    const bool callable =
        perCall.contains(task) &&
        std::ranges::none_of(shape.parameters, [&](const Typed &parameter) {
          return std::ranges::find(parameter.regions, task) !=
                 parameter.regions.end();
        });
    if (callable || (dispatched && isParameter(scheme.result->erased))) {
      const Region made = fresh();
      own.push_back({made, Writing::None, {}});
      const auto holds = [&](const Typed &input) {
        const std::vector<SlotKind> &kinds = layout(input.type).kinds;
        for (std::size_t i = 0; i < kinds.size(); ++i)
          if (kinds[i] == SlotKind::Value && input.regions[i] != staticRegion &&
              input.regions[i] != boundRegion && input.regions[i] != task)
            bounds.emplace_back(input.regions[i], made);
      };
      holds(*shape.receiver);
      for (const Typed &parameter : shape.parameters)
        holds(parameter);
      task = made;
    }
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
  const bool constructor = scheme.owner.kind == SchemeOwner::Kind::Constructor;
  if (shape.receiver && !constructor) {
    const auto &kinds = layout(shape.receiver->type).kinds;
    for (std::size_t slot = 0; slot < kinds.size(); ++slot) {
      const Region identity = shape.receiver->regions[slot];
      if (identity == staticRegion || identity == boundRegion ||
          !perCall.contains(identity) || positionOf[identity] != staticRegion ||
          !isFixed(kinds[slot]))
        continue;
      for (const Typed &parameter : shape.parameters) {
        const auto &formal = layout(parameter.type).kinds;
        bool material = false;
        for (std::size_t i = 0; i < formal.size(); ++i)
          if (formal[i] == SlotKind::Value && parameter.regions[i] == identity)
            material = true;
        if (material) {
          shape.invocationSlots.push_back(slot);
          break;
        }
      }
    }
  }
  const auto isBound = [&](Region region) {
    return region != staticRegion && positionOf[region] == staticRegion &&
           !ordinary.contains(region);
  };
  // A nonmaterial type identity is not a value layout. Skip callable-lane
  // classification only for a structurally known symbolic argument that has
  // no occurrence in the receiver, parameters or result. The concrete value
  // checks above and every subsequent material use still require layout().
  std::unordered_set<GenericParameterId> materialParameters;
  const auto material = [&](const auto &self, const RegionType &type) -> void {
    if (isParameter(type.erased))
      materialParameters.insert(type.erased.genericParameterId);
    if (type.erased.kind == Kind::Class && type.erased.classId != 0 &&
        schemes.regionScheme({SchemeOwner::Kind::Class, type.erased.classId})
            .describesType)
      return;
    for (const RegionType &argument : type.arguments)
      self(self, argument);
  };
  if (scheme.receiver)
    material(material, *scheme.receiver);
  for (const RegionType &parameter : scheme.parameters)
    material(material, parameter);
  if (scheme.result)
    material(material, *scheme.result);
  const auto identityOnly = [&](GenericParameterId id, const RegionType &type) {
    if (materialParameters.contains(id))
      return false;
    bool symbolic = false;
    const auto identity = [&](const auto &self, const RegionType &part,
                              std::size_t depth) -> bool {
      const SemanticType &erased = part.erased;
      if (depth > depthLimit || part.packExpansion || erased.concretePack ||
          erased.isAssociatedTypeProjection() || !part.binder.empty() ||
          !part.binder.printable().bounds.empty() ||
          part.arguments.size() != erased.arguments.size())
        return false;
      for (std::size_t i = 0; i < part.arguments.size(); ++i)
        if (part.arguments[i].erased != erased.arguments[i] ||
            !self(self, part.arguments[i], depth + 1))
          return false;
      switch (erased.kind) {
      case Kind::TypeParameter:
        if (!erased.genericParameterId || !part.arguments.empty() ||
            !part.regions.empty())
          return false;
        symbolic = true;
        return true;
      case Kind::Reference:
        return part.arguments.size() == 1 && part.regions.size() == 1;
      case Kind::RawPointer:
      case Kind::Array:
      case Kind::UniqueOwner:
      case Kind::SharedPointer:
        return part.arguments.size() == 1 && part.regions.empty() &&
               erased.arrayLengthParameterId == 0;
      case Kind::Class:
      case Kind::Enum: {
        const SchemeOwner owner{
            erased.kind == Kind::Class ? SchemeOwner::Kind::Class
                                       : SchemeOwner::Kind::Enum,
            erased.kind == Kind::Class ? erased.classId : erased.enumId};
        if (!owner.id)
          return false;
        const RegionScheme &nominal = schemes.regionScheme(owner);
        if (nominal.incomplete || nominal.owner != owner || !nominal.receiver ||
            !nominal.receiver->binder.empty() ||
            !nominal.receiver->binder.printable().bounds.empty() ||
            nominal.receiver->packExpansion || nominal.regions.empty() ||
            nominal.regions.front().kind != SchemeRegionKind::Static ||
            std::ranges::any_of(nominal.receiver->regions,
                                [&](SchemeRegion region) {
                                  return region >= nominal.regions.size() ||
                                         nominal.regions[region].kind ==
                                             SchemeRegionKind::Bound;
                                }) ||
            nominal.receiver->erased.kind != erased.kind ||
            nominal.receiver->erased.classId != erased.classId ||
            nominal.receiver->erased.enumId != erased.enumId ||
            nominal.receiver->arguments.size() != part.arguments.size() ||
            nominal.receiver->erased.arguments.size() !=
                part.arguments.size() ||
            !nominal.receiver->erased.valueArguments.empty() ||
            !erased.valueArguments.empty() ||
            nominal.typeParameters.size() != part.arguments.size() ||
            nominal.receiver->regions.size() != part.regions.size() ||
            std::ranges::any_of(
                nominal.typeParameters,
                [](const auto &parameter) { return parameter.signature; }))
          return false;
        // Admit only a plain nominal parameter list, never a specialization
        // pattern. Every argument names a different declared type parameter;
        // no hidden, repeated, fixed, packed or value argument is inferred.
        std::unordered_set<GenericParameterId> identities;
        for (std::size_t i = 0; i < nominal.typeParameters.size(); ++i) {
          const auto &parameter = nominal.typeParameters[i];
          const RegionType &argument = nominal.receiver->arguments[i];
          if (!parameter.id || !identities.insert(parameter.id).second ||
              argument.erased != SemanticType::typeParameter(parameter.id) ||
              nominal.receiver->erased.arguments[i] != argument.erased ||
              argument.packExpansion || !argument.regions.empty() ||
              !argument.arguments.empty() || !argument.binder.empty() ||
              !argument.binder.printable().bounds.empty())
            return false;
        }
        std::unordered_set<SchemeRegion> ownSlots;
        for (SchemeRegion region : nominal.receiver->regions)
          if (region == staticSchemeRegion || !ownSlots.insert(region).second)
            return false;
        RegionSubstitution matched;
        RegionBindingRemainder remaining;
        return bindRegionType(*nominal.receiver, part, matched, remaining) &&
               remaining.differing.empty() && remaining.bounds.empty();
      }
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
        return part.arguments.empty() && part.regions.empty();
      case Kind::StringView:
      case Kind::CString:
        return part.arguments.empty() && part.regions.size() == 1;
      // Callable positions (including nested ones), packs, unknown identities
      // and anything not established above retain the ordinary refusal path.
      default:
        return false;
      }
    };
    return identity(identity, type, 0) && symbolic;
  };
  std::vector<Region> passed;
  for (const SchemeTypeParameter &parameter : scheme.typeParameters)
    if (const auto type = substitution.types.find(parameter.id);
        type != substitution.types.end()) {
      if (identityOnly(parameter.id, type->second))
        continue;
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
  made.insert(made.end(), perCallable.begin(), perCallable.end());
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
    if (identityOnly(id, type))
      continue;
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
  for (const Region region : perObject)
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
  // What the body and its calls can write.
  // What `flatten` leaves out has no position: the signature of a function
  // pointer and the call of a closure. One that the signature binds is for any
  // lifetime. One from outside must not pass for `static`.
  std::vector<std::vector<SchemeRegion>> binders;
  const std::function<void(RegionType &)> renumber = [&](RegionType &type) {
    binders.push_back(type.binder.printable().regions);
    for (Region &region : type.regions)
      if (region != boundRegion && region < positionOf.size()) {
        if (region == staticRegion || positionOf[region] != staticRegion)
          region = positionOf[region];
        else if (std::ranges::any_of(binders, [&](const auto &own) {
                   return std::ranges::find(own, region) != own.end();
                 }))
          region = boundRegion;
        else
          region += lostRegions;
      }
    // What a signature binds is `boundRegion` by now. Its old number could be
    // that of another lifetime here, which would then seem to be bound.
    RegionBinder::Description &bound = contentsOf(type.binder);
    const auto away = [&](SchemeRegion &region) {
      if (region != staticRegion && region < positionOf.size())
        region += unwrittenRegion / 2;
    };
    for (SchemeRegion &region : bound.regions)
      away(region);
    for (SchemeOutlives &bounds : bound.bounds) {
      if (auto *const longer = std::get_if<SchemeRegion>(&bounds.longer))
        away(*longer);
      away(bounds.shorter);
    }
    for (RegionType &argument : type.arguments)
      renumber(argument);
    binders.pop_back();
  };
  for (const GenericParameterId id : ownParameters) {
    SignatureShape::Argument &argument = shape.arguments.emplace_back();
    argument.parameter = id;
    argument.pack = packIds.contains(id);
    for (const Region region : slotsOf(id))
      argument.regions.push_back(positionOf[region]);
    if (argument.pack || argument.regions.empty())
      continue;
    // Check in the original namespace, before positionOf merges bound
    // occurrences. Both ends of a forwarding edge must match the canonical
    // type with the same binders, bounds and repeated free slots.
    const auto &original = substitution.types.at(id);
    Region serial = 0;
    const auto plain =
        schemes.instanceRegionType(original.erased, [&] { return ++serial; });
    std::vector<std::pair<Region, Region>> pairs;
    if (plain.incomplete || plain.types.size() != 1 ||
        !pairRegions(original, plain.types.front(), pairs) ||
        !pairRegions(plain.types.front(), original, pairs))
      continue;
    std::vector<Region> left, right;
    flatten(original, left, true);
    flatten(plain.types.front(), right, true);
    if (left.size() != right.size())
      continue;
    std::unordered_map<Region, Region> forward{{staticRegion, staticRegion}},
        reverse = forward;
    argument.canonical = true;
    for (std::size_t i = 0; i < left.size(); ++i)
      if (forward.emplace(left[i], right[i]).first->second != right[i] ||
          reverse.emplace(right[i], left[i]).first->second != left[i])
        argument.canonical = false;
    if (scheme.result && scheme.result->erased.kind == Kind::RawPointer &&
        scheme.result->arguments.size() == 1 && shape.result &&
        shape.result->regions == argument.regions) {
      const auto &pointee = scheme.result->arguments.front().erased;
      argument.returnedPointee = pointee.kind == Kind::TypeParameter &&
                                 !pointee.isAssociatedTypeProjection() &&
                                 pointee.genericParameterId == id;
    }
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
  // A call that writes the class, as `View<static>::make()` does, is held to
  // these lifetimes. Without them it would be judged as if nothing was written.
  if (owner && owner->receiver && !scheme.receiver) {
    const RegionTypes self = schemes.substituteRegionTypes(
        {*owner->receiver}, shape.substitution, {}, fresh);
    if (self.incomplete || self.types.size() != 1) {
      fail("a static method's class without lifetimes" +
           (self.incomplete ? ": " + *self.incomplete : std::string()));
      return std::nullopt;
    }
    flatten(self.types.front(), shape.owner.emplace());
    if (std::ranges::any_of(*shape.owner, [&](Region region) {
          return region != boundRegion && region > shape.unwritten.size();
        })) {
      fail("a static method's class with a lifetime from elsewhere");
      return std::nullopt;
    }
  }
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
  for (const auto &[longer, shorter] : asked)
    if (positionOf[longer] != boundRegion && positionOf[shorter] != boundRegion)
      shape.askedOfCall.emplace_back(positionOf[longer], positionOf[shorter]);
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
        scheme.task != relation.shorter &&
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
    std::vector<Region> longer =
        std::holds_alternative<SchemeRegion>(relation.longer)
            ? regionsOf(std::get<SchemeRegion>(relation.longer))
            : slotsOf(std::get<GenericParameterId>(relation.longer));
    // What is said of a type parameter also holds for the lifetimes that the
    // object's type has in its place.
    if (!longerRegion)
      for (std::size_t i = 0, count = longer.size(); i < count; ++i)
        if (const auto own = objects.find(longer[i]); own != objects.end())
          longer.push_back(own->second);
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
  return shape;
}

const SignatureShape *TypeTable::callable(const SemanticType &signature) {
  const std::optional<SignatureShape> &known =
      remember(callables, callableFailures, signature,
               [&] { return makeCallable(signature, false); });
  return known ? &*known : nullptr;
}

const SignatureShape *
TypeTable::writtenCallable(const SemanticType &signature) {
  const std::optional<SignatureShape> &known =
      remember(writtenCallables, writtenCallableFailures, signature,
               [&] { return makeCallable(signature, true); });
  return known ? &*known : nullptr;
}

std::optional<SignatureShape>
TypeTable::makeCallable(const SemanticType &signature, bool written) {
  if (signature.kind != Kind::FunctionSignature ||
      signature.arguments.empty()) {
    fail("a callable without its signature");
    return std::nullopt;
  }
  Region next = 0;
  // Whoever makes a pointer or calls it relates its result to the arguments
  // where that is needed, so the type of one does not.
  const RegionSource fresh = [&] { return ++next; };
  const RegionTypes made = written
                               ? schemes.freshRegionType(signature, fresh)
                               : schemes.instanceRegionType(signature, fresh);
  if (made.incomplete || made.types.size() != 1) {
    fail("a signature without lifetimes" +
         (made.incomplete ? ": " + *made.incomplete : std::string()));
    return std::nullopt;
  }
  SignatureShape shape;
  std::unordered_map<Region, Region> numbers{{staticRegion, staticRegion}};
  std::vector<SchemeOutlives> required;
  const RegionType one = instantiateSignature(
      made.types.front(),
      [&](SchemeRegion) {
        shape.unwritten.push_back(true);
        numbers.emplace(++next, static_cast<Region>(shape.unwritten.size()));
        return next;
      },
      required);
  const auto numbered = [&](Region region) {
    const auto found = numbers.find(region);
    if (found == numbers.end()) {
      defect("a signature with a lifetime that it does not bind");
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
      for (std::size_t j = 1; j < part.regions.size(); ++j)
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
    const RegionTypes made = schemes.instanceRegionType(type, fresh);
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
  // Raw borrowing re-exposes the very same object. The flow description
  // already checked both directions of binder correspondence. It omits
  // locally bound slots from outlives edges, so keep each callable occurrence
  // by position, including repeated occurrences of a single bound lifetime.
  if (kind == IntrinsicKind::RawBorrow || kind == IntrinsicKind::RawBorrowMut) {
    const auto &pointer = use.parameters.at(0);
    const auto &object = pointer.arguments.at(0);
    const auto &source = shape.parameters.front().regions;
    const auto &target = shape.result.regions;
    const auto &kinds = layout(object.erased).kinds;
    if (pointer.erased.kind != Kind::RawPointer ||
        result.kind != Kind::Reference ||
        object.erased != use.result.arguments.at(0).erased ||
        source.size() != kinds.size() || target.size() != 1 + kinds.size()) {
      fail("a raw borrow without matching pointee slots");
      return shape;
    }
    for (std::size_t i = 0; i < kinds.size(); ++i)
      if (kinds[i] != SlotKind::Value)
        shape.callableIdentities.emplace_back(source[i], target[i + 1]);
  }
  for (const SchemeOutlives &relation : flow.relations)
    shape.relations.emplace_back(numberOf(relation.longer),
                                 numberOf(relation.shorter));
  for (const SchemeOutlives::Term &term : flow.unverified)
    shape.unverified.push_back(numberOf(term));
  const auto numbered = [&](const RegionType &type) {
    Typed value{.type = type.erased};
    flatten(type, value.regions, true);
    for (Region &region : value.regions)
      region = numberOf(region);
    return value;
  };
  for (const IntrinsicFlow::Move &move : flow.moves)
    shape.moves.emplace_back(numbered(move.from), numbered(move.to));
  if (flow.hidden) {
    // Nothing says which slot of the owner stands for one of the object. One
    // that can also take a borrow (LC-4) is the same as each of them.
    const Typed object = numbered(flow.hidden->object);
    const std::vector<RegionVariance> &variance = layout(object.type).variance;
    std::vector<Region> places;
    for (const SchemeRegion place : flow.hidden->slots)
      places.push_back(numberOf(place));
    if (places.empty())
      places.push_back(staticRegion);
    // What a signature binds is no borrow of the object.
    std::vector<Region> own;
    flatten(flow.hidden->object, own);
    for (std::size_t i = 0; i < own.size(); ++i) {
      if (own[i] == boundRegion)
        continue;
      for (const Region place : places) {
        shape.relations.emplace_back(object.regions[i], place);
        if (variance[i] != RegionVariance::Covariant)
          shape.relations.emplace_back(place, object.regions[i]);
      }
    }
  }
  if (flow.construction) {
    shape.construction = numbered(flow.construction->object);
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
  // A program can name a class that it has no instance of. It may be
  // polymorphic.
  const auto instance = program.findClassByType(type);
  return instance == program.classInstances().end() || instance->polymorphic ||
         instance->abstract;
}

// Expand each distinct query once per consumer, after the final round.
TypeTable::ClassQueries TypeTable::classQueries() const {
  ClassQueries result;
  for (const auto &[key, carriers] : consulted)
    for (const auto carrier : carriers) {
      const auto observation = lookups.find(carrier);
      if (observation == lookups.end())
        continue;
      const auto &fixed = observation->second;
      if (fixed.incomplete)
        result[key].incomplete = true;
      for (const auto &[base, implementations] : fixed.queries) {
        auto &seen = result[key].local[base];
        seen.insert(implementations.begin(), implementations.end());
      }
    }
  return result;
}

// A callable for any lifetime can be used as one for some lifetime unless the
// two uses could then share a place that takes such a value. That is what a
// `mut` pointer or reference inside it leads to. Its class may only have a
// virtual method in the way (LC-4): then every class of the program that
// derives from the interface shows what its objects keep.
bool TypeTable::fixes(std::size_t carrier) {
  if (trackClasses && consumer)
    consulted[*consumer].insert(carrier);
  if (const auto known = fixing.find(carrier); known != fixing.end())
    return known->second;
  Lookup result;
  const SemanticType type = carriers[carrier - 1];
  Typed value{.type = type};
  const std::vector<SlotKind> kinds = layout(type).kinds;
  result.incomplete = trackClasses && layoutFailures.contains(type);
  for (std::size_t i = 0; i < kinds.size(); ++i)
    value.regions.push_back(static_cast<Region>(i + 1));
  bool found = false;
  std::vector<Typed> met;
  // Nothing is known about a class whose members can't be described. That is
  // no fault of the body that asks.
  const Report outer = std::exchange(report, [&](const std::string &) {
    found = true;
    result.incomplete = true;
  });
  findFixed(value, false, met, result, [&](Region region) {
    if (region != staticRegion && region <= kinds.size())
      found = found || kinds[region - 1] != SlotKind::Value;
  });
  report = outer;
  belowAnswers += result.below && !found;
  if (trackClasses && (result.incomplete || !result.queries.empty()))
    lookups.emplace(carrier, std::move(result));
  fixing.emplace(carrier, found);
  return found;
}

void TypeTable::findFixed(const Typed &value, bool base,
                          std::vector<Typed> &met, Lookup &result,
                          const std::function<void(Region)> &mark) {
  const auto everything = [&] { std::ranges::for_each(value.regions, mark); };
  if (value.regions.empty())
    return;
  if (met.size() >= depthLimit) {
    result.incomplete = true;
    return everything();
  }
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
      findFixed(capture(value, i), false, met, result, mark);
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
    if (value.type.kind == Kind::Class && !instance) {
      result.incomplete = true;
      return everything();
    }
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
      findFixed(child, member.kind == SchemeMember::Kind::Base, met, result,
                own);
    if (!base && open(value.type))
      findFixedBelow(value, met, result, mark);
    met.pop_back();
    return;
  }
  default:
    return everything();
  }
  for (std::size_t i = 0; i < value.type.arguments.size(); ++i)
    findFixed(argument(value, i), false, met, result, mark);
}

// The same for what the classes that derive from the object's class add.
void TypeTable::findFixedBelow(const Typed &value, std::vector<Typed> &met,
                               Lookup &result,
                               const std::function<void(Region)> &mark) {
  result.below = true;
  // open() established this exact instance. Record even a negative lookup.
  auto *implementations =
      trackClasses ? &result.queries[program.findClassByType(value.type)->id]
                   : nullptr;
  for (const MirClassInstance &derived : program.classInstances()) {
    if (std::ranges::none_of(derived.bases, [&](const HirBaseInstance &base) {
          return base.type == value.type;
        }))
      continue;
    if (implementations)
      implementations->insert(derived.id);
    Typed object{.type = derived.type};
    for (std::size_t i = slots(derived.type); i > 0; --i)
      object.regions.push_back(static_cast<Region>(object.regions.size() + 1));
    bool mapped = false;
    for (const auto &[member, base] : members(object)) {
      if (member.kind != SchemeMember::Kind::Base || base.type != value.type)
        continue;
      mapped = true;
      // Its lifetimes that the interface does not name don't matter here.
      Typed seen{.type = derived.type,
                 .regions = std::vector(object.regions.size(), staticRegion)};
      for (std::size_t i = 0; i < base.regions.size(); ++i)
        if (base.regions[i] != staticRegion && base.regions[i] != boundRegion)
          seen.regions[base.regions[i] - 1] = value.regions[i];
      findFixed(seen, false, met, result, mark);
    }
    if (!mapped)
      result.incomplete = true;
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
      // Behind an owner too, an element is of the type that is written.
      observe(argument(value, i), true, into);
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
    const std::size_t id = declarationOf(value.type);
    if (into.tooDeep || into.around[id] >= depthLimit) {
      into.tooDeep = true;
      everything();
      fail("a type whose parts nest too deeply to judge its destruction");
      return;
    }
    std::tuple state{value.type, value.regions, exact};
    if (std::find(into.met.begin(), into.met.end(), state) != into.met.end())
      return;
    into.met.push_back(std::move(state));
    ++into.around[id];
    for (const auto &[member, inner] : members(value))
      observe(inner, true, into);
    // A destructor that promises not to look at the elements still destroys
    // them, and they are judged by their own destructors.
    if (scheme->destructor.written)
      for (const auto &[owned, itself] : destroyedUnseen(value))
        observe(owned, itself, into);
    --into.around[id];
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

// What a destructor that promises not to look at the elements may destroy
// without a member that shows it: objects of the type arguments, and those
// that a raw pointer or storage without a value of its own leads to.
std::vector<TypeTable::Unseen> TypeTable::destroyedUnseen(const Typed &value) {
  const auto capability = [&](const SemanticType &type) {
    if (type.kind != Kind::Class)
      return CompilerCapabilityTypeKind::None;
    const auto owner = program.findClassByType(type);
    if (owner != program.classInstances().end())
      return owner->compilerCapability;
    fail("the destruction of a class without its instance");
    return CompilerCapabilityTypeKind::None;
  };
  const CompilerCapabilityTypeKind own = capability(value.type);
  const bool inPlace = own == CompilerCapabilityTypeKind::MutexStorage ||
                       own == CompilerCapabilityTypeKind::OptionalStorage ||
                       own == CompilerCapabilityTypeKind::ThreadHandle;
  std::vector<Unseen> found;
  for (std::size_t i = 0; i < value.type.arguments.size(); ++i)
    found.push_back({argument(value, i), inPlace});
  std::vector<Typed> met{value};
  std::vector<Typed> work;
  const auto below = [&](const Typed &outer) {
    for (const auto &[member, child] : members(outer))
      work.push_back(child);
  };
  below(value);
  while (!work.empty()) {
    const Typed next = std::move(work.back());
    work.pop_back();
    const Kind kind = next.type.kind;
    if (kind == Kind::Array || kind == Kind::TypePack) {
      for (std::size_t i = 0; i < next.type.arguments.size(); ++i)
        work.push_back(argument(next, i));
      continue;
    }
    if (kind == Kind::RawPointer && !next.type.arguments.empty()) {
      // Nothing is destroyed through a read-only pointer.
      if (next.type.pointerAccess == AccessMode::Mutable)
        found.push_back({argument(next, 0), false});
      work.push_back(argument(next, 0));
      continue;
    }
    if ((kind != Kind::Class && kind != Kind::Enum) ||
        std::ranges::any_of(met, [&](const Typed &seen) {
          return seen.type == next.type && seen.regions == next.regions;
        }))
      continue;
    // A type can keep growing.
    if (met.size() >= mostUnseen) {
      fail("a type whose parts nest too deeply to judge its destruction");
      break;
    }
    met.push_back(next);
    if (capability(next.type) ==
        CompilerCapabilityTypeKind::UninitializedStorage)
      for (std::size_t i = 0; i < next.type.arguments.size(); ++i) {
        found.push_back({argument(next, i), true});
        work.push_back(found.back().object);
      }
    // A destructor of its own answers for what is behind it.
    if (const RegionScheme *scheme = declaration(next.type);
        scheme && !scheme->destructor.written)
      below(next);
  }
  return found;
}

bool TypeTable::destroysUnseen(const Typed &value,
                               std::vector<SemanticType> &met,
                               std::size_t depth) {
  for (const auto &[owned, itself] : destroyedUnseen(value))
    if ((!itself && open(owned.type)) || runsDestructor(owned, met, depth + 1))
      return true;
  return false;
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
    return scheme->destructor.written && destroysUnseen(value, met, depth);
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
    const std::size_t id = declarationOf(value.type);
    if (scheme->destructor.written && !scheme->destructor.unobserved) {
      found.push_back(path);
      return;
    }
    if (std::vector<SemanticType> met;
        scheme->destructor.written && destroysUnseen(value, met, 0)) {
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

// Whether a cleanup runs a destructor that may use what the value borrows. One
// that promises not to look at the elements is followed to the elements that it
// destroys. Its own variables are no part of the value: a guard among them can
// have a destructor and the element's type as its argument.
bool TypeTable::cleanupRuns(const MirDropType &dropped) {
  std::set<HirDestructorInstanceId> destructors;
  std::set<HirFunctionInstanceId> functions;
  std::vector<const MirBody *> work;
  const auto runs = [&](const MirDropType &step) {
    if (mirDropHasPolymorphicCleanup(step))
      return true;
    for (const HirDestructorInstanceId id : mirDropDestructorTargets(step)) {
      const MirDestructorInstance *one = program.findDestructorInstance(id);
      const MirClassInstance *owner =
          one ? program.findClassInstance(one->owner) : nullptr;
      if (!owner || !owner->unobservedDrop)
        return true;
      if (destructors.insert(id).second)
        work.push_back(&one->body);
    }
    return false;
  };
  if (runs(dropped))
    return true;
  while (!work.empty()) {
    const MirBody &body = *work.back();
    work.pop_back();
    for (const MirBlock &block : body.blocks)
      for (const MirInstruction &one : block.instructions) {
        if ((one.elementCleanup && runs(*one.elementCleanup)) ||
            (one.replacementCleanup && runs(*one.replacementCleanup)))
          return true;
        if (one.functionTarget && functions.insert(*one.functionTarget).second)
          if (const auto *called =
                  program.findFunctionInstance(*one.functionTarget))
            work.push_back(&called->body);
      }
  }
  return false;
}

void TypeTable::checkDestruction(const MirDropType &dropped) {
  // The answer is kept by what the cleanup starts with: two cleanups of one
  // type need not agree when one of them is wrong.
  const auto [found, added] =
      cleanups.try_emplace({mirDropDestructorTargets(dropped),
                            mirDropHasPolymorphicCleanup(dropped)});
  if (added)
    found->second = cleanupRuns(dropped);
  if (found->second && !destroys(dropped.type))
    fail("a type whose destructor the lifetimes do not know of");
  checkOwned(dropped);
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
