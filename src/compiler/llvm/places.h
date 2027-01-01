#pragma once

#include "parameter_packs.h"
#include "scalar.h"

#include <functional>
#include <map>
#include <optional>
#include <span>
#include <tuple>

namespace lang::native_llvm {

// Physical addresses are separate from the owner places protected by loans.
// All queries execute at the MIR stage that selects/uses the address; dynamic
// projections must never be hoisted to entry or cached across mutations.
class Places final {
public:
  Places(Session &session, llvm::IRBuilder<> &ir, const MirBody &body,
         std::vector<llvm::Value *> &values, Scalars::Guard guard,
         const MirLambdaInstance *lambda = nullptr,
         std::span<const ConcretePackParameter> packs = {});
  // Only the procedural profile resolves guest designators before
  // issuing an ordinary native load or store.
  std::function<llvm::Value *(llvm::Value *, const SemanticType &,
                              llvm::Value *, bool)>
      resolveRaw;
  void allocate(const std::map<SymbolId, llvm::GlobalVariable *> &globals);
  [[nodiscard]] llvm::Value *address(MirPlaceId id);
  [[nodiscard]] llvm::Value *addressPrefix(MirPlaceId id, size_t projections);
  [[nodiscard]] llvm::Value *loan(MirLoanId id);
  void publish(MirLoanId id, llvm::Value *address);
  // PROCEDURAL INDEX INVARIANT. In a procedural unit no element address is
  // ever formed from a runtime index without a bound test that dominates
  // it. index() is the one place such an address is formed (every Index
  // projection and MIR Index operation reaches it), and there it hands the
  // unsigned test (a negative index compares above the length) to
  // proceduralIndex, which either fails at the instruction MIR records,
  // fails InvalidOperands where it stands, or (while a borrow is forming
  // a loan) diverts the out-of-range path so that the loan's slot holds a
  // null marker. A slot that can hold the marker is markable(), and loan(),
  // the one load of a loan slot, tests it before any use: a marked slot
  // reaches markedLoan, which fails InvalidOperands or (while forming a
  // reborrow) diverts again. Native code never dereferences a marked slot.
  std::function<void(llvm::Value *outside, DefinedFailureOutcome outcome)>
      proceduralIndex;
  std::function<void(llvm::Value *marked)> markedLoan;
  void markable(MirLoanId id);
  [[nodiscard]] bool isMarkable(MirLoanId id) const {
    return id < markableLoans.size() && markableLoans[id];
  }
  void parameter(const ParameterLane &lane, llvm::Value *argument,
                 bool indirect);
  void receiver(llvm::Value *address, const SemanticType &type);
  [[nodiscard]] llvm::Value *temporary(const SemanticType &type);
  // Draft RFC 0015: the storage allocated for a root place's exact key, and
  // the slot holding a loan's published address, or null when this body
  // allocated none. Neither emits code.
  [[nodiscard]] llvm::Value *rootStorage(const MirPlace &place) const;
  // The storage root() finds, if this body holds it: rootStorage, or for a
  // name a destructuring introduces, its binding's own storage.
  [[nodiscard]] llvm::Value *heldStorage(const MirPlace &place) const;
  // The storage and declared type of the root that a place projects from.
  [[nodiscard]] std::pair<llvm::Value *, SemanticType>
  rootOf(const MirPlace &place);
  // Every place rooted at this constant is in the request's own copy, whose
  // address `copy` forms where the place is used (it changes on the fill).
  void rebaseConstant(SymbolId symbol, std::function<llvm::Value *()> copy);
  [[nodiscard]] llvm::Value *loanStorage(MirLoanId id) const;
  [[nodiscard]] llvm::Value *load(llvm::Value *address,
                                  const SemanticType &type);
  void store(llvm::Value *value, llvm::Value *address,
             const SemanticType &type);
  [[nodiscard]] llvm::Value *selected(const MirOperand &operand);
  [[nodiscard]] llvm::Value *index(llvm::Value *address,
                                   const SemanticType &type,
                                   llvm::Value *offset, bool checked);
  [[nodiscard]] llvm::Value *arrayValue(llvm::Value *value,
                                        const SemanticType &type);
  [[nodiscard]] llvm::Value *advance(llvm::Value *address,
                                     const SemanticType &pointee,
                                     llvm::Value *offset, bool signedOffset,
                                     bool subtract);
  [[nodiscard]] llvm::Value *difference(llvm::Value *left, llvm::Value *right,
                                        const SemanticType &pointee);

private:
  [[nodiscard]] llvm::GlobalVariable *enumeratorStorage(const MirPlace &place);
  using Key = std::tuple<MirPlaceRootKind, std::size_t, std::size_t>;
  struct Root {
    llvm::Value *address = nullptr;
    SemanticType type = SemanticType::Unknown;
    std::function<llvm::Value *()> formed{};
  };
  Session &session;
  llvm::IRBuilder<> &ir;
  const MirBody &body;
  std::vector<llvm::Value *> &values;
  Scalars::Guard guard;
  const MirLambdaInstance *lambda;
  std::map<Key, Root> roots;
  std::map<HirBindingId, SemanticType> packParameters;
  std::map<std::pair<HirBindingId, std::size_t>, Root> packElements;
  std::vector<llvm::Value *> loans;
  std::vector<bool> markableLoans;
  std::vector<SemanticType> loanTypes;
  std::vector<bool> selectedValues;
  llvm::Value *receiverAddress = nullptr;
  SemanticType receiverType = SemanticType::Unknown;
  [[nodiscard]] static Key key(const MirPlace &place);
  [[nodiscard]] std::optional<std::size_t>
  packElement(const MirPlace &place) const;
  [[nodiscard]] Root root(const MirPlace &place);
  [[nodiscard]] llvm::Value *baseAddress(llvm::Value *address,
                                         SemanticType source,
                                         const BaseSubobjectLayout &path);
  [[nodiscard]] llvm::Value *slot(llvm::Type *type);
};

} // namespace lang::native_llvm
