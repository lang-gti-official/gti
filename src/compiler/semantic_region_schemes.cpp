// RFC 0021 lifetime schemes: every declaration's written types with their
// lifetimes, for the borrow checker. include/gti/region_scheme.h states what a
// scheme means. Nothing here runs until a scheme is asked for, and nothing
// here reports a diagnostic or changes the analysis.
//
// The structure of a type comes from its written form; its erased type comes
// from the ordinary type resolution. Every scheme type is checked against the
// erased type the analysis recorded, so a form that is read differently here
// makes the scheme incomplete instead of silently wrong.

#include "region_binder_contents.h"
#include "semantic_analyzer_impl.h"

#include <algorithm>
#include <map>
#include <set>
#include <span>

namespace lang {

RegionVariance joinRegionVariance(RegionVariance left, RegionVariance right) {
  if (left == RegionVariance::Unused || left == right)
    return right;
  if (right == RegionVariance::Unused)
    return left;
  return RegionVariance::Invariant;
}

namespace {
std::string regionStorageName(const SymbolRecord &symbol) {
  if (symbol.generated || symbol.expansion || symbol.nameSpan.source.empty())
    return {};
  const auto &name =
      symbol.qualifiedName.empty() ? symbol.name : symbol.qualifiedName;
  if (name.empty())
    return {};
  // Length framing prevents path/name delimiters from identifying two roots.
  return std::to_string(symbol.nameSpan.source.size()) + ":" +
         symbol.nameSpan.source + std::to_string(name.size()) + ":" + name +
         ":" + std::to_string(symbol.nameSpan.start);
}
} // namespace

std::optional<RegionStorageDeclaration>
SemanticVisitor::Impl::storageDeclaration(SymbolId id) const {
  const auto *symbol = model().database().findSymbol(id);
  if (!symbol)
    return std::nullopt;
  const bool planned =
      std::ranges::any_of(model().programInitializationPlan().steps,
                          [&](const auto &step) { return step.symbol == id; });
  if (symbol->kind != SymbolKind::GlobalVariable &&
      symbol->kind != SymbolKind::Enumerator && !symbol->staticMember &&
      !symbol->threadLocal && !planned)
    return std::nullopt;
  const auto *foreign = model().findForeignStorage(id);
  const auto identity = foreign ? "foreign:" + foreign->externalSymbol
                                : regionStorageName(*symbol);
  return RegionStorageDeclaration{identity, symbol->mutableBinding,
                                  symbol->threadLocal, foreign != nullptr};
}
std::optional<std::string>
SemanticVisitor::Impl::storageMemberIdentity(SymbolId id) const {
  const auto *symbol = model().database().findSymbol(id);
  if (!symbol || symbol->kind != SymbolKind::Field || symbol->staticMember)
    return std::nullopt;
  auto identity = regionStorageName(*symbol);
  return identity.empty() ? std::nullopt
                          : std::optional<std::string>(std::move(identity));
}

namespace {

// Provisional numbers while a group of recursive classes and enums is built:
// the slots the group shares, and the regions only one of them has.
constexpr SchemeRegion sharedRegion = 0x40000000u;
constexpr SchemeRegion privateRegion = 0x80000000u;
// Stands for every shared slot, whose number is known only at the end.
constexpr SchemeRegion allSharedRegions = 0xffffffffu;
// A declaration that nests this many slots is refused, not shortened.
constexpr std::size_t maximumRegions = 4096;

struct Incomplete {
  std::string reason;
};

[[nodiscard]] bool isParameter(const SemanticType &type) {
  return (type.kind == SemanticType::TypeParameter &&
          !type.isAssociatedTypeProjection()) ||
         (type.kind == SemanticType::TypePack && !type.concretePack);
}

[[nodiscard]] bool isPack(const RegionType &type) {
  return type.erased.kind == SemanticType::TypePack && type.erased.concretePack;
}

[[nodiscard]] RegionType packOf(GenericParameterId id,
                                std::vector<RegionType> elements) {
  RegionType pack;
  std::vector<SemanticType> erased;
  erased.reserve(elements.size());
  for (const RegionType &element : elements)
    erased.push_back(element.erased);
  pack.erased = SemanticType::concreteTypePack(id, std::move(erased));
  pack.arguments = std::move(elements);
  return pack;
}

// Gives `type` the recorded erased type, which knows the reference access of
// a parameter. False when the two describe different types.
[[nodiscard]] bool adoptErased(RegionType &type, const SemanticType &expected) {
  const SemanticType &own = type.erased;
  if (isParameter(own) && isParameter(expected)) {
    if (own.genericParameterId != expected.genericParameterId)
      return false;
    type.erased = expected;
    return true;
  }
  if (own.kind != expected.kind || own.classId != expected.classId ||
      own.enumId != expected.enumId || own.lambdaId != expected.lambdaId ||
      own.functionId != expected.functionId ||
      own.projectionConcept != expected.projectionConcept ||
      own.projectionMember != expected.projectionMember ||
      own.concretePack != expected.concretePack)
    return false;
  // A definition written for exact arguments is also named without them.
  if (own.kind == SemanticType::Class && expected.arguments.empty())
    type.arguments.clear();
  if (type.arguments.size() != expected.arguments.size())
    return false;
  for (std::size_t index = 0; index < type.arguments.size(); ++index)
    if (!adoptErased(type.arguments[index], expected.arguments[index]))
      return false;
  type.erased = expected;
  return true;
}

// Every region a type names, including those its signatures bind and relate.
void visitRegions(RegionType &type,
                  const std::function<void(SchemeRegion &)> &visit) {
  for (SchemeRegion &region : type.regions)
    visit(region);
  for (SchemeRegion &region : contentsOf(type.binder).regions)
    visit(region);
  for (SchemeOutlives &bound : contentsOf(type.binder).bounds) {
    if (auto *region = std::get_if<SchemeRegion>(&bound.longer))
      visit(*region);
    visit(bound.shorter);
  }
  for (RegionType &argument : type.arguments)
    visitRegions(argument, visit);
}

void collectRegions(const RegionType &type,
                    std::unordered_set<SchemeRegion> &regions) {
  RegionType copy = type;
  visitRegions(copy, [&](SchemeRegion &region) { regions.insert(region); });
}

[[nodiscard]] bool isSignature(const SemanticType &type) {
  return type.kind == SemanticType::FunctionSignature ||
         type.kind == SemanticType::NativeFunction ||
         type.kind == SemanticType::FunctionItem ||
         type.kind == SemanticType::Lambda;
}

[[nodiscard]] RegionVariance flip(RegionVariance variance) {
  switch (variance) {
  case RegionVariance::Covariant:
    return RegionVariance::Contravariant;
  case RegionVariance::Contravariant:
    return RegionVariance::Covariant;
  case RegionVariance::Unused:
  case RegionVariance::Invariant:
    return variance;
  }
  return RegionVariance::Invariant;
}

// The variance of a position of variance `inner` inside one of `outer`.
[[nodiscard]] RegionVariance compose(RegionVariance outer,
                                     RegionVariance inner) {
  if (outer == RegionVariance::Unused || inner == RegionVariance::Unused)
    return RegionVariance::Unused;
  if (outer == RegionVariance::Invariant || inner == RegionVariance::Invariant)
    return RegionVariance::Invariant;
  return outer == RegionVariance::Covariant ? inner : flip(inner);
}

// What a compiler-owned type does with its type argument. Its storage is not
// written as a field, so nothing else states it.
struct CapabilityUse {
  RegionVariance variance = RegionVariance::Unused;
  bool held = false;
  // The end of the value destroys one of the argument's (LC-8), which no
  // member and no written destructor shows.
  bool destroyed = false;
};

[[nodiscard]] CapabilityUse capabilityUse(CompilerCapabilityTypeKind kind) {
  switch (kind) {
  case CompilerCapabilityTypeKind::None:
  case CompilerCapabilityTypeKind::TextView:
  case CompilerCapabilityTypeKind::CString:
  case CompilerCapabilityTypeKind::ErasedObject:
  case CompilerCapabilityTypeKind::NativeCScalar:
    return {};
  // One owner reaches the value, as through a field.
  case CompilerCapabilityTypeKind::UniqueOwner:
  // LC-4: a task has the variance of its result.
  case CompilerCapabilityTypeKind::AsyncTask:
    return {RegionVariance::Covariant, true, true};
  // A signature describes a call; the pointer keeps no argument or result.
  case CompilerCapabilityTypeKind::FunctionPointer:
    return {RegionVariance::Covariant, false};
  // Shared, or untyped storage without a declared variance (LC-4).
  case CompilerCapabilityTypeKind::OptionalStorage:
  case CompilerCapabilityTypeKind::PolymorphicStorage:
  case CompilerCapabilityTypeKind::ThreadHandle:
  case CompilerCapabilityTypeKind::MutexStorage:
  case CompilerCapabilityTypeKind::SharedOwner:
    return {RegionVariance::Invariant, true, true};
  // Scalars, names of a value that another object owns, and storage whose
  // owner has to destroy what it put there.
  case CompilerCapabilityTypeKind::AtomicStorage:
  case CompilerCapabilityTypeKind::MutexLockToken:
  case CompilerCapabilityTypeKind::UninitializedStorage:
  case CompilerCapabilityTypeKind::AsyncWaker:
  case CompilerCapabilityTypeKind::AsyncTaskGroup:
    break;
  }
  return {RegionVariance::Invariant, true};
}

} // namespace

namespace {

using RegionPairs = std::vector<std::pair<SchemeRegion, SchemeRegion>>;

// `bound` maps what the enclosing signatures of `left` bind to what those of
// `right` do.
[[nodiscard]] bool
pairSlots(const RegionType &left, const RegionType &right,
          std::unordered_map<SchemeRegion, SchemeRegion> bound,
          RegionPairs &differing) {
  const auto &[leftBinds, leftBounds] = contentsOf(left.binder);
  const auto &[rightBinds, rightBounds] = contentsOf(right.binder);
  if (left.erased.kind != right.erased.kind ||
      left.erased.classId != right.erased.classId ||
      left.regions.size() != right.regions.size() ||
      left.arguments.size() != right.arguments.size() ||
      leftBinds.size() != rightBinds.size() ||
      leftBounds.size() != rightBounds.size())
    return false;
  for (std::size_t index = 0; index < leftBinds.size(); ++index)
    bound.insert_or_assign(leftBinds[index], rightBinds[index]);
  const auto pair = [&](SchemeRegion from, SchemeRegion to) {
    if (const auto found = bound.find(from); found != bound.end())
      return found->second == to;
    const std::pair slots{from, to};
    if (from != to && std::ranges::find(differing, slots) == differing.end())
      differing.push_back(slots);
    return true;
  };
  for (std::size_t index = 0; index < left.regions.size(); ++index)
    if (!pair(left.regions[index], right.regions[index]))
      return false;
  for (std::size_t index = 0; index < leftBounds.size(); ++index) {
    const auto *from = std::get_if<SchemeRegion>(&leftBounds[index].longer);
    const auto *to = std::get_if<SchemeRegion>(&rightBounds[index].longer);
    if ((from == nullptr) != (to == nullptr) ||
        (from == nullptr &&
         leftBounds[index].longer != rightBounds[index].longer) ||
        (from != nullptr && !pair(*from, *to)) ||
        !pair(leftBounds[index].shorter, rightBounds[index].shorter))
      return false;
  }
  for (std::size_t index = 0; index < left.arguments.size(); ++index)
    if (!pairSlots(left.arguments[index], right.arguments[index], bound,
                   differing))
      return false;
  return true;
}

// The first supplier of a type parameter decides; the others have to agree.
[[nodiscard]] bool bindParameter(GenericParameterId id, RegionType actual,
                                 RegionSubstitution &substitution,
                                 RegionBindingRemainder &remainder) {
  const auto known = substitution.types.find(id);
  if (known != substitution.types.end())
    return pairRegions(known->second, actual, remainder.differing);
  substitution.types.emplace(id, std::move(actual));
  return true;
}

} // namespace

bool pairRegions(const RegionType &left, const RegionType &right,
                 RegionPairs &differing) {
  return pairSlots(left, right, {}, differing);
}

RegionType instantiateSignature(
    const RegionType &signature,
    const std::function<SchemeRegion(SchemeRegion bound)> &fresh,
    std::vector<SchemeOutlives> &required) {
  std::unordered_map<SchemeRegion, SchemeRegion> regions;
  for (const SchemeRegion region : contentsOf(signature.binder).regions)
    regions.emplace(region, fresh(region));
  RegionType result = signature;
  visitRegions(result, [&](SchemeRegion &region) {
    if (const auto found = regions.find(region); found != regions.end())
      region = found->second;
  });
  const auto &bounds = contentsOf(result.binder).bounds;
  required.insert(required.end(), bounds.begin(), bounds.end());
  result.binder = {};
  return result;
}

bool bindRegionType(const RegionType &open, const RegionType &actual,
                    RegionSubstitution &substitution,
                    RegionBindingRemainder &remainder) {
  if (isParameter(open.erased))
    return bindParameter(open.erased.genericParameterId, actual, substitution,
                         remainder);
  if (open.erased.kind != actual.erased.kind ||
      open.erased.classId != actual.erased.classId ||
      open.regions.size() != actual.regions.size())
    return false;
  for (std::size_t index = 0; index < open.regions.size(); ++index) {
    SchemeRegion kept = staticSchemeRegion;
    if (open.regions[index] != staticSchemeRegion)
      kept = substitution.regions
                 .emplace(open.regions[index], actual.regions[index])
                 .first->second;
    const std::pair pair{kept, actual.regions[index]};
    if (pair.first != pair.second &&
        std::ranges::find(remainder.differing, pair) ==
            remainder.differing.end())
      remainder.differing.push_back(pair);
  }
  if (open.binder.empty()) {
    const auto &bounds = contentsOf(actual.binder).bounds;
    remainder.bounds.insert(remainder.bounds.end(), bounds.begin(),
                            bounds.end());
  }
  const auto bindValue = [&](const CompileTimeValue &from,
                             const CompileTimeValue &to) {
    if (from.kind == CompileTimeValue::Parameter)
      substitution.values.emplace(from.parameterId, to);
  };
  for (std::size_t index = 0; index < open.erased.valueArguments.size() &&
                              index < actual.erased.valueArguments.size();
       ++index)
    bindValue(open.erased.valueArguments[index],
              actual.erased.valueArguments[index]);
  if (open.erased.arrayLengthParameterId != 0)
    bindValue(
        CompileTimeValue::parameter(open.erased.arrayLengthParameterId),
        actual.erased.arrayLengthParameterId != 0
            ? CompileTimeValue::parameter(actual.erased.arrayLengthParameterId)
            : CompileTimeValue::uint64(actual.erased.arrayLength));
  // A definition written for exact arguments is also named without them; its
  // own regions say what they named.
  if (open.erased.kind == SemanticType::Class && actual.arguments.empty() &&
      substitution.types.empty() && !open.arguments.empty() &&
      !open.arguments.back().packExpansion)
    return true;
  // A closure's type lists its result, its parameters and its captures. A pack
  // of parameters ends before the captures.
  const bool closure = open.erased.kind == SemanticType::Lambda;
  if (closure &&
      (open.erased.lambdaId != actual.erased.lambdaId ||
       open.erased.lambdaCaptureCount != actual.erased.lambdaCaptureCount ||
       actual.arguments.size() != actual.erased.arguments.size()))
    return false;
  std::size_t next = 0;
  for (std::size_t index = 0; index < open.arguments.size(); ++index) {
    const RegionType &argument = open.arguments[index];
    if (!argument.packExpansion) {
      if (next >= actual.arguments.size() ||
          !bindRegionType(argument, actual.arguments[next++], substitution,
                          remainder))
        return false;
      continue;
    }
    // A pack takes all that the arguments after it leave.
    const auto after = std::span(open.arguments).subspan(index + 1);
    if (!isParameter(argument.erased) ||
        next + after.size() > actual.arguments.size() ||
        (closure ? after.size() < open.erased.lambdaCaptureCount
                 : !after.empty()) ||
        std::ranges::any_of(after, &RegionType::packExpansion))
      return false;
    const auto taken =
        std::span(actual.arguments)
            .subspan(next, actual.arguments.size() - after.size() - next);
    next += taken.size();
    if (taken.size() == 1 && taken.front().packExpansion) {
      // A symbolic pack stands for itself. It has no lifetime of its own.
      if (!taken.front().regions.empty() ||
          !bindRegionType(argument, taken.front(), substitution, remainder))
        return false;
      continue;
    }
    // A substituted closure holds the elements of its pack as one argument.
    const bool grouped = taken.size() == 1 && isPack(taken.front());
    const auto lanes = grouped ? std::span(taken.front().arguments) : taken;
    if (grouped && (!taken.front().regions.empty() ||
                    std::ranges::any_of(lanes, [](const RegionType &lane) {
                      return lane.packExpansion || isPack(lane);
                    })))
      return false;
    if (!bindParameter(argument.erased.genericParameterId,
                       packOf(argument.erased.genericParameterId,
                              {lanes.begin(), lanes.end()}),
                       substitution, remainder))
      return false;
  }
  return next == actual.arguments.size();
}

class SemanticVisitor::Impl::RegionSchemes {
public:
  explicit RegionSchemes(Impl &impl) : impl(impl) {}

  const RegionScheme &scheme(const SchemeOwner &owner);
  std::vector<SchemeOwner> owners(SourceUnitId unit);
  RegionTypes substitute(const std::vector<RegionType> &types,
                         const RegionSubstitution &substitution,
                         const std::unordered_set<SchemeRegion> &repeated,
                         const RegionSource &fresh);
  RegionTypes freshType(const SemanticType &type, const RegionSource &fresh,
                        bool openResults = false);
  const RegionScheme &lambdaScheme(const SemanticType &type);
  std::vector<SchemeOwner> intrinsics(IntrinsicKind kind);
  WrittenLocal writtenLocalType(const SchemeOwner &body,
                                const VariableDecl &local,
                                const RegionSource &fresh);
  WrittenRegions writtenRegions(const SchemeOwner &body, const Expr &expression,
                                const RegionSource &fresh);
  WrittenLocal writtenType(const SchemeOwner &body, const TypeRef &type,
                           const RegionSource &fresh);

private:
  using Kind = SchemeOwner::Kind;
  using Key = std::pair<Kind, std::size_t>;

  // How one written type is read: what its lifetime names mean and where a
  // slot without a name gets its region.
  struct Frame {
    std::unordered_map<std::string, SchemeRegion> names;
    // Those of the enclosing class, which its member aliases mean even where a
    // member declares the same name again.
    std::unordered_map<std::string, SchemeRegion> ownerNames;
    RegionSource elide;
    std::function<SchemeRegion(SchemeRegionInfo)> add;
    // The slot of a type computed from other types, given those; `elide` when
    // empty.
    std::function<SchemeRegion(const std::vector<RegionType> &)> computed;
    std::vector<SchemeOutlives> *declared = nullptr;
    // A class argument pattern introduces the lifetimes it names.
    bool pattern = false;
    // The object whose method this is the result of: its class's name without
    // lifetimes means this object's, as `Self` does in Rust. The name of a base
    // class means the lifetimes that this object's base has, so that an
    // override can repeat the text it overrides.
    const RegionType *self = nullptr;
    // Inside the parameters of a callable type. Their lifetimes belong to each
    // call; the object that stores the callable holds none of them.
    bool perCall = false;
    // No signature says what a callable's result has that no parameter lends:
    // the type of an instance lost it, and that of a local is worked out from
    // its use. In a signature it is `static`.
    bool openResults = false;
  };

  // A class or enum being built with the others it is mutually recursive with.
  struct Nominal {
    RegionScheme *scheme = nullptr;
    std::size_t part = 0;
    std::size_t declared = 0;
    std::vector<SchemeRegionInfo> extra;
    Frame frame;
  };
  // Members that hold each other share their unwritten slots. One that others
  // name only in a callable's parameters is a part of its own, and is named
  // there with the slots of its part like any finished type. So the parts are
  // counted first, those that others hold before their holders.
  struct Group {
    std::map<Key, Nominal> members;
    // The slots of each part: those found so far, and all of them.
    std::vector<std::size_t> found;
    std::vector<std::size_t> slots;
    std::size_t describing = 0;
    bool counting = false;
  };

  // The declarations that types name: in the parameters of callable types, and
  // anywhere else.
  struct Mentions {
    std::set<Key> held;
    std::set<Key> perCall;
  };

  struct Substituting {
    const RegionSubstitution &regions;
    GenericSubstitution erased;
    const std::unordered_set<SchemeRegion> &repeated;
    const RegionSource &fresh;
  };

  // The arguments a definition was written for, when it has no parameters. Its
  // type can appear without them, so the regions they name are also the
  // class's own, after its slots.
  struct ExactPattern {
    std::vector<RegionType> types;
    std::vector<SchemeRegion> regions;
  };

  // The declaration context a type is resolved in, independent of whatever
  // the analysis was doing when the scheme was asked for.
  class Scope {
  public:
    Scope(Impl &impl, SourceUnitId unit, std::vector<std::string> scope,
          ClassId owner,
          const std::vector<const std::vector<GenericParameterInfo> *>
              &parameters)
        : impl(impl), types(std::exchange(impl.typeParameterScopes, {})),
          values(std::exchange(impl.valueParameterScopes, {})),
          packs(std::exchange(impl.typePackScopes, {})),
          requirements(std::exchange(impl.requirementScopes, {})),
          instanceTypes(std::exchange(impl.instanceTypeSubstitution, {})),
          instanceValues(std::exchange(impl.instanceValueSubstitution, {})),
          scope(std::exchange(impl.currentNamespace, std::move(scope))),
          unit(std::exchange(impl.currentSourceUnit, unit)),
          owner(std::exchange(impl.currentClass,
                              owner == 0 ? std::nullopt
                                         : std::optional<ClassId>(owner))),
          demands(impl.semanticModel.setFunctionDemandSink(nullptr)) {
      if (owner != 0)
        impl.beginTypeParameterScope(impl.classInfo(owner).genericParameters);
      for (const auto *list : parameters)
        impl.beginTypeParameterScope(*list);
    }
    ~Scope() {
      impl.typeParameterScopes = std::move(types);
      impl.valueParameterScopes = std::move(values);
      impl.typePackScopes = std::move(packs);
      impl.requirementScopes = std::move(requirements);
      impl.instanceTypeSubstitution = std::move(instanceTypes);
      impl.instanceValueSubstitution = std::move(instanceValues);
      impl.currentNamespace = std::move(scope);
      impl.currentSourceUnit = unit;
      impl.currentClass = owner;
      impl.semanticModel.setFunctionDemandSink(demands);
    }
    Scope(const Scope &) = delete;
    Scope &operator=(const Scope &) = delete;

