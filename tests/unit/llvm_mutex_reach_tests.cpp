// AdmissionTypeIndex::mayHoldMutex follows every edge of a mutex composition,
// settles cycles, and never answers "no" for a type that reaches a mutex.
#include "../../src/compiler/llvm/type_index.h"
#include "unit_test.h"

#include <algorithm>
#include <stdexcept>

namespace {
using namespace lang;
using namespace lang::native_llvm;

void require(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}

struct Rows {
  MirProgram program;

  void type(const SemanticType &type, std::vector<SemanticType> fields,
            CompilerCapabilityTypeKind capability =
                CompilerCapabilityTypeKind::None) {
    auto &rows =
        const_cast<std::vector<MirClassInstance> &>(program.classInstances());
    MirClassInstance row;
    row.id = rows.size() + 1;
    row.type = type;
    row.compilerCapability = capability;
    for (auto &field : fields) {
      row.declaredFields.emplace_back();
      row.declaredFields.back().type = std::move(field);
    }
    rows.push_back(std::move(row));
  }
  void payload(const SemanticType &type, std::vector<SemanticType> fields) {
    auto &rows =
        const_cast<std::vector<MirPayloadEnum> &>(program.payloadEnums());
    MirPayloadEnum row{.declaration = rows.size() + 1, .type = type};
    row.variants.emplace_back();
    row.variants.emplace_back();
    row.variants.back().payloadTypes = std::move(fields);
    rows.push_back(std::move(row));
  }
  void lambda(const SemanticType &type, std::vector<SemanticType> captures) {
    auto &rows =
        const_cast<std::vector<MirLambdaInstance> &>(program.lambdaInstances());
    MirLambdaInstance row;
    row.id = rows.size() + 1;
    row.type = type;
    row.captureTypes = std::move(captures);
    rows.push_back(std::move(row));
  }
};

SemanticType closure(std::size_t id) {
  SemanticType type(SemanticType::Lambda);
  type.lambdaId = id;
  return type;
}
} // namespace

GTI_UNIT_TEST(llvm_mutex_reach) {
  const auto nominal = [](ClassId id) { return SemanticType::classType(id); };
  const auto storage = SemanticType::classType(1, {SemanticType::Int32});
  const auto token = SemanticType::classType(2, {SemanticType::Int32});
  const auto holder = nominal(3), outer = nominal(4), plain = nominal(5);
  const auto node = nominal(6), link = nominal(7);
  const auto lockedNode = nominal(8), lockedLink = nominal(9);
  const auto owning = nominal(10), twice = nominal(11), borrower = nominal(12);
  const auto sum = SemanticType::enumType(1), clear = SemanticType::enumType(2);
  const auto captured = closure(1), empty = closure(2);
  const auto array = [](const SemanticType &type) {
    return SemanticType::arrayOf(type, 2);
  };
  const auto reference = [](const SemanticType &type) {
    return SemanticType::referenceTo(type, AccessMode::ReadOnly);
  };

  Rows rows;
  rows.type(storage, {}, CompilerCapabilityTypeKind::MutexStorage);
  rows.type(token, {}, CompilerCapabilityTypeKind::MutexLockToken);
  rows.type(holder, {SemanticType::Int32, storage});
  rows.type(outer, {plain, holder});
  rows.type(plain, {SemanticType::Int32, clear, empty});
  // A cycle through references without a mutex, and one with.
  rows.type(node, {reference(link), SemanticType::Int32});
  rows.type(link, {reference(node), plain});
  rows.type(lockedNode, {reference(lockedLink)});
  rows.type(lockedLink, {reference(lockedNode), token});
  // An owner is a handle: the composition does not look behind it.
  rows.type(owning, {SemanticType::uniqueOwnerOf(holder)});
  // Every row of a repeated identity counts.
  rows.type(twice, {});
  rows.type(twice, {holder});
  rows.type(borrower, {reference(holder)});
  rows.payload(sum, {SemanticType::Bool, holder});
  rows.payload(clear, {SemanticType::Bool});
  rows.lambda(captured, {SemanticType::Int32, sum});
  rows.lambda(empty, {});

  const std::vector<SemanticType> holding{storage,
                                          token,
                                          holder,
                                          outer,
                                          sum,
                                          captured,
                                          twice,
                                          borrower,
                                          lockedNode,
                                          lockedLink,
                                          reference(storage),
                                          array(holder),
                                          array(array(captured))};
  const std::vector<SemanticType> none{SemanticType::Int32,
                                       plain,
                                       node,
                                       link,
                                       owning,
                                       clear,
                                       empty,
                                       reference(node),
                                       array(plain),
                                       nominal(99),
                                       SemanticType::uniqueOwnerOf(storage)};
  // An answer may not depend on which types were settled before it.
  for (const bool validate : {false, true})
    for (const bool forward : {false, true}) {
      const AdmissionTypeIndex shared(rows.program, validate);
      const auto check = [&](const SemanticType &type, bool expected) {
        const AdmissionTypeIndex fresh(rows.program, validate);
        require(fresh.mayHoldMutex(type) == expected,
                "a first query gave the wrong answer");
        require(shared.mayHoldMutex(type) == expected &&
                    shared.mayHoldMutex(type) == expected,
                "an earlier query changed the answer");
      };
      const auto all = [&](std::vector<SemanticType> types, bool expected) {
        if (!forward)
          std::reverse(types.begin(), types.end());
        for (const auto &type : types)
          check(type, expected);
      };
      all(forward ? holding : none, forward);
      all(forward ? none : holding, !forward);
    }
  return 0;
}
