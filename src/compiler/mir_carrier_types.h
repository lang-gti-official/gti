#pragma once

#include "gti/hir.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <unordered_map>
#include <vector>

namespace lang::mir_detail {

// What a nominal type is made of, as a program's instances record it: whether
// its published traits hold borrowed state, the types of the storage it owns
// (owned fields, bases, payload alternatives), and whether it has no storage
// at all (no field, no concrete base, no compiler-provided storage).
struct MirNominalParts {
  bool found = false;
  bool borrowed = false;
  bool storageless = false;
  std::vector<SemanticType> owned;
};

struct MirTypeHash {
  std::size_t operator()(const SemanticType &type) const {
    std::size_t hash = static_cast<std::size_t>(type.kind);
    const auto mix = [&](std::size_t value) {
      hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
    };
    mix(type.classId);
    mix(type.enumId);
    mix(type.lambdaId);
    mix(type.functionId);
    mix(type.arguments.size());
    for (const auto &argument : type.arguments)
      mix((*this)(argument));
    return hash;
  }
};

// mirHoldsOpaqueBorrows answers for the nominal types a walk reaches, so that
// walks from several types share what they have in common. A negative answer
// is kept only when nothing the walk reached was cut short at a type already
// being walked, whose answer the enclosing walk supplies.
struct MirOpaqueBorrowMemo {
  std::unordered_map<SemanticType, bool, MirTypeHash> answers;
  std::size_t cuts = 0;
};

// RFC 0003 M6. Whether a value of this type may hold a borrow that no
// stored-reference field path describes: in storage of a type argument (the
// elements a source-defined container keeps behind a raw pointer), a payload,
// or an owned field or base that does. Semantics derives the same structural
// fact (holdsOpaqueBorrows) to give such a result a signature contract; MIR
// derives it again from the program's instances. It names no library type.
// Like Rust, it assumes a type argument that holds a borrow is stored, a
// phantom one included, unless the class has no storage at all: an
// interface, a compile-time descriptor or an empty tag keeps no value of its
// type arguments.
template <typename Parts>
[[nodiscard]] bool mirHoldsOpaqueBorrows(const SemanticType &type,
                                         const Parts &parts,
                                         std::vector<SemanticType> &visiting,
                                         MirOpaqueBorrowMemo *memo = nullptr) {
  if (memo != nullptr)
    if (const auto found = memo->answers.find(type);
        found != memo->answers.end())
      return found->second;
  if (std::find(visiting.begin(), visiting.end(), type) != visiting.end()) {
    if (memo != nullptr)
      ++memo->cuts;
    return false;
  }
  // A type argument holds a borrow when it is borrowed state itself (a
  // reference, a carrier, a closure capturing one) or holds one opaquely.
  const std::function<bool(const SemanticType &)> borrowed =
      [&](const SemanticType &element) -> bool {
    switch (element.kind) {
    case SemanticType::Reference:
      return true;
    case SemanticType::TypePack:
      return std::any_of(element.arguments.begin(), element.arguments.end(),
                         borrowed);
    case SemanticType::Array:
      return element.arguments.size() == 1 &&
             borrowed(element.arguments.front());
    case SemanticType::Lambda: {
      const auto captures = element.lambdaCaptureTypes();
      return std::any_of(captures.begin(), captures.end(), borrowed);
    }
    case SemanticType::Class:
    case SemanticType::Enum: {
      // A storageless argument holds nothing, whatever its traits say.
      const MirNominalParts &nominal = parts(element);
      return !nominal.storageless &&
             (nominal.borrowed ||
              mirHoldsOpaqueBorrows(element, parts, visiting, memo));
    }
    default:
      return false;
    }
  };
  switch (type.kind) {
  case SemanticType::Array:
    return type.arguments.size() == 1 &&
           mirHoldsOpaqueBorrows(type.arguments.front(), parts, visiting, memo);
  case SemanticType::Class:
  case SemanticType::Enum: {
    const MirNominalParts &nominal = parts(type);
    if (nominal.storageless)
      return false;
    const std::size_t cuts = memo != nullptr ? memo->cuts : 0;
    visiting.push_back(type);
    bool result =
        std::any_of(type.arguments.begin(), type.arguments.end(), borrowed);
    if (!result) {
      result = std::any_of(nominal.owned.begin(), nominal.owned.end(),
                           [&](const SemanticType &owned) {
                             return owned.kind != SemanticType::Reference &&
                                    owned.kind != SemanticType::RawPointer &&
                                    mirHoldsOpaqueBorrows(owned, parts,
                                                          visiting, memo);
                           });
    }
    visiting.pop_back();
    if (memo != nullptr && (result || memo->cuts == cuts))
      memo->answers.emplace(type, result);
    return result;
  }
  default:
    return false;
  }
}

// Questions about a type's cleanup that depend only on the program's class,
// lambda and enum instances. A body asks them about the same few types many
// times and each answer scans the instances, so the answers are kept. The
// program does not change while a body is lowered.
class MirCarrierTypes {
public:
  explicit MirCarrierTypes(const HirProgram &program) : program(program) {}