  private:
    Impl &impl;
    decltype(RequestSessionState::typeParameterScopes) types;
    decltype(RequestSessionState::valueParameterScopes) values;
    decltype(RequestSessionState::typePackScopes) packs;
    decltype(RequestSessionState::requirementScopes) requirements;
    TypeSubstitution instanceTypes;
    ValueSubstitution instanceValues;
    std::vector<std::string> scope;
    SourceUnitId unit;
    std::optional<ClassId> owner;
    std::unordered_set<FunctionId> *demands;
  };

  const ProgramInitializationStep &initialization(SymbolId variable) const;
  static std::vector<std::string> namespaceOf(const SymbolRecord &variable);

  // What a body writes. `read` gets the frame its types are read in.
  void inBody(const SchemeOwner &body, const RegionSource &fresh,
              std::vector<SchemeOutlives> &bounds,
              const std::function<void(Frame &)> &read);
  static const bool &namesBound(Frame &frame);
  static bool writesNothing(const std::vector<const RegionType *> &types,
                            const std::vector<SchemeRegion> &lifetimes,
                            const std::unordered_set<SchemeRegion> &fresh);

  // Written types.
  RegionType describe(const TypeRef &type, Frame &frame);
  RegionType describeBase(const TypeRef &type, Frame &frame);
  static bool namesLifetimes(const TypeRef &type);
  std::optional<RegionType> partOf(const RegionType &object,
                                   const SemanticType &erased);
  RegionType describeSignature(const TypeRef &type, Frame &frame);
  void startAtEachCall(RegionType &signature, std::size_t parameterRegions,
                       std::optional<SchemeRegion> supplied, Frame &frame);
  RegionType describeNominal(Kind kind, std::size_t id, const TypeRef &type,
                             Frame &frame);
  RegionType describeAlias(const ResolvedTypeAlias &alias, const TypeRef &type,
                           Frame &frame);
  RegionType describeBlockType(const RegisteredConformance &conformance,
                               std::size_t member,
                               std::vector<RegionType> arguments, Frame &frame);
  RegionType described(const TypeRef &type, const SemanticType &expected,
                       Frame &frame, const std::string &what);
  template <typename Build>
  RegionType withLifetimes(const std::vector<TypeRef> &lifetimes, Frame &frame,
                           const Build &build);
  SchemeRegion named(const std::string &name, Frame &frame);
  SchemeRegion named(const TypeRef &argument, Frame &frame);

  // Types without a written form.
  // Only identities supplied by the enclosing object override elision.
  // A bare type parameter, including each pack element, is reconstructed
  // in the frame of its occurrence (e.g. a callable input or result).
  struct PatternSlots {
    using Map = std::map<SchemeRegion, SchemeRegion>;
    struct Layer {
      const RegionType *part;
      const Map *slots;
    };
    std::vector<Layer> layers;

    PatternSlots child(std::size_t index, const SemanticType &actual) const {
      PatternSlots result;
      for (auto [part, slots] : layers) {
        const auto &args = part->arguments;
        if (args.empty() ||
            (index >= args.size() && !args.back().packExpansion))
          throw Incomplete{"a specialization has extra arguments"};
        const auto &arg = args[std::min(index, args.size() - 1)];
        if (arg.packExpansion && &arg != &args.back())
          throw Incomplete{"an interior pack in a specialization"};
        if (isParameter(arg.erased))
          continue;
        if (arg.erased.kind != actual.kind ||
            arg.erased.classId != actual.classId ||
            arg.erased.enumId != actual.enumId)
          throw Incomplete{"a specialization changed the head of a type"};
        result.layers.push_back({&arg, slots});
      }
      return result;
    }

    SchemeRegion region(const RegionSource &elide,
                        std::size_t index = 0) const {
      std::optional<SchemeRegion> supplied;
      for (auto [part, slots] : layers) {
        if (index >= part->regions.size())
          continue;
        const auto slot = part->regions[index];
        const auto found = slots->find(slot);
        if (slot != staticSchemeRegion && found == slots->end())
          continue;
        const auto value = slot == staticSchemeRegion ? slot : found->second;
        if (supplied && *supplied != value)
          throw Incomplete{"nested specialization lifetime disagreement"};
        supplied = value;
      }
      return supplied ? *supplied : elide();
    }
  };
  RegionType skeleton(const SemanticType &type, Frame &frame,
                      PatternSlots pattern = {});
  RegionType callableSkeleton(const SemanticType &type, Frame &frame);
  void bindErased(const RegionType &open, const SemanticType &actual,
                  RegionSubstitution &substitution, Frame &frame);
  RegionType describedOrErased(const TypeRef &type,
                               const SemanticType &expected, Frame &frame,
                               const std::string &what);
  SchemeRegion signatureResultRegion(const std::vector<RegionType> &parameters,
                                     RegionType &signature, Frame &frame);
  bool isComputed(ClassId id) const;
  SchemeRegion computedRegion(const std::vector<RegionType> &arguments,
                              Frame &frame);
  RegionType reduceComputed(const RegionType &computed, SemanticType erased,
                            const RegionSource &fresh);
  std::vector<SchemeRegion> ownRegions(Kind kind, std::size_t id,
                                       const std::vector<TypeRef> &lifetimes,
                                       const std::vector<RegionType> *arguments,
                                       Frame &frame);
  void appendPatternRegions(ClassId id,
                            const std::vector<RegionType> *arguments,
                            Frame &frame, std::vector<SchemeRegion> &regions);
  void selectSpecialization(RegionType &type);

  // Substitution.
  RegionType apply(const RegionType &type, const Substituting &substitution);
  void applyTo(const RegionType &type, const Substituting &substitution,
               std::vector<RegionType> &result);
  RegionType apply(const RegionType &type,
                   const RegionSubstitution &substitution);
  GenericSubstitution erase(const RegionSubstitution &substitution);
  RegionType reduceProjection(const SemanticType &projection,
                              std::vector<RegionType> arguments);

  // Elision.
  struct Suppliers {
    std::vector<SchemeRegion> regions;
    std::vector<GenericParameterId> parameters;
    bool repeated = false;
  };
  void freeTerms(const RegionType &type, Suppliers &terms,
                 bool pointees = false) const;
  Suppliers resultSuppliers(const std::vector<const RegionType *> &inputs);
  bool isErasedReference(const RegionType &type) const;
  bool isBound(SchemeRegion region) const;

  // Bounds.
  void impliedBounds(const RegionType &type,
                     std::vector<SchemeOutlives> &bounds);
  void writtenBounds(const std::optional<RequiresClause> &clause,
                     const Frame &frame, std::vector<SchemeOutlives> &bounds);
  static void addBound(std::vector<SchemeOutlives> &bounds,
                       SchemeOutlives::Term longer, SchemeRegion shorter);

  // Declarations.
  void buildFunction(const FunctionInfo &function, RegionScheme &scheme);
  void buildConstructor(ConstructorId id, RegionScheme &scheme);
  void buildDestructor(ClassId id, RegionScheme &scheme);
  void buildLambda(const LambdaInfo &lambda, RegionScheme &scheme);
  bool dependsOnInstance(const LambdaInfo &lambda) const;
  void buildVariable(SymbolId id, RegionScheme &scheme);
  void buildNominals(Key root);
  void openNominal(Key key, Nominal &nominal, Group &group);
  std::vector<GenericParameter> lifetimesOf(Key key) const;
  void divide(Group &group) const;
  void describeMembers(Key key, Nominal &nominal);
  RegionType openType(Key key, Nominal &nominal, Frame &frame);
  std::set<Key> component(Key root);
  void mentioned(const SemanticType &type, Mentions &mentions,
                 bool perCall = false) const;
  Mentions memberTypes(Key key) const;
  [[nodiscard]] bool ownsPointees(const RegionScheme &scheme) const;
  [[nodiscard]] bool storesNothing(ClassId id) const;
  [[nodiscard]] static bool describesType(CompilerTypeKind kind);
  void solveVariance(const std::vector<RegionScheme *> &schemes);
  void visitVariance(const RegionType &type, RegionVariance variance, bool held,
                     RegionScheme &scheme, bool &changed,
                     bool signature = false);
  Frame ownerFrame(RegionScheme &scheme, ClassId owner);
  void addLifetimes(const std::vector<GenericParameter> &parameters,
                    Frame &frame);
  void describeParameters(const std::vector<Parameter> &written,
                          const std::vector<SemanticType> &types,
                          RegionScheme &scheme, Frame &frame);
  const std::vector<GenericParameterInfo> &parametersOf(Key key) const;
  std::string nameOf(Key key) const;
  std::string spelled(const SemanticType &type) const {
    return SemanticTypePrinter(impl.semanticModel).print(type);
  }

