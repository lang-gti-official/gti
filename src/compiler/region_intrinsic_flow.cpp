// RFC 0021: the borrow flow of compiler intrinsics.
#include "gti/region_intrinsic_flow.h"

#include "region_binder_contents.h"

#include <algorithm>
#include <functional>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace lang {
namespace {

using Terms = std::vector<SchemeOutlives::Term>;

// Every region and type parameter of `type` once, without those a signature
// inside it binds.
Terms freeTerms(const RegionType &type) {
  Terms terms;
  std::unordered_set<SchemeRegion> bound;
  const auto add = [&](SchemeOutlives::Term term) {
    if (std::ranges::find(terms, term) == terms.end())
      terms.push_back(term);
  };
  const std::function<void(const RegionType &)> visit =
      [&](const RegionType &part) {
        const auto &binds = contentsOf(part.binder).regions;
        bound.insert(binds.begin(), binds.end());
        if (part.erased.kind == SemanticType::TypeParameter ||
            (part.erased.kind == SemanticType::TypePack &&
             !part.erased.concretePack))
          add(part.erased.genericParameterId);
        for (const SchemeRegion region : part.regions)
          if (!bound.contains(region))
            add(region);
        // A closure holds what it captures, and a function holds nothing. What
        // their calls take and give is no part of the value.
        std::size_t first = 0;
        if (part.erased.kind == SemanticType::Lambda)
          first = 1 + part.erased.lambdaParameterCount;
        else if (part.erased.kind == SemanticType::Function ||
                 part.erased.kind == SemanticType::FunctionItem ||
                 part.erased.kind == SemanticType::NativeFunction)
          return;
        for (std::size_t i = first; i < part.arguments.size(); ++i)
          visit(part.arguments[i]);
      };
  visit(type);
  return terms;
}

SchemeRegion ownRegion(const RegionType &reference) {
  if (reference.erased.kind != SemanticType::Reference ||
      reference.regions.size() != 1)
    throw std::out_of_range("a reference was expected");
  return reference.regions.front();
}

void relate(SchemeOutlives::Term longer, SchemeRegion shorter,
            std::vector<SchemeOutlives> &relations) {
  if (longer == SchemeOutlives::Term{shorter})
    return;
  const SchemeOutlives relation{longer, shorter};
  if (std::ranges::find(relations, relation) == relations.end())
    relations.push_back(relation);
}

// What `from` holds, `to` holds too.
void flowInto(const RegionType &from, const RegionType &to,
              std::vector<SchemeOutlives> &relations) {
  std::vector<std::pair<SchemeRegion, SchemeRegion>> slots;
  if (!pairRegions(from, to, slots))
    throw std::out_of_range("its types have different shapes");
  for (const auto &[longer, shorter] : slots)
    relate(longer, shorter, relations);
}

// Both hold the same borrows.
void equate(const RegionType &left, const RegionType &right,
            std::vector<SchemeOutlives> &relations) {
  flowInto(left, right, relations);
  flowInto(right, left, relations);
}

// The places of `type` inside `owner`'s type.
void occurrences(const RegionType &owner, const SemanticType &type,
                 std::vector<const RegionType *> &found) {
  if (owner.erased == type) {
    found.push_back(&owner);
    return;
  }
  for (const RegionType &argument : owner.arguments)
    occurrences(argument, type, found);
}

// Storage of `owner` keeps an object of type `object` whose address says
// nothing about who owns it. The object's borrows must be ones that `owner`'s
// type shows: where it names the object's type, or in all of its slots. An
// owner without slots can keep none.
void retain(const RegionType &object, const RegionType &owner,
            std::vector<SchemeOutlives> &relations) {
  const Terms held = freeTerms(object);
  if (held.empty())
    return;
  std::vector<const RegionType *> found;
  occurrences(owner, object.erased, found);
  for (const RegionType *place : found)
    flowInto(object, *place, relations);
  if (!found.empty())
    return;
  const Terms slots = freeTerms(owner);
  for (const SchemeOutlives::Term &longer : held) {
    if (slots.empty())
      relate(longer, staticSchemeRegion, relations);
    for (const SchemeOutlives::Term &slot : slots)
      if (const auto *region = std::get_if<SchemeRegion>(&slot))
        relate(longer, *region, relations);
  }
}

// The reverse: an object read from `owner`'s storage holds what the owner's
// type says such an object holds. Where the type does not name it, the address
// is all there is.
void supply(const RegionType &owner, const RegionType &object,
            std::vector<SchemeOutlives> &relations) {
  std::vector<const RegionType *> found;
  occurrences(owner, object.erased, found);
  for (const RegionType *place : found)
    flowInto(*place, object, relations);
}

const RegionType &referentOf(const RegionType &type) {
  return type.erased.kind == SemanticType::Reference ? type.arguments.at(0)
                                                     : type;
}

// Whether two declarations say the same about borrows.
bool sameContract(const RegionScheme &left, const RegionScheme &right) {
  if (left.regions.size() != right.regions.size() ||
      left.parameters.size() != right.parameters.size() ||
      left.declared.size() != right.declared.size())
    return false;
  std::vector<SchemeOutlives> differing;
  try {
    for (std::size_t index = 0; index < left.parameters.size(); ++index)
      flowInto(left.parameters[index], right.parameters[index], differing);
    flowInto(*left.result, *right.result, differing);
  } catch (const std::out_of_range &) {
    return false;
  }
  return differing.empty();
}

// The declaration of the operation that fits the call. Several can when they
// differ only in what the operation does, such as its memory order.
std::optional<SchemeOwner> declarationFor(RegionSchemeProvider &schemes,
                                          const IntrinsicUse &use) {
  const RegionScheme *found = nullptr;
  for (const SchemeOwner &owner : schemes.intrinsicDeclarations(use.kind)) {
    const RegionScheme &scheme = schemes.regionScheme(owner);
    if (scheme.incomplete)
      continue;
    // Only the shapes matter here. An operand can be recorded without its
    // reference, so one position says nothing about a type in another.
    const auto fits = [&](const RegionType &open, const RegionType &actual) {
      RegionSubstitution substitution;
      RegionBindingRemainder remainder;
      return bindRegionType(referentOf(open), referentOf(actual), substitution,
                            remainder);
    };
    std::size_t next = 0;
    bool matches = fits(*scheme.result, use.result);
    for (const RegionType &parameter : scheme.parameters) {
      if (parameter.packExpansion)
        next = use.parameters.size();
      else if (!matches || next == use.parameters.size() ||
               !fits(parameter, use.parameters[next++]))
        matches = false;
    }
    if (!matches || next != use.parameters.size())
      continue;
    if (found != nullptr && !sameContract(*found, scheme))
      throw std::out_of_range("several declarations fit the call");
    if (found == nullptr)
      found = &scheme;
  }
  if (found == nullptr)
    throw std::out_of_range("no declaration fits the call");
  return found->owner;
}

// The regions a signature binds as the lifetime of an erased object.
std::vector<SchemeRegion> erasedRegions(RegionSchemeProvider &schemes,
                                        const RegionType &signature) {
  std::vector<SchemeRegion> found;
  const auto owners =
      schemes.intrinsicDeclarations(IntrinsicKind::EraseReference);
  if (owners.empty())
    return found;
  const RegionScheme &erase = schemes.regionScheme(owners.front());
  if (erase.incomplete)
    return found;
  const SemanticType &object = erase.result->arguments.at(0).erased;
  const auto &bound = contentsOf(signature.binder).regions;
  // The result comes first.
  for (std::size_t index = 1; index < signature.arguments.size(); ++index) {
    const RegionType &parameter = signature.arguments[index];
    if (parameter.erased.kind == SemanticType::Reference &&
        parameter.arguments.at(0).erased == object &&
        std::ranges::find(bound, parameter.regions.at(0)) != bound.end())
      found.push_back(parameter.regions.front());
  }
  return found;
}

} // namespace