  // Whether destroying a value of this type runs cleanup bound to a borrow
  // it carries.
  [[nodiscard]] bool lifecycleBound(const SemanticType &type) {
    if (const auto found = bound.find(type); found != bound.end())
      return found->second;
    const bool answer = computeLifecycleBound(type);
    bound.emplace(type, answer);
    return answer;
  }

  // A carrier's cleanup reads what it holds when its own cleanup is bound,
  // or when it destroys a value whose cleanup does: one of its type
  // arguments, or a field or base it owns. That is whether any type this one
  // reaches is lifecycle-bound.
  [[nodiscard]] bool observing(const SemanticType &type) {
    if (const auto found = observes.find(type); found != observes.end())
      return found->second;
    std::vector<SemanticType> visited;
    const bool answer = reachesBound(type, visited);
    observes.emplace(type, answer);
    return answer;
  }

  // RFC 0003 M6: mirHoldsOpaqueBorrows over this program's instances.
  [[nodiscard]] bool opaqueBorrows(const SemanticType &type) {
    if (const auto found = opaque.find(type); found != opaque.end())
      return found->second;
    std::vector<SemanticType> visiting;
    const bool answer = mirHoldsOpaqueBorrows(
        type,
        [&](const SemanticType &nominal) -> const MirNominalParts & {
          return parts(nominal);
        },
        visiting, &opaqueWalks);
    opaque.emplace(type, answer);
    return answer;
  }

private:
  // A body asks for the parts of the same few types many times, and a scan of
  // every instance for each made the opaque-borrow walk dominate lowering.
  // Instances are indexed by declaration on first use, and answers kept.
  [[nodiscard]] const MirNominalParts &parts(const SemanticType &type) {
    if (const auto found = nominalParts.find(type); found != nominalParts.end())
      return found->second;
    if (!indexed) {
      indexed = true;
      for (const auto &owner : program.classInstances())
        classesById[owner.type.classId].push_back(&owner);
      for (const auto &owner : program.enumDeclarations())
        enumsById[owner.type.enumId].push_back(&owner);
    }
    return nominalParts.emplace(type, computeParts(type)).first->second;
  }