  Impl &impl;
  std::map<Key, std::unique_ptr<RegionScheme>> schemes;
  std::optional<std::multimap<IntrinsicKind, FunctionId>> intrinsicFunctions;
  std::vector<std::pair<SemanticType, std::unique_ptr<RegionScheme>>>
      instanceLambdas;
  std::map<ClassId, ExactPattern> exactPatterns;
  std::vector<Group *> building;
  // The schemes whose variances are not final yet.
  std::vector<RegionScheme *> solving;
  // The regions of the scheme being built, for isBound.
  const std::vector<SchemeRegionInfo> *current = nullptr;
  std::unordered_map<ConstructorId, const ConstructorInfo *> constructors;
};

// ---- Written types --------------------------------------------------------

namespace {

bool isText(const SemanticType &type) {
  return type.kind == SemanticType::StringView ||
         type.kind == SemanticType::CString;
}

bool refersToNumber(const SemanticType &type) {
  if (type.kind != SemanticType::Reference || type.arguments.size() != 1)
    return false;
  switch (type.arguments.front().kind) {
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
    return true;
  default:
    return false;
  }
}

// Whether `type` names a lifetime that no signature in it binds.
bool namesLifetime(const TypeRef &type, std::set<std::string> bound) {
  if (type.lifetimeBinder)
    for (const auto &parameter : type.lifetimeBinder->parameters)
      bound.insert(parameter.name.lexeme);
  const auto outside = [&](const std::string &name) {
    return name != "_" && !bound.contains(name);
  };
  return (type.referenceLifetime &&
          outside(type.referenceLifetime->name.lexeme)) ||
         std::ranges::any_of(type.lifetimeArguments,
                             [&](const TypeRef &lifetime) {
                               return outside(lifetime.name.last().lexeme);
                             }) ||
         std::ranges::any_of(type.arguments, [&](const TypeRef &argument) {
           return namesLifetime(argument, bound);
         });
}

} // namespace

auto SemanticVisitor::Impl::RegionSchemes::named(const std::string &name,
                                                 Frame &frame) -> SchemeRegion {
  if (name == "_")
    return frame.elide();
  if (name == "static")
    return staticSchemeRegion;
  if (const auto found = frame.names.find(name); found != frame.names.end())
    return found->second;
  if (frame.pattern) {
    const SchemeRegion region =
        frame.add({.kind = SchemeRegionKind::Declared, .name = name});
    frame.names.emplace(name, region);
    return region;
  }
  throw Incomplete{"lifetime '" + name + "' is not declared here"};
}

auto SemanticVisitor::Impl::RegionSchemes::named(const TypeRef &argument,
                                                 Frame &frame) -> SchemeRegion {
  if (argument.name.segments.size() != 1)
    throw Incomplete{"a lifetime argument is not a name"};
  return named(argument.name.last().lexeme, frame);
}

// Whether a class's name comes with any written lifetime, `_` included.
bool SemanticVisitor::Impl::RegionSchemes::namesLifetimes(const TypeRef &type) {
  return !type.lifetimeArguments.empty() ||
         std::any_of(type.arguments.begin(), type.arguments.end(),
                     [](const TypeRef &argument) {
                       return argument.referenceLifetime.has_value() ||
                              namesLifetimes(argument);
                     });
}

// An object, or its direct or indirect base, that has this type. No class has
// two bases of one type (GTI-S2040).
auto SemanticVisitor::Impl::RegionSchemes::partOf(const RegionType &object,
                                                  const SemanticType &erased)
    -> std::optional<RegionType> {
  if (object.erased == erased)
    return object;
  const RegionScheme &open = scheme({Kind::Class, object.erased.classId});
  if (open.incomplete)
    throw Incomplete{*open.incomplete};
  std::optional<RegionSubstitution> own;
  for (const SchemeMember &member : open.members) {
    if (member.kind != SchemeMember::Kind::Base)
      continue;
    if (!own) {
      RegionBindingRemainder remainder;
      if (!bindRegionType(*open.receiver, object, own.emplace(), remainder) ||
          !remainder.differing.empty())
        throw Incomplete{"a base's lifetimes were read differently"};
    }
    if (auto part = partOf(apply(member.type, *own), erased))
      return part;
  }
  return std::nullopt;
}

// Lifetime arguments on a type that declares no parameters for them, such as
// `T<a>` or `optional<T, a>`: they name the type's unwritten slots, and what
// its type parameters hold outlives them.
template <typename Build>
auto SemanticVisitor::Impl::RegionSchemes::withLifetimes(
    const std::vector<TypeRef> &lifetimes, Frame &frame, const Build &build)
    -> RegionType {
  if (lifetimes.empty())
    return build(frame);
  std::vector<SchemeRegion> regions;
  for (const TypeRef &lifetime : lifetimes)
    regions.push_back(named(lifetime, frame));
  Frame inner = frame;
  inner.computed = {};
  inner.self = nullptr;
  std::size_t used = 0;
  inner.elide = [&regions, &used] {
    if (regions.size() == 1)
      return regions.front();
    if (used == regions.size())
      throw Incomplete{"fewer lifetime arguments than unwritten lifetimes"};
    return regions[used++];
  };
  RegionType type = build(inner);
  Suppliers terms;
  freeTerms(type, terms);
  // While a group's slots are counted, a callable's parameters lack them.
  const bool counting =
      frame.perCall && !building.empty() && building.back()->counting;
  if (regions.size() > 1 && !counting &&
      (used != regions.size() || !terms.parameters.empty()))
    throw Incomplete{"lifetime arguments do not match the type's lifetimes"};
  for (const GenericParameterId parameter : terms.parameters)
    addBound(*frame.declared, parameter, regions.front());
  // A pattern's names are bound in the inner frame.
  frame.names = std::move(inner.names);
  return type;
}

auto SemanticVisitor::Impl::RegionSchemes::describe(const TypeRef &type,
                                                    Frame &frame)
    -> RegionType {
  // A macro's body is read where the macro is declared, and the lifetimes that
  // the code around its use names are not there.
  if (!type.name.segments.empty())
    if (const auto *expansion = impl.macroContext(type.name.segments.front());
        expansion && (expansion->sourceUnit != impl.currentSourceUnit ||
                      expansion->namespaceScope != impl.currentNamespace ||
                      (expansion->definition && !frame.names.empty()))) {
      const Scope scope(impl, expansion->sourceUnit, expansion->namespaceScope,
                        expansion->ownerClass.value_or(0), {});
      Frame inner = frame;
      if (expansion->definition)
        inner.names.clear();
      return describe(type, inner);
    }
  std::optional<SchemeRegion> region;
  if (type.reference)
    region = type.referenceLifetime
                 ? named(type.referenceLifetime->name.lexeme, frame)
                 : frame.elide();
  RegionType result = describeBase(type, frame);
  const auto wrap = [&](SemanticType erased) {
    RegionType outer;
    outer.erased = std::move(erased);
    outer.arguments.push_back(std::move(result));
    result = std::move(outer);
  };
  for (const auto &pointer : type.pointers)
    wrap(SemanticType::rawPointerTo(result.erased, pointer.pointeeConst
                                                       ? AccessMode::ReadOnly
                                                       : AccessMode::Mutable));
  for (auto extent = type.arrayExtents.rbegin();
       extent != type.arrayExtents.rend(); ++extent) {
    // A named length is resolved once, where the type is declared.
    const CompileTimeValue *recorded =
        *extent ? impl.semanticModel.findArrayExtent(**extent) : nullptr;
    const std::optional<CompileTimeValue> length =
        recorded != nullptr ? std::optional(*recorded)
                            : impl.resolvedArrayExtent(*extent);
    if (!length || length->kind == CompileTimeValue::Unknown)
      throw Incomplete{"an array length is unknown"};
    wrap(SemanticType::arrayOf(result.erased, *length));
  }
  if (region) {
    wrap(SemanticType::referenceTo(result.erased, type.referenceMutability
                                                      ? AccessMode::Mutable
                                                      : AccessMode::ReadOnly));
    result.regions.push_back(*region);
  }
  if (type.packExpansion)
    result.packExpansion = true;
  return result;
}

auto SemanticVisitor::Impl::RegionSchemes::describeSignature(
    const TypeRef &type, Frame &frame) -> RegionType {
  RegionType result;
  Frame inner = frame;
  inner.computed = {};
  const auto bind = [&](std::string name) {
    const SchemeRegion region =
        frame.add({.kind = SchemeRegionKind::Bound, .name = std::move(name)});
    contentsOf(result.binder).regions.push_back(region);
    return region;
  };
  if (type.lifetimeBinder)
    for (const auto &parameter : type.lifetimeBinder->parameters)
      inner.names[parameter.name.lexeme] = bind(parameter.name.lexeme);
  if (frame.pattern) {
    // The names of a callable pattern belong to the signature it matches.
    inner.pattern = false;
    const std::function<void(const TypeRef &)> declare =
        [&](const TypeRef &part) {
          const auto one = [&](const std::string &name) {
            if (name != "_" && name != "static" && !inner.names.contains(name))
              frame.names[name] = inner.names[name] = bind(name);
          };
          if (part.referenceLifetime)
            one(part.referenceLifetime->name.lexeme);
          for (const TypeRef &lifetime : part.lifetimeArguments)
            one(lifetime.name.last().lexeme);
          for (const TypeRef &argument : part.arguments)
            declare(argument);
        };
    for (const TypeRef &argument : type.arguments)
      declare(argument);
  }
  inner.elide = [&] { return bind(""); };
  inner.perCall = true;
  // Each call supplies them, not the object whose method returns the callable.
  inner.self = nullptr;
  std::vector<RegionType> parameters;
  for (std::size_t index = 0; index + 1 < type.arguments.size(); ++index)
    parameters.push_back(describe(type.arguments[index], inner));
  inner.perCall = frame.perCall;
  inner.self = frame.self;

  std::optional<SchemeRegion> supplied;
  const std::size_t parameterRegions = contentsOf(result.binder).regions.size();
  if (!frame.pattern)
    inner.elide = [&] {
      if (!supplied)
        supplied = signatureResultRegion(parameters, result, frame);
      return *supplied;
    };
  result.arguments.push_back(describe(type.arguments.back(), inner));
  startAtEachCall(result, parameterRegions, supplied, frame);
  for (RegionType &parameter : parameters)
    result.arguments.push_back(std::move(parameter));
  result.erased = impl.baseTypeOf(type, impl.currentNamespace);

  if (!adoptErased(result, SemanticType(result.erased)))
    throw Incomplete{"a callable signature was read differently"};
  return result;
}

// The unwritten lifetime of a task that a callable returns. The task holds what
// the call was given and the callable itself. The signature cannot name the
// callable, so the lifetime is only the call's own here, and the methods that
// make the call say what outlives it.
void SemanticVisitor::Impl::RegionSchemes::startAtEachCall(
    RegionType &signature, std::size_t parameterRegions,
    std::optional<SchemeRegion> supplied, Frame &frame) {
  RegionType &task = signature.arguments.front();
  if (!supplied || task.erased.kind != SemanticType::Class ||
      impl.classInfo(task.erased.classId).compilerCapability !=
          CompilerCapabilityTypeKind::AsyncTask ||
      task.regions.size() != 1 || task.regions.front() != *supplied)
    return;
  auto &binder = contentsOf(signature.binder);
  task.regions.front() = frame.add({.kind = SchemeRegionKind::Bound});
  // The one that stood for several inputs may have no other use.
  std::unordered_set<SchemeRegion> used;
  collectRegions(task, used);
  if (binder.regions.size() > parameterRegions && !used.contains(*supplied)) {
    std::erase(binder.regions, *supplied);
    std::erase_if(binder.bounds, [&](const SchemeOutlives &bound) {
      return bound.shorter == *supplied;
    });
  }
  binder.regions.push_back(task.regions.front());
}

// The unwritten region of a signature's result. Several inputs may supply it;
// each of them then outlives it, call by call.
auto SemanticVisitor::Impl::RegionSchemes::signatureResultRegion(
    const std::vector<RegionType> &parameters, RegionType &signature,
    Frame &frame) -> SchemeRegion {
  std::vector<const RegionType *> inputs;
  for (const RegionType &parameter : parameters)
    inputs.push_back(&parameter);
  // Here the inputs are the signature's own, bound regions.
  const auto *before = std::exchange(current, nullptr);
  const Suppliers suppliers = resultSuppliers(inputs);
  current = before;
  if (suppliers.regions.empty() && suppliers.parameters.empty())
    return frame.openResults ? frame.elide() : staticSchemeRegion;
  if (suppliers.regions.size() == 1 && suppliers.parameters.empty() &&
      !suppliers.repeated && suppliers.regions.front() != allSharedRegions)
    return suppliers.regions.front();
  const SchemeRegion result = frame.add({.kind = SchemeRegionKind::Bound});
  contentsOf(signature.binder).regions.push_back(result);
  for (const SchemeRegion region : suppliers.regions)
    addBound(contentsOf(signature.binder).bounds, region, result);
  for (const GenericParameterId parameter : suppliers.parameters)
    addBound(contentsOf(signature.binder).bounds, parameter, result);
  return result;
}

// Types the compiler replaces once their arguments are known, such as a
// callable's result. Until then one slot stands for all of the result's.
bool SemanticVisitor::Impl::RegionSchemes::isComputed(ClassId id) const {
  switch (impl.classInfo(id).compilerType) {
  case CompilerTypeKind::MetaFieldList:
  case CompilerTypeKind::MetaFieldType:
  case CompilerTypeKind::MetaFieldAttributes:
  case CompilerTypeKind::MetaTypeAttributes:
  case CompilerTypeKind::MetaEnumeratorList:
  case CompilerTypeKind::MetaPayloadList:
  case CompilerTypeKind::MetaPayloadType:
  case CompilerTypeKind::MetaBaseList:
  case CompilerTypeKind::MetaArgumentList:
  case CompilerTypeKind::MetaMethodList:
  case CompilerTypeKind::MetaOperatorList:
  case CompilerTypeKind::MetaLookupMethodList:
  case CompilerTypeKind::MetaLookupOperatorList:
  case CompilerTypeKind::MetaParameterList:
  case CompilerTypeKind::MetaParameterType:
  case CompilerTypeKind::MetaReturnType:
  case CompilerTypeKind::MetaCallableReturnType:
  case CompilerTypeKind::MetaCallableSignature:
  case CompilerTypeKind::MetaConstructorList:
  case CompilerTypeKind::MetaConstructorParameterList:
  case CompilerTypeKind::MetaConstructorParameterType:
  case CompilerTypeKind::MetaListFirst:
  case CompilerTypeKind::MetaListRest:
    return true;
  case CompilerTypeKind::None:
  case CompilerTypeKind::MetaList:
  case CompilerTypeKind::MetaField:
  case CompilerTypeKind::MetaType:
  case CompilerTypeKind::MetaEnumerator:
  case CompilerTypeKind::MetaPayloadField:
  case CompilerTypeKind::MetaMethod:
  case CompilerTypeKind::MetaParameter:
  case CompilerTypeKind::MetaConstructor:
  case CompilerTypeKind::MetaConstructorParameter:
  case CompilerTypeKind::SyntaxTokens:
  case CompilerTypeKind::SyntaxExpression:
  case CompilerTypeKind::SyntaxSpan:
  case CompilerTypeKind::SyntaxBinding:
  case CompilerTypeKind::SyntaxDecodedString:
  case CompilerTypeKind::SyntaxSource:
  case CompilerTypeKind::MacroPackage:
  case CompilerTypeKind::MacroFile:
    return false;
  }
  return true;
}

auto SemanticVisitor::Impl::RegionSchemes::computedRegion(
    const std::vector<RegionType> &arguments, Frame &frame) -> SchemeRegion {
  return frame.computed ? frame.computed(arguments) : frame.elide();
}

// `computed` with its arguments known: `erased` is the type it stands for.
auto SemanticVisitor::Impl::RegionSchemes::reduceComputed(
    const RegionType &computed, SemanticType erased, const RegionSource &fresh)
    -> RegionType {
  const CompilerTypeKind kind =
      impl.classInfo(computed.erased.classId).compilerType;
  if (kind == CompilerTypeKind::MetaListFirst && !computed.arguments.empty() &&
      !computed.arguments.front().arguments.empty()) {
    RegionType first = computed.arguments.front().arguments.front();
    if (adoptErased(first, erased))
      return first;
  }
  if (kind == CompilerTypeKind::MetaCallableSignature &&
      !computed.arguments.empty() &&
      isSignature(computed.arguments.front().erased)) {
    // The callable's own signature, without what it captures.
    RegionType signature = computed.arguments.front();
    signature.regions.clear();
    signature.arguments.resize(
        std::min(signature.arguments.size(), erased.arguments.size()));
    signature.erased = erased;
    if (adoptErased(signature, SemanticType(erased)))
      return signature;
  }
  std::vector<SchemeOutlives> ignored;
  Frame frame;
  frame.declared = &ignored;
  frame.elide = [&] { return computed.regions.front(); };
  frame.add = [&](const SchemeRegionInfo &) { return fresh(); };
  return skeleton(erased, frame);
}

auto SemanticVisitor::Impl::RegionSchemes::ownRegions(
    Kind kind, std::size_t id, const std::vector<TypeRef> &lifetimes,
    const std::vector<RegionType> *arguments, Frame &frame)
    -> std::vector<SchemeRegion> {
  const Key key{kind, id};
  std::vector<SchemeRegion> regions;
  for (Group *group : building) {
    const auto member = group->members.find(key);
    if (member == group->members.end())
      continue;
    if (group != building.back())
      throw Incomplete{"'" + nameOf(key) +
                       "' is recursive through a type its members do not "
                       "mention"};
    for (std::size_t index = 0; index < member->second.declared; ++index)
      regions.push_back(index < lifetimes.size()
                            ? named(lifetimes[index], frame)
                            : frame.elide());
    const std::size_t part = member->second.part;
    if (!frame.perCall && part == group->describing) {
      regions.push_back(allSharedRegions);
    } else if (!frame.perCall || !group->counting) {
      for (std::size_t index = 0; index < group->slots[part]; ++index)
        regions.push_back(frame.elide());
    }
    if (kind == Kind::Class)
      appendPatternRegions(id, arguments, frame, regions);
    return regions;
  }
  const RegionScheme &target = scheme({kind, id});
  if (target.incomplete)
    throw Incomplete{"'" + nameOf(key) +
                     "' cannot be described: " + *target.incomplete};
  const auto pattern =
      kind == Kind::Class ? exactPatterns.find(id) : exactPatterns.end();
  const std::size_t count =
      target.receiver->regions.size() -
      (pattern == exactPatterns.end() ? 0 : pattern->second.regions.size());
  for (std::size_t index = 0; index < count; ++index)
    regions.push_back(index < lifetimes.size() ? named(lifetimes[index], frame)
                                               : frame.elide());
  if (kind == Kind::Class)
    appendPatternRegions(id, arguments, frame, regions);
  return regions;
}

void SemanticVisitor::Impl::RegionSchemes::appendPatternRegions(
    ClassId id, const std::vector<RegionType> *arguments, Frame &frame,
    std::vector<SchemeRegion> &regions) {
  const auto pattern = exactPatterns.find(id);
  if (pattern == exactPatterns.end())
    return;
  RegionSubstitution bound;
  RegionBindingRemainder remainder;
  if (arguments != nullptr) {
    bool matches = arguments->size() == pattern->second.types.size();
    for (std::size_t index = 0; matches && index < arguments->size(); ++index)
      matches = bindRegionType(pattern->second.types[index],
                               (*arguments)[index], bound, remainder);
    if (!matches || !remainder.differing.empty())
      throw Incomplete{"the arguments of a specialization of '" +
                       nameOf({Kind::Class, id}) + "' were read differently"};
  }
  for (const SchemeRegion region : pattern->second.regions) {
    const auto found = bound.regions.find(region);
    regions.push_back(found == bound.regions.end() ? frame.elide()
                                                   : found->second);
  }
}

auto SemanticVisitor::Impl::RegionSchemes::parametersOf(Key key) const
    -> const std::vector<GenericParameterInfo> & {
  return key.first == Kind::Class
             ? impl.classInfo(key.second).genericParameters
             : impl.enums[key.second - 1].genericParameters;
}

auto SemanticVisitor::Impl::RegionSchemes::nameOf(Key key) const
    -> std::string {
  return key.first == Kind::Class ? impl.classInfo(key.second).name.lexeme
                                  : impl.enums[key.second - 1].name.lexeme;
}

auto SemanticVisitor::Impl::RegionSchemes::describeNominal(Kind kind,
                                                           std::size_t id,
                                                           const TypeRef &type,
                                                           Frame &frame)
    -> RegionType {
  const bool isClass = kind == Kind::Class;
  const std::size_t declaredLifetimes =
      isClass ? impl.classInfo(id).declaration->lifetimeParameters().size()
              : impl.enums[id - 1].declaration->lifetimeParameters().size();
  if (type.lifetimeArguments.size() > declaredLifetimes) {
    if (declaredLifetimes != 0)
      throw Incomplete{"too many lifetime arguments for '" +
                       nameOf({kind, id}) + "'"};
    TypeRef plain = type;
    plain.lifetimeArguments.clear();
    return withLifetimes(type.lifetimeArguments, frame, [&](Frame &inner) {
      return describeNominal(kind, id, plain, inner);
    });
  }
  RegionType result;
  result.erased = impl.selectExactClassSpecialization(
      impl.baseTypeOf(type, impl.currentNamespace));
  if (result.erased == SemanticType::Unknown)
    throw Incomplete{"type '" + nameOf({kind, id}) + "' is unresolved"};
  // Its result does not say which part comes from which lifetime of the input.
  if (isClass && isComputed(id) &&
      std::ranges::any_of(type.arguments, [](const TypeRef &argument) {
        return namesLifetime(argument, {});
      }))
    throw Incomplete{"a computed type's input names a lifetime"};
  // A computed type, such as a reflected member's, is replaced by its result.
  if (result.erased.kind != SemanticType::Class &&
      result.erased.kind != SemanticType::Enum)
    return skeleton(result.erased, frame);

  if (frame.self != nullptr && isClass && !namesLifetimes(type)) {
    if (std::optional<RegionType> part = partOf(*frame.self, result.erased))
      return *std::move(part);
  }

  const std::vector<GenericParameterInfo> &parameters =
      parametersOf({kind, id});
  const bool positional =
      isClass &&
      (!impl.classInfo(id).declaration->genericArgumentPatterns().empty() ||
       !impl.classInfo(id).definitionFamilyMembers.empty() ||
       impl.classInfo(id).definitionFamilyPrimary != 0);
  RegionSubstitution earlier;
  for (std::size_t index = 0; index < type.arguments.size(); ++index) {
    const GenericParameterInfo *parameter =
        positional || parameters.empty()
            ? nullptr
            : &parameters[std::min(index, parameters.size() - 1)];
    if (parameter != nullptr && parameter->value) {
      if (const auto value = impl.genericValueArgument(type.arguments[index]))
        earlier.values.emplace(parameter->id, *value);
      continue;
    }
    result.arguments.push_back(describe(type.arguments[index], frame));
    if (parameter != nullptr)
      earlier.types.emplace(parameter->id, result.arguments.back());
  }
  const std::vector<GenericParameter> &written =
      isClass ? impl.classInfo(id).declaration->genericParameters()
              : impl.enums[id - 1].declaration->genericParameters();
  if (!positional)
    for (std::size_t index = type.arguments.size(); index < parameters.size();
         ++index) {
      const GenericParameterInfo &parameter = parameters[index];
      if (parameter.pack || parameter.value)
        continue;
      if (index >= written.size() || !written[index].defaultType)
        throw Incomplete{"'" + nameOf({kind, id}) + "' lacks a type argument"};
      const auto unit = isClass ? impl.classInfo(id).sourceUnit
                                : impl.enums[id - 1].sourceUnit;
      const auto &space = isClass ? impl.classInfo(id).namespaceScope
                                  : impl.enums[id - 1].namespaceScope;
      std::vector<const std::vector<GenericParameterInfo> *> lists;
      if (!isClass)
        lists.push_back(&parameters);
      const Scope scope(impl, unit, space, isClass ? id : 0, lists);
      Frame inner = frame;
      inner.names.clear();
      inner.pattern = false;
      result.arguments.push_back(
          apply(describe(*written[index].defaultType, inner), earlier));
      earlier.types.emplace(parameter.id, result.arguments.back());
    }
  // An exact specialization has no arguments left.
  const std::vector<RegionType> applied = result.arguments;
  if (result.erased.arguments.empty())
    result.arguments.clear();
  if (!adoptErased(result, SemanticType(result.erased)))
    throw Incomplete{"the arguments of '" + nameOf({kind, id}) +
                     "' were read differently"};
  if (isClass && isComputed(result.erased.classId)) {
    result.regions.push_back(computedRegion(result.arguments, frame));
    return result;
  }
  result.regions =
      ownRegions(kind, isClass ? result.erased.classId : result.erased.enumId,
                 type.lifetimeArguments, &applied, frame);
  return result;
}

auto SemanticVisitor::Impl::RegionSchemes::describeAlias(
    const ResolvedTypeAlias &alias, const TypeRef &type, Frame &frame)
    -> RegionType {
  if (alias.id == 0 || alias.id > impl.typeAliases.size())
    throw Incomplete{"a type alias is unresolved"};
  const RegisteredTypeAlias &registered = impl.typeAliases[alias.id - 1];
  const auto lifetimes = registered.declaration->lifetimeParameters();
  if (type.lifetimeArguments.size() > lifetimes.size()) {
    if (!lifetimes.empty())
      throw Incomplete{"too many lifetime arguments for alias '" +
                       registered.declaration->name().lexeme + "'"};
    TypeRef plain = type;
    plain.lifetimeArguments.clear();
    return withLifetimes(type.lifetimeArguments, frame, [&](Frame &inner) {
      return describeAlias(alias, plain, inner);
    });
  }
  Frame inner = frame;
  inner.names.clear();
  inner.ownerNames.clear();
  inner.pattern = false;
  // The object type a member alias is read through supplies the class's
  // parameters. Inside the class they are already in scope by name.
  RegionSubstitution owner;
  const bool through =
      alias.specializedOwner ||
      (registered.ownerClass != 0 &&
       (type.qualifiedOwner || type.name.segments.size() > 1) &&
       !impl.classInfo(registered.ownerClass)
            .declaration->lifetimeParameters()
            .empty());
  if (through) {
    RegionType object;
    if (type.qualifiedOwner) {
      object = describe(*type.qualifiedOwner, frame);
    } else {
      object = describe(
          TypeRef(NamePath(std::vector<Token>(type.name.segments.begin(),
                                              type.name.segments.end() - 1))),
          frame);
    }
    if (object.erased.kind != SemanticType::Class)
      throw Incomplete{"a member alias's owner is not a class"};
    const Key key{Kind::Class, object.erased.classId};
    for (const Group *group : building)
      if (group->members.contains(key))
        throw Incomplete{"a member of '" + nameOf(key) +
                         "' names an alias of the same recursive type"};
    const RegionScheme &open = scheme({Kind::Class, object.erased.classId});
    if (open.incomplete)
      throw Incomplete{*open.incomplete};
    RegionBindingRemainder remainder;
    if (!bindRegionType(*open.receiver, object, owner, remainder) ||
        !remainder.differing.empty())
      throw Incomplete{"a member alias's owner was read differently"};
    for (SchemeRegion region = 1; region < open.regions.size(); ++region)
      if (!open.regions[region].name.empty())
        if (const auto bound = owner.regions.find(region);
            bound != owner.regions.end())
          inner.names.emplace(open.regions[region].name, bound->second);
    // The names now stand for the object's own regions.
    owner.regions.clear();
    // It may be another instance of the same class.
    inner.self = nullptr;
  } else if (registered.ownerClass != 0) {
    inner.names = frame.ownerNames;
  }
  inner.ownerNames = inner.names;
  for (std::size_t index = 0; index < lifetimes.size(); ++index)
    inner.names[lifetimes[index].name.lexeme] =
        index < type.lifetimeArguments.size()
            ? named(type.lifetimeArguments[index], frame)
            : frame.elide();
  RegionType target = [&] {
    const Scope scope(impl, registered.sourceUnit, registered.lookupScope,
                      registered.ownerClass, {});
    return describe(registered.declaration->target(), inner);
  }();
  return through ? apply(target, owner) : target;
}

auto SemanticVisitor::Impl::RegionSchemes::describeBlockType(
    const RegisteredConformance &conformance, std::size_t member,
    std::vector<RegionType> arguments, Frame &frame) -> RegionType {
  const std::string &name =
      impl.concepts[conformance.conceptId - 1].associatedTypes[member];
  const TypeAliasDecl *written = nullptr;
  for (const auto &statement : conformance.declaration->members())
    if (const auto *alias = stmtAs<TypeAliasDecl>(statement.get());
        alias != nullptr && alias->name().lexeme == name)
      written = alias;
  if (written == nullptr)
    throw Incomplete{"associated type '" + name + "' has no written form"};
  const auto &family = conformance.associatedTypeParameters[member];
  if (family.size() != arguments.size())
    throw Incomplete{"associated type '" + name + "' has other parameters"};
  RegionSubstitution substitution;
  for (std::size_t index = 0; index < family.size(); ++index)
    substitution.types.emplace(family[index].id, std::move(arguments[index]));
  impl.beginTypeParameterScope(family);
  RegionType target;
  try {
    target = describe(written->target(), frame);
  } catch (...) {
    impl.endTypeParameterScope();
    throw;
  }
  impl.endTypeParameterScope();
  return family.empty() ? target : apply(target, substitution);
}

auto SemanticVisitor::Impl::RegionSchemes::describeBase(const TypeRef &type,
                                                        Frame &frame)
    -> RegionType {
  const std::vector<std::string> &space = impl.currentNamespace;
  if (type.isNativeFunction() || type.isFunctionSignature())
    return describeSignature(type, frame);
  const auto describeAll = [&](const std::vector<TypeRef> &types,
                               std::vector<RegionType> &result) {
    for (const TypeRef &argument : types)
      result.push_back(describe(argument, frame));
  };
  if (type.qualifiedOwner) {
    if (const auto protocol =
            impl.protocolConceptOwner(*type.qualifiedOwner, space))
      return withLifetimes(
          type.lifetimeArguments, frame, [&](Frame &inner) -> RegionType {
            const auto &names = impl.concepts[*protocol - 1].associatedTypes;
            const auto member =
                std::find(names.begin(), names.end(), type.name.last().lexeme);
            if (member == names.end())
              throw Incomplete{"an associated type is unresolved"};
            const auto index =
                static_cast<std::uint32_t>(member - names.begin());
            std::vector<RegionType> owner;
            std::vector<RegionType> family;
            for (const TypeRef &argument : type.qualifiedOwner->arguments)
              owner.push_back(describe(argument, inner));
            for (const TypeRef &argument : type.arguments)
              family.push_back(describe(argument, inner));
            std::vector<SemanticType> ownerTypes;
            std::vector<SemanticType> familyTypes;
            for (const RegionType &argument : owner)
              ownerTypes.push_back(argument.erased);
            for (const RegionType &argument : family)
              familyTypes.push_back(argument.erased);
            if (impl.ownBlockProjection(*protocol, index, ownerTypes, space,
                                        familyTypes))
              return describeBlockType(*impl.enclosingConformance(space), index,
                                       std::move(family), inner);
            RegionType projection;
            projection.erased = impl.associatedTypeProjection(
                *protocol, index, ownerTypes, familyTypes);
            for (RegionType &argument : family)
              owner.push_back(std::move(argument));
            if (projection.erased.isAssociatedTypeProjection()) {
              projection.arguments = std::move(owner);
              return projection;
            }
            SemanticType written(SemanticType::TypeParameter);
            written.projectionConcept = *protocol;
            written.projectionMember = index;
            for (const RegionType &argument : owner)
              written.arguments.push_back(argument.erased);
            return reduceProjection(written, std::move(owner));
          });
    const auto alias = impl.resolveTypeAliasPath(type, space);
    if (!alias)
      throw Incomplete{"a qualified type is unresolved"};
    return describeAlias(*alias, type, frame);
  }
  // A macro's type parameter is the type that this expansion has for it. The
  // expansion belongs to the body around it, so its lifetimes are unwritten.
  if (type.name.segments.size() == 1 && type.arguments.empty() &&
      type.lifetimeArguments.empty())
    if (const auto *expansion = impl.macroContext(type.name.last()))
      if (const auto bound = expansion->types.find(type.name.last().lexeme);
          bound != expansion->types.end())
        return skeleton(bound->second, frame);
  const auto slot = [&](SemanticType::Kind kind) {
    // `std::string_view<a>` names an alias, which has read its lifetime.
    if (!type.lifetimeArguments.empty())
      throw Incomplete{"a text type's lifetime was not read"};
    return RegionType{.erased = kind, .regions = {frame.elide()}};
  };
  switch (impl.compilerCapabilityType(type, space)) {
  case CompilerCapabilityTypeKind::TextView:
    return slot(SemanticType::StringView);
  case CompilerCapabilityTypeKind::CString:
    return slot(SemanticType::CString);
  case CompilerCapabilityTypeKind::NativeCScalar: {
    RegionType scalar;
    scalar.erased = impl.baseTypeOf(type, space);
    return scalar;
  }
  case CompilerCapabilityTypeKind::UniqueOwner: {
    RegionType owner;
    describeAll(type.arguments, owner.arguments);
    if (owner.arguments.size() != 1)
      throw Incomplete{"an owner names no type"};
    owner.erased = SemanticType::uniqueOwnerOf(owner.arguments[0].erased);
    return owner;
  }
  default:
    break;
  }
  if (const auto parameter = impl.resolveTypeParameter(type.name))
    return withLifetimes(
        type.lifetimeArguments, frame, [&](Frame &inner) -> RegionType {
          RegionType result;
          if (!parameter->isAssociatedTypeProjection()) {
            if (!isParameter(*parameter))
              return skeleton(*parameter, inner);
            result.erased = *parameter;
            return result;
          }
          result.erased = impl.baseTypeOf(type, space);
          for (const SemanticType &argument : parameter->arguments)
            result.arguments.push_back(skeleton(argument, inner));
          for (const TypeRef &argument : type.arguments)
            result.arguments.push_back(describe(argument, inner));
          if (result.erased.isAssociatedTypeProjection())
            return result;
          SemanticType written = *parameter;
          written.arguments.clear();
          for (const RegionType &argument : result.arguments)
            written.arguments.push_back(argument.erased);
          return reduceProjection(written, std::move(result.arguments));
        });
  if (type.name.segments.size() == 1)
    if (const RegisteredConformance *block = impl.enclosingConformance(space)) {
      const auto &names = impl.concepts[block->conceptId - 1].associatedTypes;
      const auto member =
          std::find(names.begin(), names.end(), type.name.last().lexeme);
      if (member != names.end())
        return withLifetimes(
            type.lifetimeArguments, frame, [&](Frame &inner) -> RegionType {
              std::vector<RegionType> arguments;
              for (const TypeRef &argument : type.arguments)
                arguments.push_back(describe(argument, inner));
              return describeBlockType(
                  *block, static_cast<std::size_t>(member - names.begin()),
                  std::move(arguments), inner);
            });
    }
  if (const auto alias = impl.resolveTypeAliasPath(type.name, space))
    return describeAlias(*alias, type, frame);
  if (const auto id = impl.resolveEnumPath(type.name, space))
    return describeNominal(Kind::Enum, *id, type, frame);
  if (const auto id = impl.resolveClassPath(type.name, space))
    return describeNominal(Kind::Class, *id, type, frame);
  RegionType scalar;
  scalar.erased = impl.baseTypeOf(type, space);
  if (scalar.erased == SemanticType::Unknown ||
      !scalar.erased.arguments.empty())
    throw Incomplete{"type '" + type.name.last().lexeme + "' is unresolved"};
  return scalar;
}

auto SemanticVisitor::Impl::RegionSchemes::described(
    const TypeRef &type, const SemanticType &expected, Frame &frame,
    const std::string &what) -> RegionType {
  RegionType result = describe(type, frame);
  if (!adoptErased(result, expected))
    throw Incomplete{what + " is '" + spelled(expected) +
                     "' but was read as '" + spelled(result.erased) + "'"};
  return result;
}

// ---- Types without a written form -----------------------------------------

auto SemanticVisitor::Impl::RegionSchemes::skeleton(const SemanticType &type,
                                                    Frame &frame,
                                                    PatternSlots pattern)
    -> RegionType {
  // Imported and substituted arguments may nest nominal identities. Check
  // each one before isComputed or ownRegions indexes the declaration table.
  if ((type.kind == SemanticType::Class &&
       (!type.classId || type.classId > impl.classes.size())) ||
      (type.kind == SemanticType::Enum &&
       (!type.enumId || type.enumId > impl.enums.size())))
    throw Incomplete{"a nominal type without a declaration"};
  RegionType result;
  result.erased = type;
  // Supply each nominal slot before elision. Eliding then overwriting it
  // would leave a spurious binder or a bound on the signature result.
  const auto nominal = [&](Kind kind, std::size_t id) {
    if (pattern.layers.empty())
      return ownRegions(kind, id, {}, nullptr, frame);
    Frame scoped = frame;
    std::size_t index = 0;
    scoped.elide = [&] { return pattern.region(frame.elide, index++); };
    auto slots = ownRegions(kind, id, {}, nullptr, scoped);
    for (const auto &layer : pattern.layers)
      if (layer.part->regions.size() != slots.size() || index != slots.size())
        throw Incomplete{
            "a specialization changed the number of lifetime slots"};
    return slots;
  };
  const auto nested = [&] {
    for (const SemanticType &argument : type.arguments) {
      result.arguments.push_back(skeleton(
          argument, frame, pattern.child(result.arguments.size(), argument)));
      if (argument.kind == SemanticType::TypePack && !argument.concretePack)
        result.arguments.back().packExpansion = true;
    }
  };
  switch (type.kind) {
  case SemanticType::Unknown:
    throw Incomplete{"a type is unknown"};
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
  case SemanticType::NullPtr:
    break;
  case SemanticType::StringView:
  case SemanticType::CString:
    result.regions.push_back(pattern.region(frame.elide));
    break;
  case SemanticType::Reference:
    result.regions.push_back(pattern.region(frame.elide));
    nested();
    break;
  case SemanticType::RawPointer:
  case SemanticType::Array:
  case SemanticType::UniqueOwner:
  case SemanticType::SharedPointer:
  case SemanticType::TypeParameter:
  case SemanticType::TypePack:
    nested();
    break;
  case SemanticType::Class:
    if (!isComputed(type.classId) && !type.arguments.empty() &&
        !impl.classInfo(type.classId)
             .declaration->genericArgumentPatterns()
             .empty()) {
      const Key key{Kind::Class, type.classId};
      if (std::ranges::any_of(building, [&](const Group *group) {
            return group->members.contains(key);
          }))
        throw Incomplete{
            "a recursive specialization still has provisional regions"};
      const auto &owner = scheme({Kind::Class, type.classId});
      if (owner.incomplete || !owner.receiver)
        throw Incomplete{"a specialization has no region pattern"};
      result.regions = nominal(Kind::Class, type.classId);
      std::map<SchemeRegion, SchemeRegion> slots;
      const auto &declared = owner.receiver->regions;
      if (declared.size() != result.regions.size())
        throw Incomplete{"a specialization has different region counts"};
      for (std::size_t i = 0; i < declared.size(); ++i)
        if (!slots.emplace(declared[i], result.regions[i]).second &&
            slots.at(declared[i]) != result.regions[i])
          throw Incomplete{"a specialization separates one lifetime"};
      pattern.layers.push_back({&*owner.receiver, &slots});
      nested();
      break;
    }
    nested();
    if (isComputed(type.classId))
      result.regions.push_back(computedRegion(result.arguments, frame));
    else
      result.regions = nominal(Kind::Class, type.classId);
    break;
  case SemanticType::Enum:
    nested();
    result.regions = nominal(Kind::Enum, type.enumId);
    break;
  case SemanticType::TypeName:
  case SemanticType::Function:
    // Names in an expression, never a value's type.
    throw Incomplete{"a name is not a type"};
  case SemanticType::NativeFunction:
  case SemanticType::FunctionSignature: {
    if (type.arguments.empty())
      throw Incomplete{"a signature is unknown"};
    Frame inner = frame;
    inner.computed = {};
    inner.elide = [&] {
      contentsOf(result.binder)
          .regions.push_back(frame.add({.kind = SchemeRegionKind::Bound}));
      return contentsOf(result.binder).regions.back();
    };
    std::vector<RegionType> parameters;
    for (std::size_t index = 1; index < type.arguments.size(); ++index) {
      const SemanticType &parameter = type.arguments[index];
      parameters.push_back(
          skeleton(parameter, inner, pattern.child(index, parameter)));
      if (parameter.kind == SemanticType::TypePack && !parameter.concretePack)
        parameters.back().packExpansion = true;
    }
    std::optional<SchemeRegion> supplied;
    const std::size_t parameterRegions =
        contentsOf(result.binder).regions.size();
    const RegionSource own = inner.elide;
    // The type of an instance does not say what a result borrows. What makes
    // or calls the object relates the two where a body needs it. A result that
    // is a reference always borrows from an argument.
    const bool open = frame.openResults &&
                      type.kind == SemanticType::FunctionSignature &&
                      type.arguments.front().kind != SemanticType::Reference;
    std::vector<SchemeRegion> opened;
    inner.elide = [&] {
      // Two lifetimes of the result can differ in what the source writes.
      if (open)
        return opened.emplace_back(own());
      if (!supplied)
        supplied = signatureResultRegion(parameters, result, frame);
      return *supplied;
    };
    result.arguments.push_back(
        skeleton(type.arguments.front(), inner,
                 pattern.child(0, type.arguments.front())));
    for (const SchemeRegion region : opened)
      if (std::ranges::count(result.arguments.front().regions, region) != 0)
        supplied = region;
    startAtEachCall(result, parameterRegions, supplied, frame);
    for (RegionType &parameter : parameters)
      result.arguments.push_back(std::move(parameter));
    break;
  }
  case SemanticType::FunctionItem:
  case SemanticType::Lambda:
    return callableSkeleton(type, frame);
  }
  return result;
}

// Matches a declaration's open type with a use of it that has no regions yet.
// All uses of one type parameter get the same regions.
void SemanticVisitor::Impl::RegionSchemes::bindErased(
    const RegionType &open, const SemanticType &actual,
    RegionSubstitution &substitution, Frame &frame) {
  if (isParameter(open.erased)) {
    if (!substitution.types.contains(open.erased.genericParameterId))
      substitution.types.emplace(open.erased.genericParameterId,
                                 skeleton(actual, frame));
    return;
  }
  // A pack's elements are either together in one argument or in place, where
  // arguments that follow it, such as a lambda's captures, come after them.
  std::size_t next = 0;
  for (std::size_t index = 0; index < open.arguments.size(); ++index) {
    const RegionType &argument = open.arguments[index];
    const std::size_t rest = open.arguments.size() - index - 1;
    const bool together = next < actual.arguments.size() &&
                          actual.arguments[next].kind == SemanticType::TypePack;
    if (!argument.packExpansion ||
        (together && !actual.arguments[next].concretePack)) {
      if (next >= actual.arguments.size())
        throw Incomplete{"a callable's type was read differently"};
      bindErased(argument, actual.arguments[next++], substitution, frame);
      continue;
    }
    if (actual.arguments.size() < next + rest)
      throw Incomplete{"a callable's type was read differently"};
    const std::vector<SemanticType> elements =
        together
            ? std::vector<SemanticType>(
                  actual.arguments[next].arguments.begin(),
                  actual.arguments[next].arguments.end())
            : std::vector<SemanticType>(
                  actual.arguments.begin() + static_cast<std::ptrdiff_t>(next),
                  actual.arguments.end() - static_cast<std::ptrdiff_t>(rest));
    next = together ? next + 1 : actual.arguments.size() - rest;
    std::map<GenericParameterId, std::vector<RegionType>> packs;
    if (isParameter(argument.erased))
      packs[argument.erased.genericParameterId];
    RegionType element = argument;
    element.packExpansion = false;
    for (const SemanticType &type : elements) {
      RegionSubstitution lane;
      bindErased(element, type, lane, frame);
      for (auto &[id, bound] : lane.types)
        packs[id].push_back(std::move(bound));
    }
    for (auto &[id, types] : packs)
      substitution.types.emplace(id, packOf(id, std::move(types)));
  }
}

// Takes the elements of a closure's packs out where `type` has them in place,
// also in the closures that it captures.
static void spreadPacks(RegionType &region, const SemanticType &type) {
  if (region.erased.kind == SemanticType::Lambda) {
    std::vector<RegionType> arguments;
    for (RegionType &argument : region.arguments) {
      const std::size_t index = arguments.size();
      if (argument.erased.concretePack && (index >= type.arguments.size() ||
                                           !type.arguments[index].concretePack))
        std::ranges::move(argument.arguments, std::back_inserter(arguments));
      else
        arguments.push_back(std::move(argument));
    }
    region.arguments = std::move(arguments);
  }
  // Another shape is refused where the two are compared.
  for (std::size_t index = 0;
       index < std::min(region.arguments.size(), type.arguments.size());
       ++index)
    spreadPacks(region.arguments[index], type.arguments[index]);
}

// The type of a lambda or function name, whose calls its declaration's scheme
// describes.
auto SemanticVisitor::Impl::RegionSchemes::callableSkeleton(
    const SemanticType &type, Frame &frame) -> RegionType {
  const bool lambda = type.kind == SemanticType::Lambda;
  const RegionScheme &open =
      lambda ? lambdaScheme(type) : scheme({Kind::Function, type.functionId});
  if (open.incomplete)
    throw Incomplete{"a callable cannot be described: " + *open.incomplete};
  RegionType self;
  if (lambda) {
    self = open.receiver->arguments.front();
  } else {
    // Every region of a function belongs to its calls.
    self.erased = type;
    self.arguments.push_back(*open.result);
    self.arguments.insert(self.arguments.end(), open.parameters.begin(),
                          open.parameters.end());
    std::unordered_set<SchemeRegion> nested;
    for (const RegionType &argument : self.arguments) {
      const std::function<void(const RegionType &)> visit =
          [&](const RegionType &part) {
            nested.insert(contentsOf(part.binder).regions.begin(),
                          contentsOf(part.binder).regions.end());
            for (const RegionType &next : part.arguments)
              visit(next);
          };
      visit(argument);
    }
    for (SchemeRegion region = 1; region < open.regions.size(); ++region)
      if (!nested.contains(region))
        contentsOf(self.binder).regions.push_back(region);
    contentsOf(self.binder).bounds = open.declared;
  }
  RegionSubstitution substitution;
  std::unordered_set<SchemeRegion> own(contentsOf(self.binder).regions.begin(),
                                       contentsOf(self.binder).regions.end());
  const std::function<void(const RegionType &)> visit =
      [&](const RegionType &part) {
        own.insert(contentsOf(part.binder).regions.begin(),
                   contentsOf(part.binder).regions.end());
        for (const RegionType &next : part.arguments)
          visit(next);
      };
  visit(self);
  visitRegions(self, [&](SchemeRegion &region) {
    if (region == staticSchemeRegion || substitution.regions.contains(region))
      return;
    substitution.regions.emplace(
        region, own.contains(region)
                    ? frame.add({.kind = SchemeRegionKind::Bound,
                                 .name = open.regions[region].name})
                    : frame.elide());
  });
  bindErased(self, type, substitution, frame);
  RegionType result = apply(self, substitution);
  if (lambda)
    spreadPacks(result, type);
  if (!adoptErased(result, type))
    throw Incomplete{"a callable's type was read differently"};
  return result;
}

bool SemanticVisitor::Impl::writesLifetimes(const TypeRef &type) {
  return type.referenceLifetime || type.lifetimeBinder ||
         !type.lifetimeArguments.empty() ||
         (type.qualifiedOwner && writesLifetimes(*type.qualifiedOwner)) ||
         std::ranges::any_of(type.arguments, writesLifetimes);
}

// A type written inside a body can use names that only its block sees. Without
// a written lifetime its erased type says as much.
auto SemanticVisitor::Impl::RegionSchemes::describedOrErased(
    const TypeRef &type, const SemanticType &expected, Frame &frame,
    const std::string &what) -> RegionType {

  try {
    return described(type, expected, frame, what);
  } catch (const Incomplete &) {
    if (writesLifetimes(type))
      throw;
  }
  return skeleton(expected, frame);
}

// ---- Substitution ---------------------------------------------------------

auto SemanticVisitor::Impl::RegionSchemes::erase(
    const RegionSubstitution &substitution) -> GenericSubstitution {
  GenericSubstitution erased;
  for (const auto &[id, type] : substitution.types)
    erased.types.emplace(id, type.erased);
  for (const auto &[id, value] : substitution.values)
    erased.values.emplace(id, value);
  return erased;
}

auto SemanticVisitor::Impl::RegionSchemes::apply(
    const RegionType &type, const RegionSubstitution &substitution)
    -> RegionType {
  static const std::unordered_set<SchemeRegion> none;
  static const RegionSource unavailable = []() -> SchemeRegion {
    throw Incomplete{"a pack element needs a lifetime here"};
  };
  return apply(
      type, Substituting{substitution, erase(substitution), none, unavailable});
}

void SemanticVisitor::Impl::RegionSchemes::applyTo(
    const RegionType &type, const Substituting &substitution,
    std::vector<RegionType> &result) {
  if (!type.packExpansion) {
    result.push_back(apply(type, substitution));
    return;
  }
  std::map<GenericParameterId, const RegionType *> packs;
  const std::function<void(const RegionType &)> find =
      [&](const RegionType &part) {
        if (isParameter(part.erased)) {
          const auto found =
              substitution.regions.types.find(part.erased.genericParameterId);
          if (found != substitution.regions.types.end() &&
              isPack(found->second))
            packs.emplace(found->first, &found->second);
        }
        for (const RegionType &argument : part.arguments)
          find(argument);
      };
  find(type);
  if (packs.empty()) {
    result.push_back(apply(type, substitution));
    return;
  }
  const std::size_t count = packs.begin()->second->arguments.size();
  for (const auto &[id, pack] : packs)
    if (pack->arguments.size() != count)
      throw Incomplete{"two parameter packs differ in length"};
  std::unordered_set<SchemeRegion> own;
  collectRegions(type, own);
  std::vector<SchemeRegion> repeated;
  for (const SchemeRegion region : own)
    if (substitution.repeated.contains(region))
      repeated.push_back(region);
  std::sort(repeated.begin(), repeated.end());
  RegionType element = type;
  element.packExpansion = false;
  for (std::size_t index = 0; index < count; ++index) {
    RegionSubstitution lane = substitution.regions;
    for (const auto &[id, pack] : packs)
      lane.types.insert_or_assign(id, pack->arguments[index]);
    for (const SchemeRegion region : repeated)
      lane.regions.insert_or_assign(region, substitution.fresh());
    result.push_back(
        apply(element, Substituting{lane, erase(lane), substitution.repeated,
                                    substitution.fresh}));
  }
}

auto SemanticVisitor::Impl::RegionSchemes::apply(
    const RegionType &type, const Substituting &substitution) -> RegionType {
  if (isParameter(type.erased)) {
    const auto found =
        substitution.regions.types.find(type.erased.genericParameterId);
    if (found == substitution.regions.types.end())
      return type;
    RegionType result = found->second;
    result.packExpansion = type.packExpansion;
    return result;
  }
  RegionType result;
  result.packExpansion = type.packExpansion;
  const auto map = [&](SchemeRegion region) {
    const auto found = substitution.regions.regions.find(region);
    return found == substitution.regions.regions.end() ? region : found->second;
  };
  for (const SchemeRegion region : type.regions)
    result.regions.push_back(map(region));
  for (const SchemeRegion region : contentsOf(type.binder).regions)
    contentsOf(result.binder).regions.push_back(map(region));
  for (const SchemeOutlives &bound : contentsOf(type.binder).bounds) {
    const SchemeRegion shorter = map(bound.shorter);
    if (const auto *region = std::get_if<SchemeRegion>(&bound.longer)) {
      addBound(contentsOf(result.binder).bounds, map(*region), shorter);
      continue;
    }
    const auto parameter = std::get<GenericParameterId>(bound.longer);
    const auto found = substitution.regions.types.find(parameter);
    if (found == substitution.regions.types.end()) {
      addBound(contentsOf(result.binder).bounds, parameter, shorter);
      continue;
    }
    Suppliers terms;
    freeTerms(found->second, terms);
    for (const SchemeRegion region : terms.regions)
      addBound(contentsOf(result.binder).bounds, region, shorter);
    for (const GenericParameterId inner : terms.parameters)
      addBound(contentsOf(result.binder).bounds, inner, shorter);
  }
  for (const RegionType &argument : type.arguments) {
    if (type.erased.kind != SemanticType::Lambda || !argument.packExpansion) {
      applyTo(argument, substitution, result.arguments);
      continue;
    }
    // A lambda keeps the elements of a pack parameter together.
    std::vector<RegionType> elements;
    applyTo(argument, substitution, elements);
    if (elements.size() == 1 && elements.front().packExpansion)
      result.arguments.push_back(std::move(elements.front()));
    else
      result.arguments.push_back(packOf(0, std::move(elements)));
  }
  result.erased = impl.substituteType(type.erased, substitution.erased);
  if (type.erased.isAssociatedTypeProjection() &&
      !result.erased.isAssociatedTypeProjection()) {
    SemanticType written = type.erased;
    written.arguments.clear();
    for (const RegionType &argument : result.arguments)
      written.arguments.push_back(argument.erased);
    return reduceProjection(written, std::move(result.arguments));
  }
  if (type.erased.kind == SemanticType::Class &&
      isComputed(type.erased.classId) &&
      (result.erased.kind != SemanticType::Class ||
       result.erased.classId != type.erased.classId)) {

    RegionType computed = std::move(result);
    SemanticType erased = std::move(computed.erased);
    computed.erased = type.erased;
    return reduceComputed(computed, std::move(erased), substitution.fresh);
  }
  // Concrete arguments can select another definition of the same name.
  if (result.erased.kind == SemanticType::Class &&
      result.erased.classId != type.erased.classId) {
    selectSpecialization(result);
  }
  if (!adoptErased(result, SemanticType(result.erased)))
    throw Incomplete{"substitution changed the shape of '" +
                     spelled(type.erased) + "'"};
  return result;
}

// `type` names a specialization that only its arguments selected. A slot that
// the primary definition does not have is given the one region that the
// arguments have, or `static` when they have none.
void SemanticVisitor::Impl::RegionSchemes::selectSpecialization(
    RegionType &type) {
  const Key key{Kind::Class, type.erased.classId};
  for (const Group *group : building)
    if (group->members.contains(key))
      throw Incomplete{"a specialization of '" + nameOf(key) +
                       "' is part of the same recursive type"};
  const RegionScheme &open = scheme({key.first, key.second});
  if (open.incomplete)
    throw Incomplete{*open.incomplete};
  const auto pattern = exactPatterns.find(key.second);
  const std::size_t count =
      open.receiver->regions.size() -
      (pattern == exactPatterns.end() ? 0 : pattern->second.regions.size());
  if (type.regions.size() != count) {
    Suppliers held;
    freeTerms(type, held);
    SchemeRegion region = staticSchemeRegion;
    if (held.regions.size() == 1 && held.parameters.empty()) {
      region = held.regions.front();
    } else if (!held.regions.empty() || !held.parameters.empty()) {
      // Each use of the type would need the same answer, and nothing records
      // one.
      throw Incomplete{"the specialization of '" + nameOf(key) +
                       "' that these arguments select has a lifetime that "
                       "several of them can supply"};
    }
    type.regions.assign(count, region);
  }
  Frame frame;
  frame.elide = [] { return staticSchemeRegion; };
  appendPatternRegions(key.second, &type.arguments, frame, type.regions);
  if (type.erased.arguments.empty())
    type.arguments.clear();
}

// An associated type whose arguments became concrete is the selected
// conformance's `using` type, with the lifetimes its patterns bind.
auto SemanticVisitor::Impl::RegionSchemes::reduceProjection(
    const SemanticType &projection, std::vector<RegionType> arguments)
    -> RegionType {
  const std::size_t arity =
      impl.concepts[projection.projectionConcept - 1].parameterIds.size();
  if (arguments.size() < arity)
    throw Incomplete{"an associated type lacks arguments"};
  std::vector<SemanticType> owner;
  for (std::size_t index = 0; index < arity; ++index)
    owner.push_back(arguments[index].erased);
  const auto match = impl.matchConformance(projection.projectionConcept, owner);
  if (!match)
    throw Incomplete{"an associated type has no conformance"};
  const RegisteredConformance &block =
      impl.conformances[match->conformance - 1];
  const Scope scope(impl, block.sourceUnit, block.namespaceScope, 0,
                    {&block.genericParameters});
  // The block's regions are numbered apart from the caller's until they are
  // replaced.
  std::vector<SchemeRegionInfo> regions(1);
  std::vector<SchemeOutlives> ignored;
  Frame frame;
  frame.declared = &ignored;
  frame.add = [&](SchemeRegionInfo info) {
    regions.push_back(std::move(info));
    return static_cast<SchemeRegion>(privateRegion | (regions.size() - 1));
  };
  frame.elide = [&] { return frame.add({}); };
  addLifetimes(block.declaration->lifetimeParameters(), frame);
  RegionSubstitution substitution;
  RegionBindingRemainder remainder;
  for (std::size_t index = 0; index < arity; ++index) {
    const RegionType pattern =
        describe(block.declaration->target().arguments[index], frame);
    if (!bindRegionType(pattern, arguments[index], substitution, remainder))
      throw Incomplete{"a conformance pattern was read differently"};
  }
  // Its type would have to choose between them.
  if (!remainder.differing.empty())
    throw Incomplete{"a conformance pattern repeats a type that these "
                     "arguments give different lifetimes"};
  const std::size_t patternRegions = regions.size();
  const RegionType target = describeBlockType(
      block, projection.projectionMember,
      std::vector<RegionType>(arguments.begin() +
                                  static_cast<std::ptrdiff_t>(arity),
                              arguments.end()),
      frame);
  // The block's own unwritten lifetime can only be what its type holds.
  Suppliers held;
  for (std::size_t index = 0; index < arity; ++index)
    freeTerms(arguments[index], held);
  std::unordered_set<SchemeRegion> used;
  collectRegions(target, used);
  for (const SchemeRegion region : used) {
    if (region == allSharedRegions)
      throw Incomplete{"an associated type is part of a recursive type"};
    if ((region & privateRegion) == 0 || substitution.regions.contains(region))
      continue;
    const std::size_t index = region & ~privateRegion;
    if (index >= patternRegions &&
        regions[index].kind == SchemeRegionKind::Elided) {
      if (held.parameters.empty() && held.regions.empty()) {
        substitution.regions.emplace(region, staticSchemeRegion);
        continue;
      }
      if (held.parameters.empty() && held.regions.size() == 1) {
        substitution.regions.emplace(region, held.regions.front());
        continue;
      }
    }
    throw Incomplete{"associated type '" +
                     impl.concepts[projection.projectionConcept - 1]
                         .associatedTypes[projection.projectionMember] +
                     "' has a lifetime its conformance does not name"};
  }
  return apply(target, substitution);
}

// ---- Elision and bounds ---------------------------------------------------

bool SemanticVisitor::Impl::RegionSchemes::isBound(SchemeRegion region) const {
  return current != nullptr && region < current->size() &&
         (*current)[region].kind == SchemeRegionKind::Bound;
}

// The regions and type parameters of a value of `type` that a borrow can
// come from. Nothing is checked through a raw pointer, but the lifetimes
// behind one are there to be named: `pointees` adds them.
void SemanticVisitor::Impl::RegionSchemes::freeTerms(const RegionType &type,
                                                     Suppliers &terms,
                                                     bool pointees) const {
  const auto add = [](auto &list, auto item) {
    if (std::find(list.begin(), list.end(), item) == list.end())
      list.push_back(item);
  };
  if (type.erased.kind == SemanticType::RawPointer) {
    if (pointees)
      freeTerms(type.arguments.front(), terms, true);
    return;
  }
  if (isParameter(type.erased)) {
    add(terms.parameters, type.erased.genericParameterId);
    return;
  }
  const auto bound = [&](SchemeRegion region) {
    return isBound(region) ||
           std::find(contentsOf(type.binder).regions.begin(),
                     contentsOf(type.binder).regions.end(),
                     region) != contentsOf(type.binder).regions.end();
  };
  for (const SchemeRegion region : type.regions)
    if (region != staticSchemeRegion && !bound(region))
      add(terms.regions, region);
  // A closure holds what it captures, and a function holds nothing. What their
  // calls take and give is no part of the value.
  std::size_t first = 0;
  if (type.erased.kind == SemanticType::Lambda)
    first = 1 + type.erased.lambdaParameterCount;
  else if (type.erased.kind == SemanticType::Function ||
           type.erased.kind == SemanticType::FunctionItem ||
           type.erased.kind == SemanticType::NativeFunction)
    first = type.arguments.size();
  Suppliers nested;
  for (std::size_t i = first; i < type.arguments.size(); ++i)
    freeTerms(type.arguments[i], nested, pointees);
  for (const SchemeRegion region : nested.regions)
    if (!bound(region))
      add(terms.regions, region);
  for (const GenericParameterId parameter : nested.parameters)
    add(terms.parameters, parameter);
}

bool SemanticVisitor::Impl::RegionSchemes::isErasedReference(
    const RegionType &type) const {
  return type.erased.kind == SemanticType::Reference &&
         type.erased.arguments.size() == 1 &&
         type.erased.arguments.front().kind == SemanticType::Class &&
         impl.classInfo(type.erased.arguments.front().classId)
                 .compilerCapability ==
             CompilerCapabilityTypeKind::ErasedObject;
}

// What may supply a result whose lifetime is not written: every reference and
// every value that holds a borrow. A value of a type parameter's type counts
// only when none of those exists, and a reference to an erased object only
// when nothing typed does. What a raw pointer refers to counts last: a body
// that returns it where something else is an input is then rejected.
auto SemanticVisitor::Impl::RegionSchemes::resultSuppliers(
    const std::vector<const RegionType *> &inputs) -> Suppliers {
  Suppliers strong;
  Suppliers generic;
  Suppliers weak;
  Suppliers pointed;
  const auto merge = [](Suppliers &into, const Suppliers &from, bool repeated) {
    for (const SchemeRegion region : from.regions)
      if (std::find(into.regions.begin(), into.regions.end(), region) ==
          into.regions.end())
        into.regions.push_back(region);
    for (const GenericParameterId parameter : from.parameters)
      if (std::find(into.parameters.begin(), into.parameters.end(),
                    parameter) == into.parameters.end())
        into.parameters.push_back(parameter);
    into.repeated |= repeated;
  };
  bool genericPack = false;
  for (const RegionType *input : inputs) {
    if (input->erased.kind == SemanticType::Reference) {
      // Everything behind the reference outlives it.
      merge(isErasedReference(*input) ? weak : strong,
            {.regions = input->regions}, input->packExpansion);
      continue;
    }
    Suppliers terms;
    freeTerms(*input, terms);
    if (!terms.regions.empty()) {
      merge(strong, terms, input->packExpansion);
      continue;
    }
    if (!terms.parameters.empty()) {
      merge(generic, terms, false);
      genericPack |= input->packExpansion;
    }
    Suppliers all;
    freeTerms(*input, all, true);
    // A type parameter behind a raw pointer names no lifetime.
    all.parameters.clear();
    merge(pointed, all, input->packExpansion);
  }
  if (!strong.regions.empty())
    return strong;
  if (weak.regions.empty() && generic.parameters.empty())
    return pointed;
  if (weak.regions.empty() || genericPack)
    return generic;
  merge(weak, generic, false);
  return weak;
}

void SemanticVisitor::Impl::RegionSchemes::addBound(
    std::vector<SchemeOutlives> &bounds, SchemeOutlives::Term longer,
    SchemeRegion shorter) {
  if (const auto *region = std::get_if<SchemeRegion>(&longer);
      region != nullptr &&
      (*region == shorter || *region == staticSchemeRegion))
    return;
  const SchemeOutlives bound{std::move(longer), shorter};
  if (std::find(bounds.begin(), bounds.end(), bound) == bounds.end())
    bounds.push_back(bound);
}

// What a type's existence proves: everything behind a reference outlives it,
// and each class or enum it applies has the bounds its own members imply.
void SemanticVisitor::Impl::RegionSchemes::impliedBounds(
    const RegionType &type, std::vector<SchemeOutlives> &bounds) {
  if (type.erased.kind == SemanticType::RawPointer)
    return;
  if (type.erased.kind == SemanticType::Reference && !type.regions.empty() &&
      !isBound(type.regions.front())) {
    Suppliers behind;
    freeTerms(type.arguments.front(), behind);
    for (const SchemeRegion region : behind.regions)
      addBound(bounds, region, type.regions.front());
    for (const GenericParameterId parameter : behind.parameters)
      addBound(bounds, parameter, type.regions.front());
  }
  if (type.erased.kind == SemanticType::Class ||
      type.erased.kind == SemanticType::Enum) {
    const bool isClass = type.erased.kind == SemanticType::Class;
    const RegionScheme &open =
        scheme({isClass ? Kind::Class : Kind::Enum,
                isClass ? type.erased.classId : type.erased.enumId});
    RegionSubstitution use;
    // Where the arguments disagree, the bounds of the first occurrence are a
    // subset of the true ones. This one list is both what a body may assume
    // and what its caller must show, so a shorter list only makes the body
    // prove more. An `outlives` clause does not depend on it: writtenBounds
    // states that in the scheme of the declaration that writes it.
    RegionBindingRemainder remainder;
    if (open.receiver && !open.declared.empty() &&
        bindRegionType(*open.receiver, type, use, remainder))
      for (const SchemeOutlives &bound : open.declared) {
        const auto shorter = use.regions.find(bound.shorter);
        if (shorter == use.regions.end() && bound.shorter != staticSchemeRegion)
          continue;
        const SchemeRegion to = bound.shorter == staticSchemeRegion
                                    ? staticSchemeRegion
                                    : shorter->second;
        if (isBound(to))
          continue;
        Suppliers longer;
        if (const auto *region = std::get_if<SchemeRegion>(&bound.longer)) {
          if (const auto from = use.regions.find(*region);
              from != use.regions.end() && !isBound(from->second))
            addBound(bounds, from->second, to);
          continue;
        }
        const auto from =
            use.types.find(std::get<GenericParameterId>(bound.longer));
        if (from == use.types.end())
          continue;
        freeTerms(from->second, longer);
        for (const SchemeRegion region : longer.regions)
          addBound(bounds, region, to);
        for (const GenericParameterId parameter : longer.parameters)
          addBound(bounds, parameter, to);
      }
  }
  for (const RegionType &argument : type.arguments)
    impliedBounds(argument, bounds);
}

void SemanticVisitor::Impl::RegionSchemes::writtenBounds(
    const std::optional<RequiresClause> &clause, const Frame &frame,
    std::vector<SchemeOutlives> &bounds) {
  using Relations = std::vector<std::pair<std::string, std::string>>;
  std::vector<Relations> alternatives =
      impl.declaredOutlivesAlternatives(clause);
  if (alternatives.empty())
    return;
  const auto reaches = [](const Relations &relations, const std::string &from,
                          const std::string &to) {
    std::set<std::string> reached{from};
    for (bool grew = true; grew;) {
      grew = false;
      for (const auto &[longer, shorter] : relations)
        if (reached.contains(longer))
          grew |= reached.insert(shorter).second;
    }
    return reached.contains(to) || reached.contains("static");
  };
  std::set<std::string> longer;
  std::set<std::string> shorter;
  for (const Relations &relations : alternatives)
    for (const auto &[from, to] : relations) {
      longer.insert(from);
      shorter.insert(to);
    }
  // Only what every alternative implies may be relied on.
  for (const std::string &from : longer)
    for (const std::string &to : shorter) {
      if (from == to || from == "static" ||
          !std::all_of(alternatives.begin(), alternatives.end(),
                       [&](const Relations &relations) {
                         return reaches(relations, from, to);
                       }))
        continue;
      const auto region =
          [&](const std::string &name) -> std::optional<SchemeRegion> {
        if (name == "static")
          return staticSchemeRegion;
        const auto found = frame.names.find(name);
        return found == frame.names.end() ? std::nullopt
                                          : std::optional(found->second);
      };
      const auto end = region(to);
      if (!end)
        throw Incomplete{"an 'outlives' clause names '" + to +
                         "', which is not a lifetime here"};
      if (const auto start = region(from)) {
        addBound(bounds, *start, *end);
        continue;
      }
      Token name;
      name.lexeme = from;
      name.kind = TokenKind::IDENTIFIER;
      const auto parameter = impl.resolveTypeParameter(NamePath(name));
      if (!parameter || !isParameter(*parameter))
        throw Incomplete{"an 'outlives' clause names '" + from +
                         "', which is not declared here"};
      addBound(bounds, parameter->genericParameterId, *end);
    }
}

// ---- Functions ------------------------------------------------------------

void SemanticVisitor::Impl::RegionSchemes::addLifetimes(
    const std::vector<GenericParameter> &parameters, Frame &frame) {
  for (const GenericParameter &parameter : parameters)
    frame.names[parameter.name.lexeme] = frame.add(
        {.kind = SchemeRegionKind::Declared, .name = parameter.name.lexeme});
}

// A member starts with its class's regions, under the same numbers.
auto SemanticVisitor::Impl::RegionSchemes::ownerFrame(RegionScheme &scheme,
                                                      ClassId owner) -> Frame {
  scheme.regions.assign(1,
                        {.kind = SchemeRegionKind::Static, .name = "static"});
  Frame frame;
  frame.declared = &scheme.declared;
  frame.add = [&scheme](SchemeRegionInfo info) {
    if (scheme.regions.size() >= maximumRegions)
      throw Incomplete{"it nests too many lifetimes"};
    scheme.regions.push_back(std::move(info));
    return static_cast<SchemeRegion>(scheme.regions.size() - 1);
  };
  frame.elide = [add = frame.add] { return add({}); };
  if (owner == 0)
    return frame;
  const RegionScheme &open = this->scheme({Kind::Class, owner});
  if (open.incomplete)
    throw Incomplete{"its class cannot be described: " + *open.incomplete};
  std::unordered_set<SchemeRegion> used;
  const std::function<void(const RegionType &)> visit =
      [&](const RegionType &type) {
        used.insert(type.regions.begin(), type.regions.end());
        used.insert(contentsOf(type.binder).regions.begin(),
                    contentsOf(type.binder).regions.end());
        for (const RegionType &argument : type.arguments)
          visit(argument);
      };
  visit(*open.receiver);
  SchemeRegion count = 0;
  for (const SchemeRegion region : used)
    count = std::max(count, region);
  for (SchemeRegion region = 1; region <= count; ++region) {
    SchemeRegionInfo info = open.regions[region];
    info.variance = RegionVariance::Unused;
    if (!info.name.empty())
      frame.names.emplace(info.name, region);
    scheme.regions.push_back(std::move(info));
  }
  frame.ownerNames = frame.names;
  for (const SchemeTypeParameter &parameter : open.typeParameters)
    scheme.typeParameters.push_back(
        {.id = parameter.id, .pack = parameter.pack});
  return frame;
}

void SemanticVisitor::Impl::RegionSchemes::describeParameters(
    const std::vector<Parameter> &written,
    const std::vector<SemanticType> &types, RegionScheme &scheme,
    Frame &frame) {
  if (written.size() != types.size())
    throw Incomplete{"its parameters differ from their types"};
  for (std::size_t index = 0; index < written.size(); ++index) {
    RegionType type = described(written[index].type, types[index], frame,
                                "parameter " + std::to_string(index + 1));
    type.packExpansion = written[index].pack.has_value();
    scheme.parameters.push_back(std::move(type));
  }
}

void SemanticVisitor::Impl::RegionSchemes::buildFunction(
    const FunctionInfo &function, RegionScheme &scheme) {
  if (function.declaration == nullptr)
    throw Incomplete{"it has no written signature"};
  const FunctionDecl &syntax = *function.declaration;
  Frame frame = ownerFrame(scheme, function.ownerClass);
  current = &scheme.regions;
  for (const GenericParameterInfo &parameter : function.genericParameters)
    if (!parameter.value)
      scheme.typeParameters.push_back(
          {.id = parameter.id, .pack = parameter.pack});
  const Scope scope(impl, function.sourceUnit, function.namespaceScope,
                    function.ownerClass, {&function.genericParameters});
  const RegisteredConformance *block =
      impl.enclosingConformance(function.namespaceScope);
  if (block != nullptr)
    addLifetimes(block->declaration->lifetimeParameters(), frame);
  addLifetimes(syntax.lifetimeParameters(), frame);

  std::optional<SchemeRegion> receiverRegion;
  if (function.ownerClass != 0 && !function.staticMember) {
    const RegionType &self =
        *this->scheme({Kind::Class, function.ownerClass}).receiver;
    if (syntax.receiverMutability() == ReceiverMutability::Consuming) {
      scheme.receiver = self;
    } else {
      receiverRegion = frame.add({.name = "this"});
      frame.names["this"] = *receiverRegion;
      RegionType receiver;
      receiver.erased = SemanticType::referenceTo(
          self.erased, receiverAllowsMutation(syntax.receiverMutability())
                           ? AccessMode::Mutable
                           : AccessMode::ReadOnly);
      receiver.regions.push_back(*receiverRegion);
      receiver.arguments.push_back(self);
      scheme.receiver = std::move(receiver);
    }
  }
  describeParameters(syntax.parameters(), function.parameterTypes, scheme,
                     frame);

  // An omitted result lifetime: the receiver's borrow, or the one input that
  // can supply it. Several inputs bound it together; none makes it `static`.
  std::optional<SchemeRegion> supplied;
  const RegionSource unwritten = frame.elide;
  const auto bounded = [&](const Suppliers &suppliers) -> SchemeRegion {
    if (suppliers.regions.empty() && suppliers.parameters.empty())
      return staticSchemeRegion;
    if (suppliers.regions.size() == 1 && suppliers.parameters.empty() &&
        !suppliers.repeated)
      return suppliers.regions.front();
    const SchemeRegion region = unwritten();
    for (const SchemeRegion longer : suppliers.regions)
      addBound(scheme.declared, longer, region);
    for (const GenericParameterId longer : suppliers.parameters)
      addBound(scheme.declared, longer, region);
    return region;
  };
  // What a task made of these inputs holds; of all of them without a list.
  const auto taskSuppliers = [&](const FunctionInfo::TaskInputs *tied) {
    Suppliers inputs;
    const auto add = [&](const RegionType &type) {
      freeTerms(type, inputs);
      std::unordered_set<SchemeRegion> own;
      collectRegions(type, own);
      inputs.repeated |= type.packExpansion && !own.empty();
    };
    if (scheme.receiver && (tied == nullptr || tied->receiver))
      add(*scheme.receiver);
    for (std::size_t index = 0; index < scheme.parameters.size(); ++index)
      if (tied == nullptr ||
          std::ranges::find(tied->parameters, index) != tied->parameters.end())
        add(scheme.parameters[index]);
    return inputs;
  };
  // The task of a function that is not async holds the inputs that its body
  // ties the task to, or all of them for a call that cannot know the body. The
  // body is checked against this choice.
  const bool relay = impl.relaysTask(function);
  frame.elide = [&]() -> SchemeRegion {
    if (supplied)
      return *supplied;
    if (relay)
      return *(supplied = bounded(taskSuppliers(
                   function.taskInputs ? &*function.taskInputs : nullptr)));
    if (receiverRegion)
      return *(supplied = receiverRegion);
    std::vector<const RegionType *> inputs;
    if (scheme.receiver) {
      inputs.push_back(&*scheme.receiver);
    } else {
      for (const RegionType &parameter : scheme.parameters)
        inputs.push_back(&parameter);
    }
    // Text never comes from a number or a flag, such as the position that a
    // scanner advances. The body is checked against this choice.
    if (isText(function.returnType)) {
      std::vector<const RegionType *> texts;
      std::ranges::copy_if(inputs, std::back_inserter(texts),
                           [](const RegionType *input) {
                             return !refersToNumber(input->erased);
                           });
      if (const Suppliers suppliers = resultSuppliers(texts);
          !suppliers.regions.empty() || !suppliers.parameters.empty())
        return *(supplied = bounded(suppliers));
    }
    return *(supplied = bounded(resultSuppliers(inputs)));
  };
  // A result type computed from an argument's can also hold what that
  // argument holds, as a callable's result does.
  frame.computed = [&](const std::vector<RegionType> &sources) {
    Suppliers suppliers;
    for (const RegionType &source : sources)
      freeTerms(source, suppliers);
    const SchemeRegion other = frame.elide();
    if (other != staticSchemeRegion)
      suppliers.regions.push_back(other);
    return bounded(suppliers);
  };
  // A static method has no object.
  std::optional<RegionType> self;
  if (scheme.receiver) {
    self = this->scheme({Kind::Class, function.ownerClass}).receiver;
    frame.self = &*self;
  }
  if (function.isAsync) {
    // The task holds everything the call was given.
    const Suppliers inputs = taskSuppliers(nullptr);
    RegionType task;
    task.erased = function.returnType;
    task.arguments.push_back(described(syntax.returnType(),
                                       function.asyncResultType(), frame,
                                       "the awaited result"));
    Frame call = frame;
    std::optional<SchemeRegion> region;
    call.elide = [&] {
      if (!region)
        region = bounded(inputs);
      return *region;
    };
    task.regions =
        ownRegions(Kind::Class, function.returnType.classId, {}, nullptr, call);
    scheme.result = std::move(task);
  } else if (syntax.returnType().name.last().kind == TokenKind::AUTO) {
    scheme.result = skeleton(function.returnType, frame);
  } else {
    scheme.result = described(syntax.returnType(), function.returnType, frame,
                              "the result");
  }
  // What outlives every loan its caller could check: a declared
  // `[[unborrowed]]` parameter, a thread's task and a released task's frame. A
  // frame that is adopted again was released, and only this says so of the `T`
  // that its caller chooses.
  std::vector<const RegionType *> unborrowed;
  for (const std::size_t index : syntax.unborrowedParameters())
    unborrowed.push_back(&scheme.parameters.at(index));
  if (function.intrinsic == IntrinsicKind::ThreadSpawn)
    unborrowed.push_back(&scheme.parameters.at(1));
  if (function.intrinsic == IntrinsicKind::AsyncTaskRelease)
    unborrowed.push_back(&scheme.parameters.at(0));
  if (function.intrinsic == IntrinsicKind::AsyncTaskAdopt)
    unborrowed.push_back(&*scheme.result);
  for (const RegionType *type : unborrowed) {
    Suppliers terms;
    freeTerms(*type, terms);
    for (const SchemeRegion region : terms.regions)
      addBound(scheme.declared, region, staticSchemeRegion);
    for (const GenericParameterId parameter : terms.parameters)
      addBound(scheme.declared, parameter, staticSchemeRegion);
  }
  if (block != nullptr)
    writtenBounds(block->declaration->requiresClause(), frame, scheme.declared);
  writtenBounds(syntax.requiresClause(), frame, scheme.declared);
  scheme.written = scheme.declared.size();
  if (scheme.receiver)
    impliedBounds(*scheme.receiver, scheme.declared);
  for (const RegionType &parameter : scheme.parameters)
    impliedBounds(parameter, scheme.declared);
  impliedBounds(*scheme.result, scheme.declared);
}

void SemanticVisitor::Impl::RegionSchemes::buildConstructor(
    ConstructorId id, RegionScheme &scheme) {
  if (constructors.empty())
    for (const ClassInfo &owner : impl.classes) {
      const auto add = [&](const std::optional<ConstructorInfo> &constructor) {
        if (constructor)
          constructors.emplace(constructor->id, &*constructor);
      };
      for (const ConstructorInfo &constructor : owner.constructors)
        constructors.emplace(constructor.id, &constructor);
      add(owner.designatedConstructor);
      add(owner.reversedDesignatedConstructor);
      add(owner.copyConstructor);
      add(owner.moveConstructor);
    }
  const auto found = constructors.find(id);
  if (found == constructors.end())
    throw Incomplete{"the constructor is unknown"};
  const ConstructorInfo &constructor = *found->second;
  const ClassInfo &owner = impl.classInfo(constructor.owner);
  Frame frame = ownerFrame(scheme, constructor.owner);
  current = &scheme.regions;
  const RegionScheme &open = this->scheme({Kind::Class, constructor.owner});
  scheme.receiver = open.receiver;
  if (constructor.kind != ConstructorKind::Ordinary) {
    // A copy or move is always generated, also where the program declares it as
    // `= default`: no body relates the two objects, so they have the same
    // lifetimes here.
    for (const SemanticType &type : constructor.parameterTypes) {
      RegionType source = *open.receiver;
      if (type.kind == SemanticType::Reference) {
        RegionType reference;
        reference.erased = SemanticType::referenceTo(source.erased);
        reference.regions.push_back(frame.elide());
        reference.arguments.push_back(std::move(source));
        source = std::move(reference);
      }
      if (!adoptErased(source, type))
        throw Incomplete{"a generated constructor reads another type"};
      scheme.parameters.push_back(std::move(source));
    }
  } else if (constructor.declaration != nullptr) {
    // Designated construction has a generated declaration with a body.
    for (const GenericParameterInfo &parameter : constructor.genericParameters)
      if (!parameter.value)
        scheme.typeParameters.push_back(
            {.id = parameter.id, .pack = parameter.pack});
    const Scope scope(impl, owner.sourceUnit, owner.namespaceScope,
                      constructor.owner, {&constructor.genericParameters});
    addLifetimes(constructor.declaration->lifetimeParameters(), frame);
    describeParameters(constructor.declaration->parameters(),
                       constructor.parameterTypes, scheme, frame);
    writtenBounds(constructor.declaration->requiresClause(), frame,
                  scheme.declared);
    scheme.written = scheme.declared.size();
  } else if (!constructor.parameterTypes.empty()) {
    throw Incomplete{"it has no written signature"};
  }
  impliedBounds(*scheme.receiver, scheme.declared);
  for (const RegionType &parameter : scheme.parameters)
    impliedBounds(parameter, scheme.declared);
}

void SemanticVisitor::Impl::RegionSchemes::buildDestructor(
    ClassId id, RegionScheme &scheme) {
  Frame frame = ownerFrame(scheme, id);
  current = &scheme.regions;
  const RegionScheme &open = this->scheme({Kind::Class, id});
  scheme.receiver = open.receiver;
  scheme.destructor = open.destructor;
  impliedBounds(*scheme.receiver, scheme.declared);
}

void SemanticVisitor::Impl::RegionSchemes::buildLambda(const LambdaInfo &lambda,
                                                       RegionScheme &scheme) {
  // Only an instance checks some lambdas. Their types then say everything,
  // because no lifetime is written.
  const Lambda *syntax = lambda.declaration;
  if (syntax == nullptr &&
      (lambda.writesLifetimes ||
       lambda.captures.size() != lambda.type.lambdaCaptureTypes().size()))
    throw Incomplete{"only an instance checks it, and it writes lifetimes"};
  // Lifetimes of the enclosing declaration stay visible.
  const FunctionInfo *enclosing =
      lambda.lexicalFunction == nullptr
          ? nullptr
          : impl.semanticModel.findFunction(*lambda.lexicalFunction);
  const ConstructorInfo *constructor =
      enclosing != nullptr || lambda.lexicalConstructor == nullptr
          ? nullptr
          : impl.semanticModel.findConstructor(*lambda.lexicalConstructor);
  const ClassId owner = lambda.ownerClass != 0 ? lambda.ownerClass
                        : enclosing != nullptr ? enclosing->ownerClass
                                               : 0;
  Frame frame = ownerFrame(scheme, owner);
  current = &scheme.regions;
  static const std::vector<GenericParameterInfo> none;
  const auto &parameters = enclosing != nullptr ? enclosing->genericParameters
                           : constructor != nullptr
                               ? constructor->genericParameters
                               : none;
  for (const GenericParameterInfo &parameter : parameters)
    if (!parameter.value)
      scheme.typeParameters.push_back(
          {.id = parameter.id, .pack = parameter.pack});
  if (enclosing != nullptr && enclosing->declaration != nullptr)
    addLifetimes(enclosing->declaration->lifetimeParameters(), frame);
  if (constructor != nullptr)
    addLifetimes(lambda.lexicalConstructor->lifetimeParameters(), frame);
  const Scope scope(impl,
                    enclosing != nullptr ? enclosing->sourceUnit
                    : owner != 0         ? impl.classInfo(owner).sourceUnit
                    : syntax != nullptr  ? impl.sourceUnitFor(syntax->bracket())
                                         : SourceUnitId{},
                    enclosing != nullptr ? enclosing->namespaceScope
                    : owner != 0         ? impl.classInfo(owner).namespaceScope
                    : lambda.place       ? lambda.place->namespaceScope
                                         : std::vector<std::string>{},
                    owner, {&parameters});

  RegionType self;
  self.erased = lambda.type;
  for (const LambdaCaptureInfo &capture : lambda.captures) {
    RegionType type = skeleton(capture.type, frame);
    self.arguments.push_back(type);
    if (isBorrowingCapture(capture.mode) &&
        type.erased.kind != SemanticType::Reference)
      throw Incomplete{"a borrowing capture is not a reference"};
    scheme.members.push_back({.kind = SchemeMember::Kind::Field,
                              .selection = capture.bindingSymbol,
                              .element = scheme.members.size(),
                              .type = std::move(type)});
  }
  const std::size_t firstCall = scheme.regions.size();

  // A type the context deduces has no written lifetimes.
  const auto readable = [](const TypeRef &type) {
    return type.name.last().kind != TokenKind::AUTO;
  };
  if (syntax == nullptr) {
    for (const SemanticType &type : lambda.parameterTypes)
      scheme.parameters.push_back(skeleton(type, frame));
  } else if (syntax->parameters().size() == lambda.parameterTypes.size()) {
    for (std::size_t index = 0; index < syntax->parameters().size(); ++index) {
      const Parameter &parameter = syntax->parameters()[index];
      RegionType type =
          readable(parameter.type)
              ? describedOrErased(parameter.type, lambda.parameterTypes[index],
                                  frame,
                                  "parameter " + std::to_string(index + 1))
              : skeleton(lambda.parameterTypes[index], frame);
      type.packExpansion = parameter.pack.has_value();
      scheme.parameters.push_back(std::move(type));
    }
  } else {
    throw Incomplete{"its parameters differ from their types"};
  }
  const SchemeRegion closure = frame.add({.name = "this"});

  std::optional<SchemeRegion> supplied;
  const RegionSource unwritten = frame.elide;
  const auto bounded = [&](Suppliers suppliers) -> SchemeRegion {
    if (suppliers.regions.empty() && suppliers.parameters.empty())
      return staticSchemeRegion;
    if (suppliers.regions.size() == 1 && suppliers.parameters.empty() &&
        !suppliers.repeated)
      return suppliers.regions.front();
    const SchemeRegion region = unwritten();
    for (const SchemeRegion longer : suppliers.regions)
      addBound(scheme.declared, longer, region);
    for (const GenericParameterId longer : suppliers.parameters)
      addBound(scheme.declared, longer, region);
    return region;
  };
  frame.elide = [&]() -> SchemeRegion {
    if (supplied)
      return *supplied;
    std::vector<const RegionType *> inputs;
    for (const RegionType &parameter : scheme.parameters)
      inputs.push_back(&parameter);
    Suppliers suppliers = resultSuppliers(inputs);
    // A result can also come from a capture, and a reference from the closure
    // itself if that owns the capture. The body says which of them it is.
    for (const SchemeMember &capture : scheme.members)
      freeTerms(capture.type, suppliers);
    if (lambda.returnType.kind == SemanticType::Reference &&
        std::ranges::any_of(lambda.captures,
                            [](const LambdaCaptureInfo &capture) {
                              return !isBorrowingCapture(capture.mode);
                            }))
      suppliers.regions.push_back(closure);
    return *(supplied = bounded(std::move(suppliers)));
  };
  if (lambda.async) {
    Suppliers inputs;
    inputs.regions.push_back(closure);
    for (const RegionType &parameter : scheme.parameters)
      freeTerms(parameter, inputs);
    RegionType task;
    task.erased = lambda.returnType;
    if (task.erased.arguments.size() != 1)
      throw Incomplete{"its task has no result type"};
    task.arguments.push_back(
        syntax == nullptr || syntax->infersReturnType()
            ? skeleton(task.erased.arguments.front(), frame)
            : describedOrErased(syntax->returnType(),
                                task.erased.arguments.front(), frame,
                                "the awaited result"));
    Frame call = frame;
    std::optional<SchemeRegion> region;
    call.elide = [&] {
      if (!region)
        region = bounded(inputs);
      return *region;
    };
    task.regions =
        ownRegions(Kind::Class, task.erased.classId, {}, nullptr, call);
    if (task.regions.size() != 1)
      throw Incomplete{"its task does not have one lifetime"};
    scheme.task = task.regions.front();
    scheme.result = std::move(task);
  } else if (syntax == nullptr || syntax->infersReturnType() ||
             !readable(syntax->returnType())) {
    scheme.result = skeleton(lambda.returnType, frame);
  } else {
    scheme.result = describedOrErased(syntax->returnType(), lambda.returnType,
                                      frame, "the result");
  }

  // The closure's own type states its call as a signature does, with regions
  // of its own.
  std::vector<RegionType> call;
  call.push_back(*scheme.result);
  call.insert(call.end(), scheme.parameters.begin(), scheme.parameters.end());
  std::unordered_map<SchemeRegion, SchemeRegion> bound;
  const std::size_t lastCall = scheme.regions.size();
  const auto map = [&](SchemeRegion region) {
    if (region < firstCall || region >= lastCall)
      return region;
    auto [position, added] = bound.emplace(region, 0);
    if (added) {
      position->second = frame.add({.kind = SchemeRegionKind::Bound,
                                    .name = region == closure ? "this" : ""});
      contentsOf(self.binder).regions.push_back(position->second);
    }
    return position->second;
  };
  const auto rebind = [&](RegionType &type) {
    // A nested signature keeps binding its own.
    std::unordered_set<SchemeRegion> nested;
    const std::function<void(const RegionType &)> visit =
        [&](const RegionType &part) {
          nested.insert(contentsOf(part.binder).regions.begin(),
                        contentsOf(part.binder).regions.end());
          for (const RegionType &next : part.arguments)
            visit(next);
        };
    visit(type);
    visitRegions(type, [&](SchemeRegion &region) {
      if (!nested.contains(region))
        region = map(region);
    });
  };
  for (RegionType &type : call)
    rebind(type);
  for (const SchemeOutlives &bound : scheme.declared) {
    SchemeOutlives mapped = bound;
    if (auto *region = std::get_if<SchemeRegion>(&mapped.longer))
      *region = map(*region);
    mapped.shorter = map(mapped.shorter);
    contentsOf(self.binder).bounds.push_back(std::move(mapped));
  }
  self.arguments.insert(self.arguments.begin(),
                        std::make_move_iterator(call.begin()),
                        std::make_move_iterator(call.end()));
  if (!adoptErased(self, lambda.type))
    throw Incomplete{"its type was read differently"};
  RegionType receiver;
  receiver.erased = SemanticType::referenceTo(
      self.erased, lambda.capability == CallableInvocationCapability::Read
                       ? AccessMode::ReadOnly
                       : AccessMode::Mutable);
  receiver.regions.push_back(closure);
  receiver.arguments.push_back(std::move(self));
  scheme.receiver = std::move(receiver);
  impliedBounds(*scheme.receiver, scheme.declared);
  for (const SchemeMember &capture : scheme.members)
    impliedBounds(capture.type, scheme.declared);
  for (const RegionType &parameter : scheme.parameters)
    impliedBounds(parameter, scheme.declared);
  impliedBounds(*scheme.result, scheme.declared);
}

void SemanticVisitor::Impl::RegionSchemes::buildVariable(SymbolId id,
                                                         RegionScheme &scheme) {
  const SymbolRecord *symbol = impl.semanticModel.database().findSymbol(id);
  if (symbol == nullptr)
    throw Incomplete{"the variable is unknown"};
  // Whatever a global holds counts as `static`, and so does a constant with a
  // name in an enum, which has storage of its own. A local is described where
  // its function is, so nobody may take it for one.
  if (symbol->kind != SymbolKind::Enumerator &&
      !impl.isPersistentStorageSymbol(id))
    throw Incomplete{"it is a local variable"};
  Frame frame = ownerFrame(scheme, 0);
  current = &scheme.regions;
  frame.elide = [] { return staticSchemeRegion; };
  scheme.variable = skeleton(symbol->type, frame);
}

// ---- Classes and enums ----------------------------------------------------

void SemanticVisitor::Impl::RegionSchemes::mentioned(const SemanticType &type,
                                                     Mentions &mentions,
                                                     bool perCall) const {
  std::set<Key> &keys = perCall ? mentions.perCall : mentions.held;
  if (type.kind == SemanticType::Class && type.classId != 0)
    keys.emplace(Kind::Class, type.classId);
  if (type.kind == SemanticType::Enum && type.enumId != 0)
    keys.emplace(Kind::Enum, type.enumId);
  // The first argument of a signature is its result, which a callable may take
  // from what it holds.
  const bool signature = type.kind == SemanticType::FunctionSignature ||
                         type.kind == SemanticType::NativeFunction;
  for (std::size_t index = 0; index < type.arguments.size(); ++index)
    mentioned(type.arguments[index], mentions,
              perCall || (signature && index != 0));
}

auto SemanticVisitor::Impl::RegionSchemes::memberTypes(Key key) const
    -> Mentions {
  Mentions mentions;
  if (key.first == Kind::Class) {
    if (const auto *info = impl.semanticModel.findClassType(key.second)) {
      for (const auto &base : info->bases)
        mentioned(base.type, mentions);
      for (const auto &field : info->fields)
        mentioned(field.type, mentions);
    }
  } else if (const auto *info = impl.semanticModel.findEnumType(key.second)) {
    for (const auto &variant : info->enumerators)
      for (const SemanticType &payload : variant.payloadTypes)
        mentioned(payload, mentions);
  }
  return mentions;
}

// The strongly connected component of `root` among the declarations its
// members mention. Others are built on their own when they are needed.
auto SemanticVisitor::Impl::RegionSchemes::component(Key root)
    -> std::set<Key> {
  std::map<Key, std::set<Key>> edges;
  std::vector<Key> pending{root};
  while (!pending.empty()) {
    const Key key = pending.back();
    pending.pop_back();
    if (edges.contains(key) || schemes.contains(key))
      continue;
    Mentions mentions = memberTypes(key);
    edges[key] = std::move(mentions.held);
    edges[key].merge(mentions.perCall);
    for (const Key &next : edges[key])
      pending.push_back(next);
  }
  // The component is what root reaches and is reached from.
  std::map<Key, std::vector<Key>> reversed;
  for (const auto &[from, targets] : edges)
    for (const Key &to : targets)
      reversed[to].push_back(from);
  std::set<Key> component{root};
  pending.push_back(root);
  while (!pending.empty()) {
    const Key key = pending.back();
    pending.pop_back();
    for (const Key &from : reversed[key])
      if (component.insert(from).second)
        pending.push_back(from);
  }
  return component;
}

auto SemanticVisitor::Impl::RegionSchemes::lifetimesOf(Key key) const
    -> std::vector<GenericParameter> {
  return key.first == Kind::Class
             ? impl.classInfo(key.second).declaration->lifetimeParameters()
             : impl.enums[key.second - 1].declaration->lifetimeParameters();
}

auto SemanticVisitor::Impl::RegionSchemes::openType(Key key, Nominal &nominal,
                                                    Frame &frame)
    -> RegionType {
  RegionType open;
  const bool isClass = key.first == Kind::Class;
  for (std::size_t index = 0; index < nominal.declared; ++index)
    open.regions.push_back(static_cast<SchemeRegion>(index + 1));
  open.regions.push_back(allSharedRegions);
  const auto &parameters = parametersOf(key);
  if (isClass) {
    open.erased = impl.openClassType(key.second);
    const auto &patterns =
        impl.classInfo(key.second).declaration->genericArgumentPatterns();
    if (!patterns.empty()) {
      Frame inner = frame;
      inner.pattern = true;
      inner.elide = [&] { return frame.add({}); };
      for (const TypeRef &pattern : patterns)
        open.arguments.push_back(describe(pattern, inner));
      frame.names = std::move(inner.names);
      if (parameters.empty()) {
        ExactPattern exact{.types = open.arguments};
        std::unordered_set<SchemeRegion> seen{staticSchemeRegion};
        const std::function<void(const RegionType &)> visit =
            [&](const RegionType &type) {
              seen.insert(contentsOf(type.binder).regions.begin(),
                          contentsOf(type.binder).regions.end());
              for (const SchemeRegion region : type.regions)
                if (seen.insert(region).second)
                  exact.regions.push_back(region);
              for (const RegionType &argument : type.arguments)
                visit(argument);
            };
        for (const RegionType &type : exact.types)
          visit(type);
        open.regions.insert(open.regions.end(), exact.regions.begin(),
                            exact.regions.end());
        exactPatterns[key.second] = std::move(exact);
      }
      if (!adoptErased(open, SemanticType(open.erased)))
        throw Incomplete{"its argument patterns were read differently"};
      return open;
    }
    if (impl.classInfo(key.second).exactSpecializationPrimary != 0)
      return open;
  }
  std::vector<SemanticType> arguments;
  std::vector<CompileTimeValue> values;
  for (const GenericParameterInfo &parameter : parameters) {
    if (parameter.value) {
      values.push_back(CompileTimeValue::parameter(parameter.id));
      continue;
    }
    RegionType argument;
    argument.erased = parameter.pack
                          ? SemanticType::typePack(parameter.id)
                          : SemanticType::typeParameter(parameter.id);
    argument.packExpansion = parameter.pack;
    arguments.push_back(argument.erased);
    open.arguments.push_back(std::move(argument));
  }
  if (!isClass)
    open.erased = SemanticType::enumType(key.second, std::move(arguments),
                                         std::move(values));
  if (!adoptErased(open, SemanticType(open.erased)))
    throw Incomplete{"its parameters were read differently"};
  return open;
}

// Gives each member its part. A group is one part unless a callable's
// parameter names a member.
void SemanticVisitor::Impl::RegionSchemes::divide(Group &group) const {
  std::map<Key, std::set<Key>> holds;
  for (const auto &[key, nominal] : group.members) {
    Mentions mentions = memberTypes(key);
    holds[key] = std::move(mentions.held);
    group.counting |= std::any_of(
        mentions.perCall.begin(), mentions.perCall.end(),
        [&](const Key named) { return group.members.contains(named); });
  }
  if (!group.counting) {
    group.slots.resize(1);
    return;
  }
  std::map<Key, std::set<Key>> reaches;
  for (const auto &[key, nominal] : group.members) {
    std::vector<Key> pending{key};
    while (!pending.empty()) {
      const Key from = pending.back();
      pending.pop_back();
      for (const Key &next : holds[from])
        if (group.members.contains(next) && reaches[key].insert(next).second)
          pending.push_back(next);
    }
    reaches[key].insert(key);
  }
  // What a member holds reaches less than the member itself, unless they hold
  // each other and are one part.
  std::vector<Key> order;
  for (const auto &[key, reached] : reaches)
    order.push_back(key);
  std::stable_sort(order.begin(), order.end(), [&](Key left, Key right) {
    return reaches[left].size() < reaches[right].size();
  });
  std::set<Key> placed;
  for (const Key &key : order) {
    if (placed.contains(key))
      continue;
    for (const Key &other : reaches[key])
      if (reaches[other].contains(key)) {
        group.members[other].part = group.slots.size();
        placed.insert(other);
      }
    group.slots.push_back(0);
  }
}

void SemanticVisitor::Impl::RegionSchemes::openNominal(Key key,
                                                       Nominal &nominal,
                                                       Group &group) {
  RegionScheme &scheme = *nominal.scheme;
  const bool isClass = key.first == Kind::Class;
  Frame &frame = nominal.frame;
  frame.declared = &scheme.declared;
  frame.add = [&nominal](SchemeRegionInfo info) {
    if (nominal.extra.size() >= maximumRegions)
      throw Incomplete{"it nests too many lifetimes"};
    nominal.extra.push_back(std::move(info));
    return static_cast<SchemeRegion>(privateRegion |
                                     (nominal.extra.size() - 1));
  };
  frame.elide = [&group, part = nominal.part] {
    if (group.found[part] >= maximumRegions)
      throw Incomplete{"it nests too many lifetimes"};
    return static_cast<SchemeRegion>(sharedRegion | group.found[part]++);
  };
  const auto lifetimes = lifetimesOf(key);
  for (std::size_t index = 0; index < lifetimes.size(); ++index)
    frame.names[lifetimes[index].name.lexeme] =
        static_cast<SchemeRegion>(index + 1);
  const auto &parameters = parametersOf(key);
  for (const GenericParameterInfo &parameter : parameters)
    if (!parameter.value)
      scheme.typeParameters.push_back(
          {.id = parameter.id, .pack = parameter.pack});
  if (isClass) {
    const ClassInfo &info = impl.classInfo(key.second);
    const Scope scope(impl, info.sourceUnit, info.namespaceScope, key.second,
                      {});
    scheme.receiver = openType(key, nominal, frame);
    frame.ownerNames = frame.names;
    return;
  }
  const EnumInfo &info = impl.enums[key.second - 1];
  const Scope scope(impl, info.sourceUnit, info.namespaceScope, 0,
                    {&info.genericParameters});
  scheme.receiver = openType(key, nominal, frame);
}

void SemanticVisitor::Impl::RegionSchemes::describeMembers(Key key,
                                                           Nominal &nominal) {
  RegionScheme &scheme = *nominal.scheme;
  Frame &frame = nominal.frame;
  if (key.first == Kind::Class) {
    const ClassInfo &info = impl.classInfo(key.second);
    const Scope scope(impl, info.sourceUnit, info.namespaceScope, key.second,
                      {});
    const CapabilityUse use = capabilityUse(info.compilerCapability);
    for (SchemeTypeParameter &parameter : scheme.typeParameters) {
      parameter.variance = use.variance;
      parameter.held = use.held;
    }
    scheme.storesNothing = storesNothing(key.second);
    scheme.describesType = describesType(info.compilerType) &&
                           info.fields.empty() && info.bases.empty() &&
                           info.staticFields.empty();
    // Destroying a task destroys the variables of its body, which can use all
    // that the task borrows. The other types of the compiler only destroy what
    // they hold.
    const bool task =
        info.compilerCapability == CompilerCapabilityTypeKind::AsyncTask;
    scheme.destructor = {
        .written =
            use.destroyed || (info.destructor.has_value() &&
                              info.destructor->declaration != nullptr &&
                              info.destructor->declaration->body() != nullptr),
        .unobserved = info.unobservedDrop || (use.destroyed && !task)};
    const ClassTypeInfo *published =
        impl.semanticModel.findClassType(key.second);
    if (published == nullptr)
      throw Incomplete{"its members are unknown"};
    for (std::size_t index = 0; index < published->bases.size(); ++index) {
      const ClassBaseTypeInfo &base = published->bases[index];
      if (base.syntax == nullptr)
        throw Incomplete{"a base has no written type"};
      scheme.members.push_back(
          {.kind = SchemeMember::Kind::Base,
           .selection = index,
           .type = described(base.syntax->type, base.type, frame,
                             "base " + std::to_string(index + 1))});
    }
    for (const ClassFieldTypeInfo &field : published->fields) {
      const BindingInfo *binding =
          impl.semanticModel.findBinding(*field.declaration);
      const SemanticType &type =
          field.type == SemanticType::Unknown && binding != nullptr
              ? binding->type
              : field.type;
      scheme.members.push_back(
          {.kind = SchemeMember::Kind::Field,
           .selection = binding == nullptr ? 0 : binding->symbol,
           .type =
               described(field.declaration->type(), type, frame,
                         "field '" + field.declaration->name().lexeme + "'")});
    }
    return;
  }
  const EnumInfo &info = impl.enums[key.second - 1];
  const Scope scope(impl, info.sourceUnit, info.namespaceScope, 0,
                    {&info.genericParameters});
  const EnumTypeInfo *published = impl.semanticModel.findEnumType(key.second);
  if (published == nullptr)
    throw Incomplete{"its payloads are unknown"};
  for (const EnumeratorInfo &variant : published->enumerators)
    for (std::size_t index = 0; index < variant.payloadTypes.size(); ++index)
      scheme.members.push_back(
          {.kind = SchemeMember::Kind::Payload,
           .selection = variant.variantIndex,
           .element = index,
           .type = described(variant.declaration->payload[index].type,
                             variant.payloadTypes[index], frame,
                             "payload " + std::to_string(index + 1) + " of '" +
                                 variant.declaration->name.lexeme + "'")});
}

void SemanticVisitor::Impl::RegionSchemes::buildNominals(Key root) {
  Group group;
  for (const Key &key : component(root)) {
    schemes[key] = std::make_unique<RegionScheme>();
    group.members[key] = {};
  }
  divide(group);
  const bool counted = group.counting;
  const auto describeAll = [&] {
    group.found.assign(group.slots.size(), 0);
    for (auto &[key, nominal] : group.members) {
      RegionScheme &scheme = *schemes[key];
      scheme = RegionScheme{.owner = {key.first, key.second}};
      nominal = {.scheme = &scheme,
                 .part = nominal.part,
                 .declared = lifetimesOf(key).size()};
    }
    for (std::size_t part = 0; part < group.slots.size(); ++part) {
      group.describing = part;
      for (auto &[key, nominal] : group.members)
        if (nominal.part == part)
          openNominal(key, nominal, group);
      for (auto &[key, nominal] : group.members)
        if (nominal.part == part)
          describeMembers(key, nominal);
      if (group.counting)
        group.slots[part] = group.found[part];
      else if (counted && group.slots[part] != group.found[part])
        throw Incomplete{"its lifetimes were counted differently"};
    }
  };
  building.push_back(&group);
  const auto *before = std::exchange(current, nullptr);
  std::optional<std::string> failure;
  try {
    if (group.counting) {
      describeAll();
      group.counting = false;
    }
    describeAll();
  } catch (const Incomplete &incomplete) {
    failure = incomplete.reason;
  }
  building.pop_back();
  current = before;
  std::vector<RegionScheme *> built;
  for (auto &[key, nominal] : group.members) {
    RegionScheme &scheme = *nominal.scheme;
    built.push_back(&scheme);
    if (failure) {
      scheme = RegionScheme{.owner = scheme.owner, .incomplete = failure};
      continue;
    }
    // Final numbers: static, declared, shared slots, then the regions of the
    // argument patterns and of signatures.
    const std::size_t shared = group.found[nominal.part];
    scheme.regions.push_back(
        {.kind = SchemeRegionKind::Static, .name = "static"});
    for (const GenericParameter &parameter : lifetimesOf(key))
      scheme.regions.push_back(
          {.kind = SchemeRegionKind::Declared, .name = parameter.name.lexeme});
    const auto firstShared = static_cast<SchemeRegion>(scheme.regions.size());
    scheme.regions.resize(scheme.regions.size() + shared);
    const auto firstExtra = static_cast<SchemeRegion>(scheme.regions.size());
    scheme.regions.insert(scheme.regions.end(), nominal.extra.begin(),
                          nominal.extra.end());
    const auto number = [&](SchemeRegion region) {
      return (region & privateRegion) != 0
                 ? firstExtra + (region & ~privateRegion)
             : (region & sharedRegion) != 0
                 ? firstShared + (region & ~sharedRegion)
                 : region;
    };
    const std::function<void(RegionType &)> renumber = [&](RegionType &type) {
      std::vector<SchemeRegion> regions;
      for (const SchemeRegion region : type.regions) {
        if (region != allSharedRegions) {
          regions.push_back(number(region));
          continue;
        }
        for (std::size_t index = 0; index < shared; ++index)
          regions.push_back(firstShared + static_cast<SchemeRegion>(index));
      }
      type.regions = std::move(regions);
      for (SchemeRegion &region : contentsOf(type.binder).regions)
        region = number(region);
      std::vector<SchemeOutlives> bounds;
      for (const SchemeOutlives &bound : contentsOf(type.binder).bounds) {
        const auto *region = std::get_if<SchemeRegion>(&bound.longer);
        if (region == nullptr) {
          bounds.push_back({bound.longer, number(bound.shorter)});
        } else if (*region != allSharedRegions) {
          bounds.push_back({number(*region), number(bound.shorter)});
        } else {
          for (std::size_t index = 0; index < shared; ++index)
            bounds.push_back({firstShared + static_cast<SchemeRegion>(index),
                              number(bound.shorter)});
        }
      }
      contentsOf(type.binder).bounds = std::move(bounds);
      for (RegionType &argument : type.arguments)
        renumber(argument);
    };
    renumber(*scheme.receiver);
    if (const auto pattern = exactPatterns.find(key.second);
        key.first == Kind::Class && pattern != exactPatterns.end()) {
      for (RegionType &type : pattern->second.types)
        renumber(type);
      for (SchemeRegion &region : pattern->second.regions)
        region = number(region);
    }
    for (SchemeMember &member : scheme.members)
      renumber(member.type);
    for (SchemeOutlives &bound : scheme.declared) {
      if (auto *region = std::get_if<SchemeRegion>(&bound.longer))
        *region = number(*region);
      bound.shorter = number(bound.shorter);
    }
  }
  if (failure)
    return;
  solveVariance(built);
  // Bounds only grow and relate finitely many terms.
  for (bool changed = true; changed;) {
    changed = false;
    for (RegionScheme *scheme : built) {
      const auto *outer = std::exchange(current, &scheme->regions);
      const std::size_t count = scheme->declared.size();
      std::vector<SchemeOutlives> bounds = scheme->declared;
      for (const SchemeMember &member : scheme->members)
        impliedBounds(member.type, bounds);
      scheme->declared = std::move(bounds);
      changed |= scheme->declared.size() != count;
      current = outer;
    }
  }
}

// ---- Variance -------------------------------------------------------------

// The language has no static storage that depends on a type parameter: a static
// member of a generic class (GTI-S2039), a static local in a generic body
// (GTI-S2057) and a generic global are all refused. Whoever adds one must make
// it count here. Also refused are a member type reached through a type
// parameter and a class nested in a generic one. If either is ever allowed, it
// is a type computed from an argument that may not change. Another definition
// of the class for some arguments may store something, so a class that has one
// is not counted. Nor is a type that the compiler computes from its arguments:
// it stands for another type.
bool SemanticVisitor::Impl::RegionSchemes::storesNothing(ClassId id) const {
  const ClassInfo &info = impl.classInfo(id);
  return info.compilerCapability == CompilerCapabilityTypeKind::None &&
         info.compilerType == CompilerTypeKind::None && info.fields.empty() &&
         info.bases.empty() && info.staticFields.empty() && !info.polymorphic &&
         !info.cOpaqueHandle && !info.hasExactSpecializations &&
         info.definitionFamilyMembers.empty();
}

bool SemanticVisitor::Impl::RegionSchemes::describesType(
    CompilerTypeKind kind) {
  switch (kind) {
  case CompilerTypeKind::MetaList:
  case CompilerTypeKind::MetaFieldList:
  case CompilerTypeKind::MetaEnumeratorList:
  case CompilerTypeKind::MetaPayloadList:
  case CompilerTypeKind::MetaBaseList:
  case CompilerTypeKind::MetaMethodList:
  case CompilerTypeKind::MetaOperatorList:
  case CompilerTypeKind::MetaLookupMethodList:
  case CompilerTypeKind::MetaLookupOperatorList:
  case CompilerTypeKind::MetaParameterList:
  case CompilerTypeKind::MetaConstructorList:
  case CompilerTypeKind::MetaConstructorParameterList:
  case CompilerTypeKind::MetaType:
  case CompilerTypeKind::MetaField:
  case CompilerTypeKind::MetaEnumerator:
  case CompilerTypeKind::MetaPayloadField:
  case CompilerTypeKind::MetaMethod:
  case CompilerTypeKind::MetaParameter:
  case CompilerTypeKind::MetaConstructor:
  case CompilerTypeKind::MetaConstructorParameter:
    return true;
  default:
    return false;
  }
}

// The library's two owners of untyped element storage (LC-4): `raw_buffer`
// under the sequences, `sparse_slots` under the hash tables, pools and arenas.
// Only the owner reaches its elements, and it hands out a writable one only
// through a `mut` borrow of itself. So its element pointer counts as the
// elements would, not as a pointer that others may write through. They stay
// held: destroying the owner destroys them.
bool SemanticVisitor::Impl::RegionSchemes::ownsPointees(
    const RegionScheme &scheme) const {
  if (scheme.owner.kind != Kind::Class)
    return false;
  const ClassInfo &info = impl.classInfo(scheme.owner.id);
  return impl.isStorageLibraryUnit(info.sourceUnit) &&
         info.namespaceScope == std::vector<std::string>{"gti_internal"} &&
         std::find(elementStorageClasses.begin(), elementStorageClasses.end(),
                   info.name.lexeme) != elementStorageClasses.end();
}

void SemanticVisitor::Impl::RegionSchemes::solveVariance(
    const std::vector<RegionScheme *> &schemes) {
  // An override keeps the lifetimes its object was created with, in storage
  // this class does not see, and is still called through this class. So
  // nothing the class names may change once a method is virtual.
  for (RegionScheme *scheme : schemes) {
    if (scheme->owner.kind != Kind::Class)
      continue;
    const ClassTypeInfo *info =
        impl.semanticModel.findClassType(scheme->owner.id);
    if (info == nullptr || !info->polymorphic)
      continue;
    for (SchemeRegionInfo &region : scheme->regions)
      if (region.kind == SchemeRegionKind::Declared)
        region.variance = RegionVariance::Invariant;
    for (SchemeTypeParameter &parameter : scheme->typeParameters)
      parameter.variance = RegionVariance::Invariant;
  }
  // A specialization such as C<R(A...)> names R and A in a callable
  // signature even when the fields use them only through an erased target.
  // This records occurrence, not permission to forget storage: `held`,
  // polymorphic targets and mutable paths are checked separately.
  for (RegionScheme *scheme : schemes) {
    const std::function<void(const RegionType &, bool)> mentions =
        [&](const RegionType &type, bool signature) {
          if (type.erased.isAssociatedTypeProjection())
            return;
          if (signature && isParameter(type.erased))
            for (SchemeTypeParameter &parameter : scheme->typeParameters)
              if (parameter.id == type.erased.genericParameterId)
                parameter.signature = true;
          signature |= type.erased.kind == SemanticType::FunctionSignature ||
                       type.erased.kind == SemanticType::NativeFunction;
          for (const RegionType &argument : type.arguments)
            mentions(argument, signature);
        };
    if (scheme->receiver)
      mentions(*scheme->receiver, false);
  }
  const auto solve = [&] {
    for (bool changed = true; changed;) {
      changed = false;
      for (RegionScheme *scheme : schemes) {
        const bool owns = ownsPointees(*scheme);
        for (const SchemeMember &member : scheme->members)
          visitVariance(owns && member.type.erased.kind ==
                                    SemanticType::RawPointer
                            ? member.type.arguments.front()
                            : member.type,
                        RegionVariance::Covariant, true, *scheme, changed);
      }
    }
  };
  // While the group is solved, a slot without a use yet adds nothing. One
  // that never gets a use allows no change (LC-4), and neither does a type
  // argument put there.
  solving = schemes;
  solve();
  solving.clear();
  solve();
}

void SemanticVisitor::Impl::RegionSchemes::visitVariance(
    const RegionType &type, RegionVariance variance, bool held,
    RegionScheme &scheme, bool &changed, bool signature) {
  const auto use = [&](SchemeRegion region, RegionVariance at) {
    RegionVariance &recorded = scheme.regions[region].variance;
    const RegionVariance joined = joinRegionVariance(recorded, at);
    changed |= joined != recorded;
    recorded = joined;
  };
  const auto nested = [&](RegionVariance at) {
    for (const RegionType &argument : type.arguments)
      visitVariance(argument, at, held, scheme, changed, signature);
  };
  constexpr RegionVariance fixed = RegionVariance::Invariant;
  switch (type.erased.kind) {
  case SemanticType::Unknown:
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
  case SemanticType::NullPtr:
  case SemanticType::TypeName:
  case SemanticType::Function:
  case SemanticType::FunctionItem:
    return;
  case SemanticType::StringView:
  case SemanticType::CString:
    use(type.regions.front(), variance);
    return;
  case SemanticType::Reference:
    use(type.regions.front(), variance);
    nested(compose(variance, type.erased.referenceAccess == AccessMode::Mutable
                                 ? fixed
                                 : RegionVariance::Covariant));
    return;
  case SemanticType::RawPointer:
    nested(compose(variance, type.erased.pointerAccess == AccessMode::Mutable
                                 ? fixed
                                 : RegionVariance::Covariant));
    return;
  case SemanticType::Array:
  case SemanticType::UniqueOwner:
    nested(variance);
    return;
  case SemanticType::SharedPointer:
    nested(compose(variance, fixed));
    return;
  case SemanticType::TypeParameter:
  case SemanticType::TypePack: {
    if (!isParameter(type.erased)) {
      // How an associated type uses its arguments is unknown.
      nested(type.erased.isAssociatedTypeProjection() ? compose(variance, fixed)
                                                      : variance);
      return;
    }
    for (SchemeTypeParameter &parameter : scheme.typeParameters)
      if (parameter.id == type.erased.genericParameterId) {
        const RegionVariance joined =
            joinRegionVariance(parameter.variance, variance);
        const bool keeps =
            parameter.held || (held && variance != RegionVariance::Unused);
        const bool mentioned =
            parameter.signature ||
            (signature && variance != RegionVariance::Unused);
        changed |= joined != parameter.variance || keeps != parameter.held ||
                   mentioned != parameter.signature;
        parameter.variance = joined;
        parameter.held = keeps;
        parameter.signature = mentioned;
      }
    return;
  }
  case SemanticType::NativeFunction:
  case SemanticType::FunctionSignature:
  case SemanticType::Lambda:
    for (std::size_t index = 0; index < type.arguments.size(); ++index) {
      const bool captured = type.erased.kind == SemanticType::Lambda &&
                            index > type.erased.lambdaParameterCount;
      visitVariance(type.arguments[index],
                    index == 0 || captured ? variance : flip(variance),
                    held && captured, scheme, changed, signature || !captured);
    }
    for (const SchemeRegion region : type.regions)
      use(region, variance);
    return;
  case SemanticType::Class:
  case SemanticType::Enum:
    break;
  }
  const bool isClass = type.erased.kind == SemanticType::Class;
  const RegionScheme &open =
      this->scheme({isClass ? Kind::Class : Kind::Enum,
                    isClass ? type.erased.classId : type.erased.enumId});
  RegionSubstitution bound;
  RegionBindingRemainder remainder;
  if (!open.receiver ||
      !bindRegionType(*open.receiver, type, bound, remainder) ||
      !remainder.differing.empty()) {
    // Nothing is known about the use, so nothing may change through it.
    for (const SchemeRegion region : type.regions)
      use(region, fixed);
    nested(fixed);
    return;
  }
  const bool settled =
      std::none_of(solving.begin(), solving.end(),
                   [&](const RegionScheme *other) { return other == &open; });
  const auto at = [&](RegionVariance inner) {
    return compose(variance, settled && inner == RegionVariance::Unused
                                 ? RegionVariance::Invariant
                                 : inner);
  };
  // A copy: the scheme in hand may be the one being solved.
  const std::vector<SchemeRegionInfo> regions = open.regions;
  const std::vector<SchemeTypeParameter> parameters = open.typeParameters;
  for (const auto &[from, to] : bound.regions)
    use(to, at(regions[from].variance));
  for (const SchemeTypeParameter &parameter : parameters) {
    const auto found = bound.types.find(parameter.id);
    if (found == bound.types.end())
      continue;
    // What a class without storage names is limited by its other uses only.
    // Where the class itself may not change, or only a signature mentions it,
    // its argument may not either. That is known once the group is solved.
    if (open.storesNothing && parameter.variance == RegionVariance::Unused &&
        (!solving.empty() || (held && variance == RegionVariance::Covariant)))
      continue;
    visitVariance(found->second, at(parameter.variance), held && parameter.held,
                  scheme, changed, signature || parameter.signature);
  }
}

// ---- Queries --------------------------------------------------------------

auto SemanticVisitor::Impl::RegionSchemes::scheme(const SchemeOwner &owner)
    -> const RegionScheme & {
  if (impl.stagedExpressionScheme &&
      owner == impl.stagedExpressionScheme->owner)
    return *impl.stagedExpressionScheme;
  const Key key{owner.kind, owner.id};
  if (const auto found = schemes.find(key); found != schemes.end())
    return *found->second;
  const auto *before = std::exchange(current, nullptr);
  if (owner.kind == Kind::Class || owner.kind == Kind::Enum) {
    const std::size_t count =
        owner.kind == Kind::Class ? impl.classes.size() : impl.enums.size();
    if (owner.id != 0 && owner.id <= count) {
      buildNominals(key);
    } else {
      schemes[key] = std::make_unique<RegionScheme>(
          RegionScheme{.owner = owner, .incomplete = "it is unknown"});
    }
    current = before;
    return *schemes.at(key);
  }
  auto built = std::make_unique<RegionScheme>();
  built->owner = owner;
  try {
    switch (owner.kind) {
    case Kind::Function:
      if (const FunctionInfo *function =
              impl.semanticModel.findFunction(owner.id))
        buildFunction(*function, *built);
      else
        throw Incomplete{"it is unknown"};
      break;
    case Kind::Constructor:
      buildConstructor(owner.id, *built);
      break;
    case Kind::Destructor:
      buildDestructor(owner.id, *built);
      break;
    case Kind::Lambda:
      if (const LambdaInfo *lambda = impl.semanticModel.findLambda(owner.id);
          lambda == nullptr)
        throw Incomplete{"it is unknown"};
      else if (dependsOnInstance(*lambda))
        throw Incomplete{"its type depends on the instance"};
      else
        buildLambda(*lambda, *built);
      break;
    case Kind::Variable:
      buildVariable(owner.id, *built);
      break;
    case Kind::Class:
    case Kind::Enum:
      break;
    }
  } catch (const Incomplete &incomplete) {
    // Nothing partial is published.
    *built = RegionScheme{.owner = owner, .incomplete = incomplete.reason};
  }
  current = before;
  return *(schemes[key] = std::move(built));
}

auto SemanticVisitor::Impl::RegionSchemes::intrinsics(IntrinsicKind kind)
    -> std::vector<SchemeOwner> {
  if (!intrinsicFunctions) {
    intrinsicFunctions.emplace();
    for (FunctionId id = 1; id < impl.nextFunctionId; ++id)
      if (const FunctionInfo *function = impl.semanticModel.findFunction(id);
          function != nullptr && function->intrinsic != IntrinsicKind::None)
        intrinsicFunctions->emplace(function->intrinsic, id);
  }
  std::vector<SchemeOwner> result;
  const auto [first, last] = intrinsicFunctions->equal_range(kind);
  for (auto function = first; function != last; ++function)
    result.push_back({Kind::Function, function->second});
  return result;
}

auto SemanticVisitor::Impl::RegionSchemes::owners(SourceUnitId unit)
    -> std::vector<SchemeOwner> {
  std::vector<SchemeOwner> result;
  const auto listed = [&](SourceUnitId declared) {
    return unit == 0 || declared == unit;
  };
  for (ClassId id = 1; id <= impl.classes.size(); ++id)
    if (impl.classes[id - 1].declaration != nullptr &&
        listed(impl.classes[id - 1].sourceUnit) &&
        impl.semanticModel.findClassType(id) != nullptr) {
      result.push_back({Kind::Class, id});
      const ClassInfo &owner = impl.classes[id - 1];
      std::set<ConstructorId> ids;
      for (const ConstructorInfo &constructor : owner.constructors)
        ids.insert(constructor.id);
      for (const auto *constructor :
           {&owner.designatedConstructor, &owner.reversedDesignatedConstructor,
            &owner.copyConstructor, &owner.moveConstructor})
        if (*constructor)
          ids.insert((*constructor)->id);
      for (const ConstructorId constructor : ids)
        if (constructor != 0)
          result.push_back({Kind::Constructor, constructor});
      if (owner.destructor)
        result.push_back({Kind::Destructor, id});
    }
  for (EnumId id = 1; id <= impl.enums.size(); ++id)
    if (impl.enums[id - 1].declaration != nullptr &&
        listed(impl.enums[id - 1].sourceUnit))
      result.push_back({Kind::Enum, id});
  for (FunctionId id = 1; id < impl.nextFunctionId; ++id)
    if (const FunctionInfo *function = impl.semanticModel.findFunction(id);
        function != nullptr && listed(function->sourceUnit))
      result.push_back({Kind::Function, id});
  for (LambdaId id = 1; id < impl.nextLambdaId; ++id)
    if (const LambdaInfo *lambda = impl.semanticModel.findLambda(id);
        lambda != nullptr && lambda->declaration != nullptr &&
        listed(impl.sourceUnitFor(lambda->declaration->bracket())))
      result.push_back({Kind::Lambda, id});
  for (const ProgramInitializationStep &step :
       impl.semanticModel.programInitializationPlan().steps)
    if (step.symbol != 0 && listed(step.sourceUnit))
      result.push_back({Kind::Variable, step.symbol});
  return result;
}

auto SemanticVisitor::Impl::RegionSchemes::substitute(
    const std::vector<RegionType> &types,
    const RegionSubstitution &substitution,
    const std::unordered_set<SchemeRegion> &repeated, const RegionSource &fresh)
    -> RegionTypes {
  RegionTypes result;
  const auto *before = std::exchange(current, nullptr);
  try {
    const Substituting use{substitution, erase(substitution), repeated, fresh};
    for (const RegionType &type : types)
      applyTo(type, use, result.types);
  } catch (const Incomplete &incomplete) {
    result = {.incomplete = incomplete.reason};
  }
  current = before;
  return result;
}

auto SemanticVisitor::Impl::RegionSchemes::freshType(const SemanticType &type,
                                                     const RegionSource &fresh,
                                                     bool openResults)
    -> RegionTypes {
  RegionTypes result;
  const auto *before = std::exchange(current, nullptr);
  try {
    std::vector<SchemeOutlives> ignored;
    Frame frame;
    frame.declared = &ignored;
    frame.elide = fresh;
    frame.openResults = openResults;
    frame.add = [&](const SchemeRegionInfo &) { return fresh(); };
    result.types.push_back(skeleton(type, frame));
  } catch (const Incomplete &incomplete) {
    result = {.incomplete = incomplete.reason};
  }
  current = before;
  return result;
}

// A lambda in generic code can have captures or a result that only an instance
// decides. Its scheme is then built from the instance's type.
auto SemanticVisitor::Impl::RegionSchemes::lambdaScheme(
    const SemanticType &type) -> const RegionScheme & {
  const SchemeOwner owner{Kind::Lambda,
                          static_cast<std::size_t>(type.lambdaId)};
  const LambdaInfo *written = impl.semanticModel.findLambda(type.lambdaId);
  if (written != nullptr && !dependsOnInstance(*written))
    return scheme(owner);
  for (const auto &[known, scheme] : instanceLambdas)
    if (known == type)
      return *scheme;
  auto built = std::make_unique<RegionScheme>();
  built->owner = owner;
  const auto *before = std::exchange(current, nullptr);
  try {
    std::optional<LambdaInfo> lambda = impl.lambdaInfoFor(type);
    if (const auto &calls = impl.requestSession.specializedLambdaCalls;
        !lambda && calls)
      if (const auto found = calls->find(type); found != calls->end())
        lambda = found->second;
    if (!lambda)
      throw Incomplete{"it is unknown"};
    const auto captures = type.lambdaCaptureTypes();
    if (lambda->declaration == nullptr) {
      for (const LambdaCaptureMode mode : lambda->captureModes)
        lambda->captures.push_back({.mode = mode});
    } else {
      const auto &syntax = lambda->declaration->captures();
      for (std::size_t index = lambda->captures.size(); index < syntax.size();
           ++index)
        lambda->captures.push_back(
            {.capture = syntax[index].name,
             .declaration = syntax[index].name,
             .mode = !syntax[index].borrow ? LambdaCaptureMode::Copy
                     : syntax[index].mutKeyword
                         ? LambdaCaptureMode::BorrowMut
                         : LambdaCaptureMode::BorrowRead});
    }
    if (lambda->captures.size() != captures.size())
      throw Incomplete{"its captures differ from their types"};
    for (std::size_t index = 0; index < captures.size(); ++index)
      lambda->captures[index].type = captures[index];
    buildLambda(*lambda, *built);
  } catch (const Incomplete &incomplete) {
    *built = RegionScheme{.owner = owner, .incomplete = incomplete.reason};
  }
  current = before;
  return *instanceLambdas.emplace_back(type, std::move(built)).second;
}

bool SemanticVisitor::Impl::RegionSchemes::dependsOnInstance(
    const LambdaInfo &lambda) const {
  const std::function<bool(const SemanticType &)> unknown =
      [&](const SemanticType &type) {
        return type.kind == SemanticType::Unknown ||
               std::ranges::any_of(type.arguments, unknown);
      };
  return lambda.declaration != nullptr &&
         (unknown(lambda.type) ||
          lambda.captures.size() != lambda.declaration->captures().size());
}

// ---- Lifetimes written in a body ------------------------------------------

const ProgramInitializationStep &
SemanticVisitor::Impl::RegionSchemes::initialization(SymbolId variable) const {
  for (const auto *plan : {&impl.semanticModel.programInitializationPlan(),
                           &impl.semanticModel.threadLocalInitializationPlan()})
    for (const ProgramInitializationStep &step : plan->steps)
      if (step.symbol == variable)
        return step;
  throw Incomplete{"the place of the variable is unknown"};
}

// The namespaces around a variable outside of a class.
std::vector<std::string> SemanticVisitor::Impl::RegionSchemes::namespaceOf(
    const SymbolRecord &variable) {
  std::vector<std::string> result;
  std::string_view rest = variable.qualifiedName;
  for (std::size_t end; (end = rest.find("::")) != std::string_view::npos;
       rest.remove_prefix(end + 2))
    result.emplace_back(rest.substr(0, end));
  return result;
}

void SemanticVisitor::Impl::RegionSchemes::inBody(
    const SchemeOwner &body, const RegionSource &fresh,
    std::vector<SchemeOutlives> &bounds,
    const std::function<void(Frame &)> &read) {
  // A constant's expression is judged where it is evaluated, so its names mean
  // what they mean there. Its value must last for the whole program, whatever
  // the lifetimes of the code around it are, so those stand for `static` here.
  // That is one of the choices that the code around it allows.
  if (impl.stagedExpressionScheme &&
      body == impl.stagedExpressionScheme->owner) {
    std::vector<SchemeOutlives> bounds;
    Frame frame;
    frame.declared = &bounds;
    frame.elide = fresh;
    frame.openResults = true;
    frame.add = [&fresh](const SchemeRegionInfo &) { return fresh(); };
    const auto name = [&frame](const auto &declaration) {
      for (const GenericParameter &parameter : declaration.lifetimeParameters())
        frame.names[parameter.name.lexeme] = staticSchemeRegion;
    };
    if (impl.currentClass) {
      const RegionScheme &open = scheme({Kind::Class, *impl.currentClass});
      if (open.incomplete)
        throw Incomplete{*open.incomplete};
      for (const SchemeRegionInfo &region : open.regions)
        if (!region.name.empty() && region.kind != SchemeRegionKind::Bound)
          frame.names[region.name] = staticSchemeRegion;
      frame.ownerNames = frame.names;
    }
    if (impl.currentFunctionDeclaration)
      name(*impl.currentFunctionDeclaration);
    if (impl.currentConstructorDeclaration)
      name(*impl.currentConstructorDeclaration);
    read(frame);
    if (!bounds.empty())
      throw Incomplete{"a lifetime in the body bounds a type parameter"};
    return;
  }
  const FunctionInfo *function = nullptr;
  const SymbolRecord *variable = nullptr;
  const LambdaInfo *lambda = nullptr;
  ClassId owner = 0;
  static const std::vector<GenericParameterInfo> none;
  const std::vector<GenericParameterInfo> *parameters = &none;
  switch (body.kind) {
  case Kind::Function:
    function = impl.semanticModel.findFunction(body.id);
    break;
  case Kind::Lambda: {
    lambda = impl.semanticModel.findLambda(body.id);
    if (lambda == nullptr)
      throw Incomplete{"the closure is unknown"};
    owner = lambda->ownerClass;
    if (lambda->lexicalFunction != nullptr)
      function = impl.semanticModel.findFunction(*lambda->lexicalFunction);
    else if (lambda->lexicalConstructor != nullptr)
      if (const ConstructorInfo *constructor =
              impl.semanticModel.findConstructor(*lambda->lexicalConstructor))
        parameters = &constructor->genericParameters;
    break;
  }
  case Kind::Constructor: {
    const RegionScheme &open = scheme(body);
    const auto found = constructors.find(body.id);
    if (open.incomplete || found == constructors.end())
      throw Incomplete{"the constructor is unknown"};
    owner = found->second->owner;
    parameters = &found->second->genericParameters;
    break;
  }
  case Kind::Destructor:
  // The initializers of its fields.
  case Kind::Class:
    owner = body.id;
    break;
  case Kind::Variable:
    variable = impl.semanticModel.database().findSymbol(body.id);
    if (variable == nullptr)
      throw Incomplete{"the variable is unknown"};
    if (const ProgramInitializationStep &step = initialization(body.id);
        step.kind == ProgramStorageKind::FunctionLocal) {
      function = impl.semanticModel.findFunction(step.ownerFunction);
      if (function == nullptr)
        throw Incomplete{"the function around the variable is unknown"};
    } else {
      owner = step.ownerClass;
    }
    break;
  case Kind::Enum:
    break;
  }
  if (function != nullptr) {
    owner = owner != 0 ? owner : function->ownerClass;
    parameters = &function->genericParameters;
  }
  if (function == nullptr && owner == 0 && variable == nullptr &&
      (lambda == nullptr || !lambda->place))
    throw Incomplete{"the place of a type in the body is unknown"};

  Frame frame;
  frame.declared = &bounds;
  frame.elide = fresh;
  frame.openResults = true;
  frame.add = [&fresh](const SchemeRegionInfo &) { return fresh(); };
  // A closure's scheme lists the names of the function and the class around it.
  // There they stand for any lifetimes.
  {
    const RegionScheme &open = scheme(body);
    if (open.incomplete)
      throw Incomplete{*open.incomplete};
    const auto name = [&body](const RegionScheme &from, auto &names) {
      for (SchemeRegion region = 1; region < from.regions.size(); ++region)
        if (const SchemeRegionInfo &info = from.regions[region];
            !info.name.empty() &&
            (body.kind == Kind::Lambda ? info.kind == SchemeRegionKind::Declared
                                       : info.kind != SchemeRegionKind::Bound))
          names[info.name] = region;
    };
    // A member starts with its class's regions, under the same numbers. What
    // lives as long as the program has no lifetime of the code around it.
    if (owner != 0 && variable == nullptr)
      name(scheme({Kind::Class, owner}), frame.ownerNames);
    name(open, frame.names);
    // A definition outside its class can name the method's lifetimes anew.
    if (body.kind == Kind::Function &&
        function->bodyDeclaration() != function->declaration) {
      const auto declared = function->declaration->lifetimeParameters();
      const auto defined = function->bodyDeclaration()->lifetimeParameters();
      if (declared.size() != defined.size())
        throw Incomplete{"its definition has other lifetimes"};
      const auto before = frame.names;
      for (const GenericParameter &parameter : declared)
        frame.names.erase(parameter.name.lexeme);
      for (std::size_t index = 0; index < declared.size(); ++index)
        frame.names[defined[index].name.lexeme] =
            before.at(declared[index].name.lexeme);
    }
  }
  const Scope scope(impl,
                    function != nullptr   ? function->sourceUnit
                    : variable != nullptr ? variable->sourceUnit
                    : owner != 0          ? impl.classInfo(owner).sourceUnit
                                          : lambda->place->sourceUnit,
                    function != nullptr   ? function->namespaceScope
                    : owner != 0          ? impl.classInfo(owner).namespaceScope
                    : variable != nullptr ? namespaceOf(*variable)
                                          : lambda->place->namespaceScope,
                    owner, {parameters});
  read(frame);
}

// Whether what `frame` reads from now on has a callable's signature that names
// a lifetime of its own: it can say more than one with nothing written, though
// the names are in no slot outside.
const bool &SemanticVisitor::Impl::RegionSchemes::namesBound(Frame &frame) {
  const auto named = std::make_shared<bool>(false);
  frame.add = [named, add = frame.add](SchemeRegionInfo info) {
    *named = *named || !info.name.empty();
    return add(std::move(info));
  };
  return *named;
}

// Whether every slot has a fresh region of its own. An alias can also make two
// slots one without a name in the body.
bool SemanticVisitor::Impl::RegionSchemes::writesNothing(
    const std::vector<const RegionType *> &types,
    const std::vector<SchemeRegion> &lifetimes,
    const std::unordered_set<SchemeRegion> &fresh) {
  std::unordered_set<SchemeRegion> seen;
  bool nothing = true;
  const std::function<void(const RegionType &,
                           std::unordered_set<SchemeRegion>)>
      visit =
          [&](const RegionType &type, std::unordered_set<SchemeRegion> bound) {
            const auto &binds = contentsOf(type.binder).regions;
            bound.insert(binds.begin(), binds.end());
            for (const SchemeRegion region : type.regions)
              if (!bound.contains(region))
                nothing &= fresh.contains(region) && seen.insert(region).second;
            for (const RegionType &argument : type.arguments)
              visit(argument, bound);
          };
  for (const RegionType *type : types)
    visit(*type, {});
  return nothing && std::ranges::all_of(lifetimes, [&](SchemeRegion region) {
           return fresh.contains(region);
         });
}

auto SemanticVisitor::Impl::RegionSchemes::writtenLocalType(
    const SchemeOwner &body, const VariableDecl &local,
    const RegionSource &fresh) -> WrittenLocal {
  // The initializer decides the type; a written lifetime would be lost.
  if (local.type().name.last().kind == TokenKind::AUTO &&
      !writesLifetimes(local.type()))
    return {};
  return writtenType(body, local.type(), fresh);
}

auto SemanticVisitor::Impl::RegionSchemes::writtenType(
    const SchemeOwner &body, const TypeRef &written, const RegionSource &fresh)
    -> WrittenLocal {
  WrittenLocal result;
  const auto *before = std::exchange(current, nullptr);
  std::unordered_set<SchemeRegion> issued;
  try {
    inBody(
        body, [&] { return *issued.insert(fresh()).first; }, result.bounds,
        [&](Frame &frame) {
          const bool &binds = namesBound(frame);
          RegionType type = describe(written, frame);
          if (binds || !result.bounds.empty() ||
              !writesNothing({&type}, {}, issued))
            result.type = std::move(type);
        });
  } catch (const Incomplete &incomplete) {
    result = {.incomplete = incomplete.reason};
  }
  current = before;
  return result;
}

auto SemanticVisitor::Impl::RegionSchemes::writtenRegions(
    const SchemeOwner &body, const Expr &expression, const RegionSource &fresh)
    -> WrittenRegions {
  // The written name of a type with its arguments.
  std::optional<TypeRef> type;
  const std::vector<TypeRef> *arguments = nullptr;
  const std::vector<TypeRef> *lifetimes = nullptr;
  // What a path names, which only its scope tells: a type, or a member of one.
  const NamePath *path = nullptr;
  std::optional<NamePath> single;
  const auto qualified = [&](const QualifiedName &name) {
    if (name.ownerType())
      type = *name.ownerType();
    else
      path = &name.name();
  };
  if (const auto *cast = exprAs<Conversion>(&expression)) {
    type = cast->targetType();
  } else if (const auto *name = exprAs<QualifiedName>(&expression)) {
    qualified(*name);
  } else if (const auto *call = exprAs<Call>(&expression)) {
    arguments = &call->typeArguments();
    lifetimes = &call->lifetimeArguments();
    if (const auto *name = exprAs<QualifiedName>(call->callee().get()))
      qualified(*name);
    else if (const auto *name = exprAs<Variable>(call->callee().get()))
      path = &single.emplace(name->name());
  } else if (exprAs<LayoutQuery>(&expression) ||
             exprAs<MemberRequirement>(&expression) ||
             exprAs<ConceptTest>(&expression) || exprAs<Lambda>(&expression)) {
    return {.incomplete = "the types in this expression are not described"};
  } else {
    return {};
  }

  WrittenRegions result;
  const auto *before = std::exchange(current, nullptr);
  std::unordered_set<SchemeRegion> issued;
  try {
    inBody(
        body, [&] { return *issued.insert(fresh()).first; }, result.bounds,
        [&](Frame &frame) {
          const bool &binds = namesBound(frame);
          const std::vector<std::string> &space = impl.currentNamespace;
          // Whether the type is one before `::`.
          bool behind = type && !exprAs<Conversion>(&expression);
          if (path != nullptr) {
            const auto isType = [&](const NamePath &name) {
              return impl.resolveTypeAliasPath(name, space) ||
                     impl.resolveClassPath(name, space) ||
                     impl.resolveEnumPath(name, space);
            };
            const bool writes = arguments != nullptr &&
                                (!arguments->empty() || !lifetimes->empty());
            if (isType(*path)) {
              // Without arguments only an alias can bring a lifetime, and a
              // class can leave its type arguments to the call's operands.
              if (writes || impl.resolveTypeAliasPath(*path, space)) {
                TypeRef constructed(*path);
                if (arguments != nullptr) {
                  constructed.arguments = *arguments;
                  constructed.lifetimeArguments = *lifetimes;
                }
                type = std::move(constructed);
              }
              arguments = lifetimes = nullptr;
            } else if (path->segments.size() > 1) {
              const NamePath owner(std::vector<Token>(
                  path->segments.begin(), path->segments.end() - 1));
              const auto known = impl.resolveClassPath(owner, space);
              if (impl.resolveTypeAliasPath(owner, space) ||
                  (known && !impl.classInfo(*known).bases.empty()))
                type = TypeRef(owner);
              behind = true;
            }
          }
          if (type)
            result.type = describe(*type, frame);
          if (arguments != nullptr)
            // One for a value parameter comes after those for types, and is
            // told apart as where the call was resolved.
            for (const TypeRef &argument : *arguments)
              if (argument.genericArgumentSyntax !=
                      GenericArgumentSyntax::Value &&
                  (argument.genericArgumentSyntax !=
                       GenericArgumentSyntax::UnresolvedIdentifier ||
                   !impl.genericValueArgument(argument)))
                result.arguments.push_back(describe(argument, frame));
          if (lifetimes != nullptr)
            for (const TypeRef &lifetime : *lifetimes)
              result.lifetimes.push_back(named(lifetime, frame));
          std::vector<const RegionType *> types;
          if (result.type)
            types.push_back(&*result.type);
          for (const RegionType &argument : result.arguments)
            types.push_back(&argument);
          if (binds || !result.bounds.empty() ||
              !writesNothing(types, result.lifetimes, issued))
            return;
          result.inherits =
              behind && result.type &&
              result.type->erased.kind == SemanticType::Kind::Class &&
              !impl.classInfo(result.type->erased.classId).bases.empty();
          if (!result.inherits)
            result.type.reset();
          for (std::size_t i = 0; i < result.arguments.size(); ++i) {
            const SemanticType &arg = result.arguments[i].erased;
            if (arg.kind == SemanticType::TypeParameter && isParameter(arg))
              result.forwarded.emplace_back(i, arg.genericParameterId);
          }
          const std::function<bool(const RegionType &)> inside =
              [&](const RegionType &part) {
                return part.erased.kind == SemanticType::TypeParameter ||
                       std::ranges::any_of(part.arguments, inside);
              };
          if (std::ranges::any_of(result.arguments, inside)) {
            // `std::meta::field_type<Held<F>, 0>` is computed from the types
            // alone, so it says nothing about the callables in `F`.
            const std::function<bool(const RegionType &)> forgets =
                [&](const RegionType &part) {
                  return (part.erased.kind == SemanticType::Kind::Class &&
                          isComputed(part.erased.classId)) ||
                         std::ranges::any_of(part.arguments, forgets);
                };
            for (RegionType &argument : result.arguments)
              if (forgets(argument))
                argument = {};
            result.open = std::move(result.arguments);
          }
          result.arguments.clear();
          result.lifetimes.clear();
        });
  } catch (const Incomplete &incomplete) {
    result = {.incomplete = incomplete.reason};
  }
  current = before;
  return result;
}

auto SemanticVisitor::Impl::writtenLocalType(const SchemeOwner &body,
                                             const VariableDecl &local,
                                             const RegionSource &fresh)
    -> WrittenLocal {
  return regionSchemeBuilder().writtenLocalType(body, local, fresh);
}

auto SemanticVisitor::Impl::writtenRegions(const SchemeOwner &body,
                                           const Expr &expression,
                                           const RegionSource &fresh)
    -> WrittenRegions {
  return regionSchemeBuilder().writtenRegions(body, expression, fresh);
}

auto SemanticVisitor::Impl::typeDefaults(const SchemeOwner &function,
                                         const RegionSource &fresh)
    -> std::optional<std::vector<std::optional<WrittenLocal>>> {
  const FunctionInfo *info = function.kind == SchemeOwner::Kind::Function
                                 ? semanticModel.findFunction(function.id)
                                 : nullptr;
  if (info == nullptr || info->declaration == nullptr)
    return std::nullopt;
  const auto hasDefault = [](const auto &parameter) {
    return bool(parameter.defaultType);
  };
  // The declaration has the defaults, not a definition apart from it.
  const auto written =
      withoutLifetimeParameters(info->declaration->genericParameters());
  if (info->definition != nullptr && info->definition != info->declaration &&
      std::ranges::any_of(info->definition->genericParameters(), hasDefault))
    return std::nullopt;
  std::vector<std::optional<WrittenLocal>> result(written.size());
  for (std::size_t i = 0;
       i < std::max(written.size(), info->genericParameters.size()); ++i) {
    const bool used = i < info->genericParameters.size() &&
                      hasDefault(info->genericParameters[i]);
    if (used != (i < written.size() && hasDefault(written[i])))
      return std::nullopt;
    if (used)
      result[i] = regionSchemeBuilder().writtenType(
          function, *written[i].defaultType, fresh);
  }
  // A default that names a parameter before it has the lifetimes of that
  // parameter's own default, and shows none of them.
  const auto names = [](const auto &self, const TypeRef &type,
                        const std::string &parameter) -> bool {
    const auto inside = [&](const TypeRef &part) {
      return self(self, part, parameter);
    };
    return std::ranges::any_of(type.name.segments,
                               [&](const Token &segment) {
                                 return segment.lexeme == parameter;
                               }) ||
           std::ranges::any_of(type.arguments, inside) ||
           (type.qualifiedOwner && inside(*type.qualifiedOwner));
  };
  for (std::size_t i = 0; i < result.size(); ++i)
    for (std::size_t j = 0; result[i] && j < i; ++j)
      if (result[j] &&
          (result[j]->type || !result[j]->bounds.empty() ||
           result[j]->incomplete) &&
          names(names, *written[i].defaultType, written[j].name.lexeme))
        result[i]->incomplete = written[j].name.lexeme;
  return result;
}

auto SemanticVisitor::Impl::lambdaScheme(const SemanticType &type)
    -> const RegionScheme & {
  return regionSchemeBuilder().lambdaScheme(type);
}

auto SemanticVisitor::Impl::regionSchemeBuilder() -> RegionSchemes & {
  if (!regionSchemes)
    regionSchemes = std::make_shared<RegionSchemes>(*this);
  return *regionSchemes;
}

auto SemanticVisitor::Impl::regionScheme(const SchemeOwner &owner)
    -> const RegionScheme & {
  return regionSchemeBuilder().scheme(owner);
}

auto SemanticVisitor::Impl::substituteRegionTypes(
    const std::vector<RegionType> &types,
    const RegionSubstitution &substitution,
    const std::unordered_set<SchemeRegion> &repeated, const RegionSource &fresh)
    -> RegionTypes {
  return regionSchemeBuilder().substitute(types, substitution, repeated, fresh);
}

auto SemanticVisitor::Impl::freshRegionType(const SemanticType &type,
                                            const RegionSource &fresh)
    -> RegionTypes {
  return regionSchemeBuilder().freshType(type, fresh);
}

auto SemanticVisitor::Impl::instanceRegionType(const SemanticType &type,
                                               const RegionSource &fresh)
    -> RegionTypes {
  return regionSchemeBuilder().freshType(type, fresh, true);
}

auto SemanticVisitor::Impl::intrinsicDeclarations(IntrinsicKind kind)
    -> std::vector<SchemeOwner> {
  return regionSchemeBuilder().intrinsics(kind);
}

auto SemanticVisitor::Impl::regionDeclarations() const
    -> std::vector<const Stmt *> {
  std::vector<const Stmt *> all = semanticModel.declarations();
  for (const auto &[syntax, declaration] :
       requestSession.catalog.callables().bySyntax)
    all.push_back(syntax);
  for (const RegisteredConcept &one : concepts)
    if (one.declaration)
      all.push_back(one.declaration);
  for (const RegisteredConformance &one : conformances)
    if (one.declaration)
      all.push_back(one.declaration);
  return all;
}

auto SemanticVisitor::Impl::regionSchemeOwners(SourceUnitId unit)
    -> std::vector<SchemeOwner> {
  return regionSchemeBuilder().owners(unit);
}

} // namespace lang