std::optional<RegionType> regionTypeOfBase(RegionSchemeProvider &schemes,
                                           const RegionType &type,
                                           const SemanticType &base) {
  if (type.erased == base)
    return type;
  if (type.erased.kind != SemanticType::Class)
    return std::nullopt;
  const RegionScheme &open =
      schemes.regionScheme({SchemeOwner::Kind::Class, type.erased.classId});
  RegionSubstitution substitution;
  RegionBindingRemainder remainder;
  if (open.incomplete || !open.receiver ||
      !bindRegionType(*open.receiver, type, substitution, remainder) ||
      !remainder.differing.empty())
    return std::nullopt;
  for (const SchemeMember &member : open.members) {
    if (member.kind != SchemeMember::Kind::Base)
      continue;
    // Only what a signature binds may be new here. A class has a slot of its
    // own for whatever its bases leave open, so the object names all of theirs.
    std::vector<SchemeRegion> unnamed;
    const RegionTypes direct =
        schemes.substituteRegionTypes({member.type}, substitution, {}, [&] {
          // Above every number in use, and below the schemes' private ones.
          unnamed.push_back(0x7fffffffu -
                            static_cast<SchemeRegion>(unnamed.size()));
          return unnamed.back();
        });
    if (direct.incomplete || direct.types.size() != 1)
      return std::nullopt;
    for (const SchemeOutlives::Term &term : freeTerms(direct.types.front()))
      if (const auto *region = std::get_if<SchemeRegion>(&term);
          region && std::ranges::find(unnamed, *region) != unnamed.end())
        throw std::out_of_range(std::string(internalErrorReason) +
                                "a base's slot that its object does not name");
    if (auto found = regionTypeOfBase(schemes, direct.types.front(), base))
      return found;
  }
  return std::nullopt;
}