  [[nodiscard]] MirNominalParts computeParts(const SemanticType &type) const {
    static const std::vector<const HirClassInstance *> noClasses;
    static const std::vector<const HirEnum *> noEnums;
    const auto classes = classesById.find(type.classId);
    const auto enums = enumsById.find(type.enumId);
    MirNominalParts result;
    if (type.kind == SemanticType::Class) {
      for (const HirClassInstance *instance :
           classes == classesById.end() ? noClasses : classes->second) {
        const auto &owner = *instance;
        if (owner.type != type)
          continue;
        result.found = true;
        result.borrowed = owner.traits.containsBorrowedState;
        for (const auto &field : owner.fields)
          result.owned.push_back(field.info.type);
        for (const auto &base : owner.bases)
          if (!base.interface)
            result.owned.push_back(base.type);
        result.storageless =
            result.owned.empty() &&
            owner.compilerCapability == CompilerCapabilityTypeKind::None;
        break;
      }
    } else if (type.kind == SemanticType::Enum) {
      for (const HirEnum *declaration :
           enums == enumsById.end() ? noEnums : enums->second) {
        const auto &owner = *declaration;
        if (owner.type != type)
          continue;
        result.found = true;
        result.borrowed = owner.traits.containsBorrowedState;
        if (owner.payload)
          for (const auto &alternative : owner.enumerators)
            result.owned.insert(result.owned.end(),
                                alternative.payloadTypes.begin(),
                                alternative.payloadTypes.end());
        break;
      }
    }
    return result;
  }

  using TypeHash = MirTypeHash;

  [[nodiscard]] bool computeLifecycleBound(const SemanticType &type) {
    for (const auto &owner : program.classInstances())
      if (owner.type == type)
        return owner.lifecycleBoundBorrowCarrier;
    for (const auto &owner : program.lambdaInstances())
      if (owner.type == type)
        return owner.lifecycleBoundBorrowCarrier;
    // A payload enum is lifecycle-bound when any alternative's payload is.
    if (type.kind == SemanticType::Enum)
      for (const auto &owner : program.enumDeclarations())
        if (owner.type == type && owner.payload)
          for (const auto &alternative : owner.enumerators)
            for (const auto &payload : alternative.payloadTypes)
              if (payload != type && lifecycleBound(payload))
                return true;
    return false;
  }

  // The answer is an "or" over every type reached, so a type already
  // visited adds nothing to the walk that reaches it again.
  [[nodiscard]] bool reachesBound(const SemanticType &type,
                                  std::vector<SemanticType> &visited) {
    if (lifecycleBound(type))
      return true;
    if (std::find(visited.begin(), visited.end(), type) != visited.end())
      return false;
    visited.push_back(type);
    if (std::any_of(type.arguments.begin(), type.arguments.end(),
                    [&](const auto &argument) {
                      return reachesBound(argument, visited);
                    }))
      return true;
    for (const auto &owner : program.classInstances()) {
      if (owner.type != type)
        continue;
      // Generated cleanup destroys owned fields and bases, not what a
      // reference or raw pointer field reaches.
      for (const auto &field : owner.fields)
        if (field.info.type.kind != SemanticType::Reference &&
            field.info.type.kind != SemanticType::RawPointer &&
            reachesBound(field.info.type, visited))
          return true;
      for (const auto &base : owner.bases)
        if (!base.interface && reachesBound(base.type, visited))
          return true;
      break;
    }
    // Generated cleanup of a payload enum destroys the active payload.
    if (type.kind == SemanticType::Enum)
      for (const auto &owner : program.enumDeclarations()) {
        if (owner.type != type)
          continue;
        if (owner.payload)
          for (const auto &alternative : owner.enumerators)
            for (const auto &payload : alternative.payloadTypes)
              if (reachesBound(payload, visited))
                return true;
        break;
      }
    return false;
  }

  const HirProgram &program;
  std::unordered_map<SemanticType, bool, TypeHash> bound;
  std::unordered_map<SemanticType, bool, TypeHash> observes;
  std::unordered_map<SemanticType, bool, TypeHash> opaque;
  MirOpaqueBorrowMemo opaqueWalks;
  bool indexed = false;
  std::unordered_map<ClassId, std::vector<const HirClassInstance *>>
      classesById;
  std::unordered_map<EnumId, std::vector<const HirEnum *>> enumsById;
  std::unordered_map<SemanticType, MirNominalParts, TypeHash> nominalParts;
};

} // namespace lang::mir_detail
