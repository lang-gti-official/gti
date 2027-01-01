#pragma once

#include "gti/semantic_model.h"

#include <algorithm>
#include <tuple>
#include <vector>

namespace lang::detail {

// A request-local receipt from final semantic selection. It records no lifetime
// validity and is never exported, cached, or used by ordinary acceptance.
struct ComparisonCallInput {
  const Expr *expression = nullptr;
  SemanticType type = SemanticType::Unknown;
  ValueCategory category = ValueCategory::Value;
  AccessMode access = AccessMode::ReadOnly;
  SymbolId symbol = 0;
  std::optional<PlaceKey> place;
  bool operator==(const ComparisonCallInput &) const = default;
};

struct ComparisonCallSuppliers {
  std::size_t snapshot = 0;
  const Call *call = nullptr;
  ResolvedCallInfo selection;
  SemanticType lambdaType = SemanticType::Unknown;
  ComparisonCallInput receiver;
  std::vector<ComparisonCallInput> arguments;
};

inline ResolvedCallInfo
comparisonOperatorSupplierSelection(const ResolvedOperatorInfo &op) {
  return {.function = op.function,
          .declaration = op.declaration,
          .returnType = op.returnType,
          .parameterTypes = op.parameterTypes,
          .typeArguments = op.typeArguments,
          .borrowOrigin = op.borrowOrigin,
          .borrowArgument = op.borrowArgument,
          .borrowAccess = op.borrowAccess,
          .borrowArguments = op.borrowArguments,
          .borrowFields = op.borrowFields,
          .returnedTextReference = op.returnedTextReference,
          .dispatch = op.dispatch,
          .dispatchOwner = op.dispatchOwner,
          .receiverMode = op.receiverMode,
          .ephemeralBorrowArguments = op.ephemeralBorrowArguments};
}

inline bool comparisonSupplierSelectionEqual(const ResolvedCallInfo &a,
                                             const ResolvedCallInfo &b) {
  const auto key = [](const auto &v) {
    return std::tie(
        v.function, v.declaration, v.returnType, v.parameterTypes,
        v.typeArguments, v.valueArguments, v.borrowOrigin, v.borrowArgument,
        v.borrowAccess, v.borrowArguments, v.borrowFields, v.borrowPlace,
        v.returnedTextReference, v.dispatch, v.dispatchOwner, v.receiverMode,
        v.argumentReceiver, v.intrinsic, v.provisionalRequirement,
        v.provisionalTextRelays, v.neverReturns, v.noNormalBorrowResult,
        v.dependentTextPublication, v.dependentTextReturn,
        v.ephemeralBorrowArguments, v.defaultArguments,
        v.retainedReceiverProjection, v.retainedReceiverOwner,
        v.functionPointerFunction, v.functionPointerLambda);
  };
  return key(a) == key(b);
}

inline bool comparisonSupplierFlagsComplete(const ResolvedCallInfo &v,
                                            bool targetInProgress) {
  return !targetInProgress && !v.provisionalRequirement &&
         !v.provisionalTextRelays && !v.neverReturns &&
         !v.noNormalBorrowResult && !v.nativeCalleeType &&
         !v.restoresReferenceResult && v.restoredBorrowFields.empty() &&
         v.checkedArguments.empty() && v.defaultArguments.empty() &&
         v.ephemeralBorrowArguments.empty() &&
         v.dispatch == CallDispatch::Static &&
         v.borrowOrigin != BorrowOriginKind::None;
}

inline bool
comparisonSupplierReceiptMatches(const ComparisonCallSuppliers &receipt,
                                 const ComparisonCallSuppliers &current,
                                 bool targetInProgress) {
  return receipt.call && receipt.call == current.call &&
         receipt.snapshot == current.snapshot &&
         comparisonSupplierFlagsComplete(current.selection, targetInProgress) &&
         comparisonSupplierSelectionEqual(receipt.selection,
                                          current.selection) &&
         receipt.lambdaType == current.lambdaType &&
         receipt.receiver == current.receiver &&
         receipt.arguments == current.arguments;
}

// The nested-carrier continuation deliberately supports only an independently
// selected supplier. A field inventory must agree with the canonical complete
// constructor contract; contextual dependencies are checked by its caller.
inline bool
comparisonSingleConstructionSupplier(const ResolvedConstructionInfo &v,
                                     const ConstructorInfo &target,
                                     bool targetInProgress) {
  const auto sole = [&](const auto &indices) {
    return indices.empty() ||
           (indices.size() == 1 && indices.front() == v.borrowArgument);
  };
  return !targetInProgress && v.constructor && target.id == v.constructor &&
         v.declaration && target.declaration == v.declaration &&
         v.constructedType.kind == SemanticType::Class &&
         target.owner == v.constructedType.classId && !v.generatedDefault &&
         !v.dependentTextPublication && v.borrowAccess == target.borrowAccess &&
         v.borrowOrigin == BorrowOriginKind::Argument &&
         target.borrowParameter == v.borrowArgument &&
         v.borrowArgument < v.parameterTypes.size() &&
         !target.parameterTypes.empty() && !target.parameterPack &&
         target.parameterTypes == v.parameterTypes && sole(v.borrowArguments) &&
         sole(target.borrowParameters) &&
         (target.completeBorrow
              ? v.borrowFields == target.completeBorrow->dependencies
              : v.borrowFields.empty()) &&
         std::all_of(
             v.borrowFields.begin(), v.borrowFields.end(),
             [&](const auto &field) {
               return field.origin == BorrowOriginKind::Argument &&
                      field.parameter == v.borrowArgument;
             }) &&
         v.ephemeralBorrowArguments.empty();
}

} // namespace lang::detail