IntrinsicFlow describeIntrinsicFlow(RegionSchemeProvider &schemes,
                                    const IntrinsicUse &use) {
  using Basis = IntrinsicFlow::Basis;
  IntrinsicFlow flow;
  const auto argument = [&](std::size_t index) -> const RegionType & {
    return use.parameters.at(index);
  };
  const auto pointee = [&](std::size_t index) -> const RegionType & {
    if (argument(index).erased.kind != SemanticType::RawPointer)
      throw std::out_of_range("a pointer was expected");
    return argument(index).arguments.at(0);
  };
  // The object an argument refers to.
  const auto referent = [&](std::size_t index) -> const RegionType & {
    return referentOf(argument(index));
  };
  // An object behind its base class. The base's slots are the ones the object
  // gives it. No type shows the others any more, so they must be `static`
  // (LC-9).
  const auto upcast = [&](const RegionType &object, const RegionType &target) {
    const auto base = regionTypeOfBase(schemes, object, target.erased);
    if (!base)
      throw std::out_of_range("the target is not a base of the object");
    equate(*base, target, flow.relations);
    const Terms shown = freeTerms(*base);
    for (const SchemeOutlives::Term &term : freeTerms(object))
      if (std::ranges::find(shown, term) == shown.end())
        relate(term, staticSchemeRegion, flow.relations);
  };
  try {
    // No default: a new intrinsic must say where its borrows go.
    switch (use.kind) {
    case IntrinsicKind::None:
    case IntrinsicKind::Count:
      flow.incomplete = "the call names no intrinsic operation";
      break;
    case IntrinsicKind::OptionalStorageHasValue:
    case IntrinsicKind::OptionalStorageConstruct:
    case IntrinsicKind::OptionalStorageRead:
    case IntrinsicKind::OptionalStorageReadMut:
    case IntrinsicKind::OptionalStorageReset:
      // Nothing declares these, and no checked call has them.
      flow.incomplete = "the operation has no declaration";
      break;
    case IntrinsicKind::MetaFieldAttribute:
    case IntrinsicKind::MetaTypeAttribute:
    case IntrinsicKind::MetaFieldDefault:
    case IntrinsicKind::MetaFieldGet:
    case IntrinsicKind::MetaFieldGetMut:
      // The front end checks what the call denotes in its place.
      flow.incomplete = "the call was not replaced by what it denotes";
      break;
    case IntrinsicKind::NumericTypeParameterConversion:
    case IntrinsicKind::NumericAliasConversion:
    case IntrinsicKind::StringViewSize:
    case IntrinsicKind::StringViewEmpty:
    case IntrinsicKind::ArrayRangeBegin:
    case IntrinsicKind::ArraySize:
      // Scalars.
      flow.basis = Basis::Operation;
      break;
    case IntrinsicKind::DefaultTypeParameterConstruction:
      flow.basis = Basis::Operation;
      flow.construction = {.object = use.result};
      break;
    case IntrinsicKind::Move:
      // The front end also moves values where the program does not write it.
      flow.basis = Basis::Operation;
      equate(referent(0), use.result, flow.relations);
      break;
    case IntrinsicKind::ExactTypeParameterConstruction:
      flow.basis = Basis::Operation;
      // One value of exactly the result's type, which a pack can supply.
      equate(argument(0).erased.concretePack ? argument(0).arguments.at(0)
                                             : argument(0),
             use.result, flow.relations);
      break;
    case IntrinsicKind::RawPointerConversion:
      flow.basis = Basis::Operation;
      if (pointee(0).erased == use.result.arguments.at(0).erased)
        equate(argument(0), use.result, flow.relations);
      else if (pointee(0).erased == SemanticType::Void)
        flow.unverified = freeTerms(use.result);
      else if (use.result.arguments.at(0).erased != SemanticType::Void)
        flow.incomplete = "a pointer conversion between types whose borrows "
                          "cannot be related";
      break;
    case IntrinsicKind::RawBorrow:
    case IntrinsicKind::RawBorrowMut:
      // `*pointer`, retained by the owner the enclosing function returns from.
      flow.basis = Basis::Operation;
      equate(pointee(0), use.result.arguments.at(0), flow.relations);
      relate(ownRegion(argument(1)), ownRegion(use.result), flow.relations);
      supply(referent(1), pointee(0), flow.relations);
      if (use.kind == IntrinsicKind::RawBorrowMut)
        retain(pointee(0), referent(1), flow.relations);
      break;
    case IntrinsicKind::AllocateUniqueOwner:
      flow.construction = {.object = use.result.arguments.at(0)};
      break;
    case IntrinsicKind::MetaConstruct:
      flow.construction = {.object = use.result};
      break;
    case IntrinsicKind::ObjectConstruct:
      flow.construction = {.object = pointee(0), .firstArgument = 1};
      break;
    case IntrinsicKind::ObjectConstructOwned:
      flow.construction = {.object = pointee(0), .firstArgument = 2};
      retain(pointee(0), referent(1), flow.relations);
      break;
    case IntrinsicKind::ObjectInitializeOwned:
      retain(pointee(0), referent(1), flow.relations);
      break;
    case IntrinsicKind::ObjectRelocateOwned:
      supply(referent(3), pointee(2), flow.relations);
      retain(pointee(0), referent(1), flow.relations);
      break;
    case IntrinsicKind::ObjectBorrowOwned:
      supply(referent(1), pointee(0), flow.relations);
      break;
    case IntrinsicKind::ObjectBorrowOwnedMut:
      supply(referent(1), pointee(0), flow.relations);
      retain(pointee(0), referent(1), flow.relations);
      break;
    case IntrinsicKind::EraseReference:
    case IntrinsicKind::EraseReferenceMut:
      // The erased reference stands for everything the object borrows.
      for (const SchemeOutlives::Term &term : freeTerms(referent(0)))
        flow.relations.push_back({term, ownRegion(argument(0))});
      break;
    case IntrinsicKind::RestoreReference:
    case IntrinsicKind::RestoreReferenceMut:
      // Erasure put what the object borrows into the reference's region. This
      // holds as well where the object's type is the caller's: a function that
      // restores a `T` requires it of its callers (LC-7). See the header for
      // what it does not cover.
      for (const SchemeOutlives::Term &term :
           freeTerms(use.result.arguments.at(0)))
        if (const auto *region = std::get_if<SchemeRegion>(&term))
          relate(ownRegion(argument(0)), *region, flow.relations);
      break;
    case IntrinsicKind::UniqueOwnerUpcast:
    case IntrinsicKind::SharedOwnerUpcast:
      upcast(referent(0).arguments.at(0), use.result.arguments.at(0));
      break;
    case IntrinsicKind::PolymorphicStorageConstruct:
      upcast(argument(1), referent(0).arguments.at(0));
      break;
    case IntrinsicKind::FunctionPointerFromItem:
      flow.conversion = {
          .from = argument(0),
          .to = use.result.arguments.at(0),
          .erased = erasedRegions(schemes, use.result.arguments.at(0))};
      break;
    case IntrinsicKind::FunctionPointerInvoke:
      flow.invocations.push_back({.callee = referent(0).arguments.at(0),
                                  .firstArgument = 1,
                                  .result = use.result});
      break;
    case IntrinsicKind::ThreadSpawn:
      // The new thread calls the task and keeps what it returns.
      flow.invocations.push_back({.callee = argument(1), .firstArgument = 2});
      if (const RegionType &handle = referent(0); !handle.arguments.empty())
        flow.invocations.back().result = handle.arguments.front();
      break;
    case IntrinsicKind::ThreadScope:
      // Every task has returned before the call does.
      for (const RegionType &task : use.parameters)
        flow.invocations.push_back(
            {.callee = task, .firstArgument = use.parameters.size()});
      break;
    // The compiler writes the place in the source, or its text, into the
    // program. The operand is only looked at.
    case IntrinsicKind::SourceFileName:
    case IntrinsicKind::SourceFunctionName:
    case IntrinsicKind::SourceLine:
    case IntrinsicKind::SourceColumn:
    case IntrinsicKind::SourceExpressionText:
    case IntrinsicKind::SyntaxSize:
    case IntrinsicKind::SyntaxText:
    case IntrinsicKind::SyntaxKind:
    case IntrinsicKind::SyntaxAdjacent:
    case IntrinsicKind::SyntaxRawText:
    case IntrinsicKind::SyntaxInterpolations:
    case IntrinsicKind::SyntaxLex:
    case IntrinsicKind::SyntaxRawSpan:
    case IntrinsicKind::SyntaxSlice:
    case IntrinsicKind::SyntaxGroup:
    case IntrinsicKind::SyntaxSpan:
    case IntrinsicKind::SyntaxLiteral:
    case IntrinsicKind::SyntaxStringLiteral:
    case IntrinsicKind::SyntaxPunctuation:
    case IntrinsicKind::SyntaxIdentifier:
    case IntrinsicKind::SyntaxKeyword:
    case IntrinsicKind::SyntaxFresh:
    case IntrinsicKind::SyntaxReference:
    case IntrinsicKind::SyntaxJoin:
    case IntrinsicKind::SyntaxParse:
    case IntrinsicKind::SyntaxSplice:
    case IntrinsicKind::SyntaxFail:
    case IntrinsicKind::SyntaxFailRelated:
    case IntrinsicKind::SyntaxReadStringLiteral:
    case IntrinsicKind::SyntaxStringValue:
    case IntrinsicKind::SyntaxSourceSpan:
    case IntrinsicKind::MacroCaller:
    case IntrinsicKind::MacroDefinition:
    case IntrinsicKind::MacroPackageName:
    case IntrinsicKind::MacroHasDependency:
    case IntrinsicKind::MacroDependency:
    case IntrinsicKind::MacroRead:
    case IntrinsicKind::MacroFileFound:
    case IntrinsicKind::MacroFileContents:
    case IntrinsicKind::MacroFilePath:
    case IntrinsicKind::MacroFileSpan:
      // The others execute inside procedural MIR; only the expansion is
      // folded. Handles belong to that evaluation's syntax arena, and text
      // results are owning strings copied by procedural_services. Neither
      // borrows the body's inputs. TransientSyntax cannot cross the constant
      // evaluator's publish/import boundary, and runtime uses are rejected.
      flow.basis = Basis::Operation;
      for (const SchemeOutlives::Term &term : freeTerms(use.result)) {
        if (const auto *region = std::get_if<SchemeRegion>(&term))
          relate(staticSchemeRegion, *region, flow.relations);
        else
          throw std::out_of_range("a constant result with an unknown type");
      }
      break;
    case IntrinsicKind::MetaFieldCount:
    case IntrinsicKind::MetaFieldName:
    case IntrinsicKind::MetaFieldIsPublic:
    case IntrinsicKind::MetaFieldHasDefault:
    case IntrinsicKind::MetaTypeName:
    case IntrinsicKind::MetaTypeIdentity:
    case IntrinsicKind::MetaTypeKind:
    case IntrinsicKind::MetaFieldAttributeCount:
    case IntrinsicKind::MetaFieldHasAttribute:
    case IntrinsicKind::MetaTypeAttributeCount:
    case IntrinsicKind::MetaTypeHasAttribute:
    case IntrinsicKind::MetaTypeTrait:
    case IntrinsicKind::MetaTypeRelation:
    case IntrinsicKind::MetaEnumeratorCount:
    case IntrinsicKind::MetaEnumeratorName:
    case IntrinsicKind::MetaEnumeratorValue:
    case IntrinsicKind::MetaPayloadCount:
    case IntrinsicKind::MetaPayloadName:
    case IntrinsicKind::MetaBaseCount:
    case IntrinsicKind::MetaArgumentCount:
    case IntrinsicKind::MetaMethodCount:
    case IntrinsicKind::MetaMethodName:
    case IntrinsicKind::MetaMethodTrait:
    case IntrinsicKind::MetaMethodParameterCount:
    case IntrinsicKind::MetaParameterName:
    case IntrinsicKind::MetaConstructorCount:
    case IntrinsicKind::MetaConstructorParameterCount:
    case IntrinsicKind::MetaConstructorParameterName:
    case IntrinsicKind::MetaDeclarationLine:
    case IntrinsicKind::MetaDeclarationFile:
    case IntrinsicKind::MetaTypePrimaryName:
      flow.basis = Basis::Folded;
      break;
    case IntrinsicKind::UniqueOwnerBorrow:
    case IntrinsicKind::UniqueOwnerBorrowMut:
    case IntrinsicKind::UniqueOwnerIsNull:
    case IntrinsicKind::UniqueOwnerSwap:
    case IntrinsicKind::IntegerWrappingAdd:
    case IntrinsicKind::IntegerWrappingSubtract:
    case IntrinsicKind::IntegerWrappingMultiply:
    case IntrinsicKind::IntegerSaturatingAdd:
    case IntrinsicKind::IntegerSaturatingSubtract:
    case IntrinsicKind::IntegerSaturatingMultiply:
    case IntrinsicKind::IntegerAddOverflows:
    case IntrinsicKind::IntegerSubtractOverflows:
    case IntrinsicKind::IntegerMultiplyOverflows:
    case IntrinsicKind::StorageBoundsCheck:
    case IntrinsicKind::PolymorphicStorageHasValue:
    case IntrinsicKind::PolymorphicStorageRead:
    case IntrinsicKind::PolymorphicStorageReadMut:
    case IntrinsicKind::PolymorphicStorageReset:
    case IntrinsicKind::ThreadHandleEmpty:
    case IntrinsicKind::ThreadJoinable:
    case IntrinsicKind::ThreadJoin:
    case IntrinsicKind::ThreadResultTake:
    case IntrinsicKind::ThreadAutoJoin:
    case IntrinsicKind::AtomicLoad:
    case IntrinsicKind::AtomicStore:
    case IntrinsicKind::AtomicExchange:
    case IntrinsicKind::AtomicCompareExchange:
    case IntrinsicKind::AtomicWait:
    case IntrinsicKind::AtomicNotifyOne:
    case IntrinsicKind::AtomicNotifyAll:
    case IntrinsicKind::MutexLock:
    case IntrinsicKind::MutexUnlock:
    case IntrinsicKind::MutexGuardActive:
    case IntrinsicKind::MutexGuardRead:
    case IntrinsicKind::MutexGuardReadMut:
    case IntrinsicKind::MutexLockFailure:
    case IntrinsicKind::RequireKey:
    case IntrinsicKind::RequireContainerArgument:
    case IntrinsicKind::Panic:
    case IntrinsicKind::FailEmptyOwner:
    case IntrinsicKind::FailInactiveValue:
    case IntrinsicKind::FailInactiveError:
    case IntrinsicKind::SharedOwnerEmpty:
    case IntrinsicKind::SharedOwnerFromUnique:
    case IntrinsicKind::SharedOwnerClone:
    case IntrinsicKind::SharedOwnerBorrow:
    case IntrinsicKind::SharedOwnerIsNull:
    case IntrinsicKind::SharedOwnerUseCount:
    case IntrinsicKind::SharedOwnerSwap:
    case IntrinsicKind::SimdAdd:
    case IntrinsicKind::SimdSubtract:
    case IntrinsicKind::SimdMultiply:
    case IntrinsicKind::SimdDivide:
    case IntrinsicKind::SimdEqual:
    case IntrinsicKind::SimdLess:
    case IntrinsicKind::RestoringExchange:
    case IntrinsicKind::RestoringSwap:
    case IntrinsicKind::RestoringIndexedSwap:
    case IntrinsicKind::EnumUnderlyingValue:
    case IntrinsicKind::ObjectSize:
    case IntrinsicKind::ObjectAlignment:
    case IntrinsicKind::ObjectDestroy:
    case IntrinsicKind::ObjectRelocate:
    case IntrinsicKind::ObjectRelocateRange:
    case IntrinsicKind::ObjectTake:
    case IntrinsicKind::RequireVacantStorage:
    case IntrinsicKind::RequireLiveStorage:
    case IntrinsicKind::RequireRelocationCapacity:
    case IntrinsicKind::RequireRelocationSource:
    case IntrinsicKind::RequireRelocationDestination:
    case IntrinsicKind::TextViewFromAddress:
    case IntrinsicKind::CStringFromAddress:
    case IntrinsicKind::RequireAllocation:
    case IntrinsicKind::AtomicFetchAddWrapping:
    case IntrinsicKind::AtomicFetchSubWrapping:
    case IntrinsicKind::ConstantEvaluation:
    case IntrinsicKind::ConstantAllocate:
    case IntrinsicKind::ConstantRelease:
    case IntrinsicKind::TextViewNarrow:
    case IntrinsicKind::AsyncTaskReady:
    case IntrinsicKind::AsyncTaskFrame:
    case IntrinsicKind::AsyncTaskTake:
    case IntrinsicKind::AsyncTaskRelease:
    case IntrinsicKind::AsyncTaskAdopt:
    case IntrinsicKind::AsyncGroupMake:
    case IntrinsicKind::AsyncGroupSlot:
    case IntrinsicKind::AsyncGroupRelease:
    case IntrinsicKind::AsyncWakerNone:
    case IntrinsicKind::AsyncWakerIsNone:
    case IntrinsicKind::AsyncWakerDone:
    case IntrinsicKind::AsyncWakerNext:
    case IntrinsicKind::AsyncWakerSetNext:
    case IntrinsicKind::AsyncWakerWaiter:
    case IntrinsicKind::AsyncWakerSetWaiter:
    case IntrinsicKind::AsyncWakerWait:
    case IntrinsicKind::AsyncWakerSetWait:
    case IntrinsicKind::AsyncWakerSibling:
    case IntrinsicKind::AsyncWakerSetSibling:
    case IntrinsicKind::AsyncWakerFlags:
    case IntrinsicKind::AsyncWakerSetFlags:
    case IntrinsicKind::AsyncWakerPark:
    case IntrinsicKind::AsyncWakerSetPark:
    case IntrinsicKind::AsyncWakerWaitToken:
    case IntrinsicKind::AsyncWakerSetWaitToken:
    case IntrinsicKind::AsyncWakerGroup:
    case IntrinsicKind::AsyncWakerSetGroup:
    case IntrinsicKind::AsyncWakerResume:
    case IntrinsicKind::AsyncReportBegin:
    case IntrinsicKind::AsyncWakerReport:
    case IntrinsicKind::AsyncFailureCleanupActive:
    case IntrinsicKind::ConstantConstructText:
    case IntrinsicKind::ConstantDestroyChars:
      // The signature says everything.
      break;
    }
    if (flow.basis == Basis::Signature && !flow.incomplete)
      flow.declaration = declarationFor(schemes, use);
  } catch (const std::out_of_range &error) {
    flow = {.incomplete = error.what()};
  }
  return flow;
}

} // namespace lang
