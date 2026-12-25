#pragma once

#include "gti/mir.h"
#include "type_hash.h"

#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace lang::native_llvm {
// Built once for a sealed admission plan; owns keys and borrows rows from that
// immutable program. Class matches retain source order and duplicates. Enum
// lookups retain MirProgram's first-match rule, including malformed duplicates.
class AdmissionTypeIndex final {
public:
  AdmissionTypeIndex(const MirProgram &program, bool validate)
      : program(program), validate(validate) {
    for (const auto &row : program.classInstances())
      classRows[row.type].push_back(&row);
    for (const auto &row : program.payloadEnums())
      payloadRows.try_emplace(row.type, &row);
    for (const auto &row : program.integralEnums())
      integralRows.try_emplace(row.type, &row);
  }

  std::span<const MirClassInstance *const>
  classes(const SemanticType &type) const {
    const auto found = classRows.find(type);
    const std::span<const MirClassInstance *const> result =
        found == classRows.end() ? std::span<const MirClassInstance *const>{}
                                 : found->second;
    if (validate) {
      std::size_t index = 0;
      for (const auto &row : program.classInstances())
        if (row.type == type) {
          if (index == result.size() || result[index++] != &row)
            mismatch("classes", type);
        }
      if (index != result.size())
        mismatch("classes", type);
    }
    return result;
  }

  const MirPayloadEnum *payloadEnum(const SemanticType &type) const {
    const auto found = payloadRows.find(type);
    const auto *result = found == payloadRows.end() ? nullptr : found->second;
    if (validate && result != program.findPayloadEnum(type))
      mismatch("payload-enum", type);
    return result;
  }

  const MirIntegralEnum *integralEnum(const SemanticType &type) const {
    const auto found = integralRows.find(type);
    const auto *result = found == integralRows.end() ? nullptr : found->second;
    if (validate && result != program.findIntegralEnum(type))
      mismatch("integral-enum", type);
    return result;
  }

  // Whether mutex storage or a lock token may be reached from `type` along the
  // edges mutexComposition follows. The answer over-approximates: duplicate
  // rows, borrowing captures and shapes that walk rejects all count, so false
  // proves that no composition exists while true proves nothing. Each type is
  // settled once for the whole plan. The index belongs to one admission
  // thread.
  bool mayHoldMutex(const SemanticType &type) const {
    if (const auto known = mutexReach.find(type); known != mutexReach.end())
      return known->second;
    // Collect every unsettled type reachable from the query, then carry a
    // positive answer back along the edges. Whatever remains, cycles
    // included, reaches no mutex.
    std::vector<SemanticType> found{type};
    std::vector<std::vector<std::size_t>> users(1);
    std::unordered_map<SemanticType, std::size_t, TypeBucketHash> positions{
        {type, 0}};
    std::vector<std::size_t> reaching;
    for (std::size_t index = 0; index < found.size(); ++index) {
      const SemanticType selected = found[index];
      const auto edge = [&](const SemanticType &target) {
        if (const auto known = mutexReach.find(target);
            known != mutexReach.end()) {
          if (known->second)
            reaching.push_back(index);
          return;
        }
        const auto [position, added] =
            positions.try_emplace(target, found.size());
        if (added) {
          found.push_back(target);
          users.emplace_back();
        }
        users[position->second].push_back(index);
      };
      if (selected.kind == SemanticType::Reference ||
          selected.kind == SemanticType::Array)
        for (const auto &argument : selected.arguments)
          edge(argument);
      if (const auto *payload = payloadEnum(selected))
        for (const auto &variant : payload->variants)
          for (const auto &element : variant.payloadTypes)
            edge(element);
      if (selected.kind == SemanticType::Lambda)
        for (const auto &row : program.lambdaInstances())
          if (row.type == selected)
            for (const auto &capture : row.captureTypes)
              edge(capture);
      if (selected.kind == SemanticType::Class)
        for (const auto *row : classes(selected)) {
          if (row->compilerCapability ==
                  CompilerCapabilityTypeKind::MutexStorage ||
              row->compilerCapability ==
                  CompilerCapabilityTypeKind::MutexLockToken)
            reaching.push_back(index);
          for (const auto &field : row->declaredFields)
            edge(field.type);
        }
    }
    std::vector<bool> holds(found.size());
    while (!reaching.empty()) {
      const std::size_t index = reaching.back();
      reaching.pop_back();
      if (holds[index])
        continue;
      holds[index] = true;
      reaching.insert(reaching.end(), users[index].begin(), users[index].end());
    }
    for (std::size_t index = 0; index < found.size(); ++index)
      mutexReach.emplace(std::move(found[index]), holds[index]);
    return holds.front();
  }

  // Whether answers derived from the index are checked against the program.
  bool validates() const { return validate; }

private:
  [[noreturn]] static void mismatch(const char *query,
                                    const SemanticType &type) {
    throw std::logic_error(
        std::string("LLVM admission type index mismatch for ") + query +
        " (kind " + std::to_string(type.kind) + ", class " +
        std::to_string(type.classId) + ", enum " + std::to_string(type.enumId) +
        ")");
  }
  const MirProgram &program;
  bool validate;
  std::unordered_map<SemanticType, std::vector<const MirClassInstance *>,
                     TypeBucketHash>
      classRows;
  std::unordered_map<SemanticType, const MirPayloadEnum *, TypeBucketHash>
      payloadRows;
  std::unordered_map<SemanticType, const MirIntegralEnum *, TypeBucketHash>
      integralRows;
  mutable std::unordered_map<SemanticType, bool, TypeBucketHash> mutexReach;
};
} // namespace lang::native_llvm
