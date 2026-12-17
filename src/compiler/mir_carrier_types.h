#pragma once

#include "gti/hir.h"

#include <algorithm>
#include <cstddef>
#include <unordered_map>
#include <vector>

namespace lang::mir_detail {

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

private:
  struct TypeHash {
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
    return false;
  }

  const HirProgram &program;
  std::unordered_map<SemanticType, bool, TypeHash> bound;
  std::unordered_map<SemanticType, bool, TypeHash> observes;
};

} // namespace lang::mir_detail
