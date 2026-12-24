#include "storage_facts.h"

#include "session.h"

#include <algorithm>
#include <array>

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/SHA256.h"

namespace lang::native_llvm {
namespace {

// Writes a datum so that equal text means equal bytes and equal relocations,
// whatever the module calls its types and constants.
class Facts {
public:
  Facts(const Session &session,
        const llvm::DenseMap<const llvm::GlobalVariable *, SymbolId> &symbols,
        LlvmStorage &row)
      : session(session), symbols(symbols), row(row) {}

  void number(std::uint64_t value) {
    std::array<std::uint8_t, 8> bytes;
    for (auto &byte : bytes) {
      byte = static_cast<std::uint8_t>(value);
      value >>= 8;
    }
    hash.update(bytes);
  }
  void type(const llvm::Type &value) {
    number(value.getTypeID());
    if (const auto *integer = llvm::dyn_cast<llvm::IntegerType>(&value)) {
      number(integer->getBitWidth());
    } else if (const auto *array = llvm::dyn_cast<llvm::ArrayType>(&value)) {
      number(array->getNumElements());
      type(*array->getElementType());
    } else if (const auto *record = llvm::dyn_cast<llvm::StructType>(&value)) {
      if (record->isOpaque())
        return unknown();
      number(record->isPacked());
      number(record->getNumElements());
      for (const auto *element : record->elements())
        type(*element);
    } else if (const auto *pointer =
                   llvm::dyn_cast<llvm::PointerType>(&value)) {
      number(pointer->getAddressSpace());
    } else if (const auto *vector =
                   llvm::dyn_cast<llvm::FixedVectorType>(&value)) {
      number(vector->getNumElements());
      type(*vector->getElementType());
    } else if (!value.isFloatingPointTy()) {
      unknown();
    }
  }
  void constant(const llvm::Constant &value) {
    number(value.getValueID());
    if (const auto *global = llvm::dyn_cast<llvm::GlobalVariable>(&value)) {
      if (const auto found = symbols.find(global); found != symbols.end()) {
        number(row.references.size());
        row.references.push_back({.storage = found->second});
        return;
      }
      // A constant of no lasting identity: what it holds stands for it.
      if (!global->isConstant() || !global->hasInitializer())
        return unknown();
      const auto [seen, first] =
          constants.try_emplace(global, constants.size());
      number(seen->second);
      if (first)
        datum(*global);
      return;
    }
    if (const auto *function = llvm::dyn_cast<llvm::Function>(&value)) {
      if (const auto address = session.bodyOf(*function)) {
        number(row.references.size());
        row.references.push_back({.body = *address});
      } else {
        unknown();
      }
      return;
    }
    type(*value.getType());
    if (const auto *data =
            llvm::dyn_cast<llvm::ConstantDataSequential>(&value)) {
      const auto bytes = data->getRawDataValues();
      number(bytes.size());
      hash.update(bytes);
    } else if (const auto *integer =
                   llvm::dyn_cast<llvm::ConstantInt>(&value)) {
      bits(integer->getValue());
    } else if (const auto *real = llvm::dyn_cast<llvm::ConstantFP>(&value)) {
      bits(real->getValueAPF().bitcastToAPInt());
    } else if (llvm::isa<llvm::ConstantAggregate>(value)) {
      operands(value);
    } else if (const auto *expression =
                   llvm::dyn_cast<llvm::ConstantExpr>(&value)) {
      number(expression->getOpcode());
      if (const auto *offset = llvm::dyn_cast<llvm::GEPOperator>(expression))
        type(*offset->getSourceElementType());
      operands(value);
    } else if (!llvm::isa<llvm::ConstantPointerNull,
                          llvm::ConstantAggregateZero, llvm::UndefValue>(
                   value)) {
      unknown();
    }
  }
  void datum(const llvm::GlobalVariable &global) {
    number(global.isConstant());
    number(global.getThreadLocalMode());
    number(global.getAddressSpace());
    number(global.getAlign().valueOrOne().value());
    type(*global.getValueType());
    if (!global.hasInitializer()) {
      // Native storage, which its external symbol names.
      if (!global.hasExternalLinkage())
        return unknown();
      number(global.getName().size());
      hash.update(global.getName());
      return;
    }
    constant(*global.getInitializer());
  }
  void unknown() { known = false; }
  void finish() {
    if (known)
      row.facts = llvm::toHex(hash.final());
  }

private:
  void bits(const llvm::APInt &value) {
    number(value.getBitWidth());
    for (unsigned i = 0; i < value.getNumWords(); ++i)
      number(value.getRawData()[i]);
  }
  void operands(const llvm::Constant &value) {
    number(value.getNumOperands());
    for (const auto &operand : value.operands())
      constant(*llvm::cast<llvm::Constant>(operand.get()));
  }

  const Session &session;
  const llvm::DenseMap<const llvm::GlobalVariable *, SymbolId> &symbols;
  LlvmStorage &row;
  llvm::DenseMap<const llvm::GlobalVariable *, std::size_t> constants;
  llvm::SHA256 hash;
  bool known = true;
};

} // namespace

std::vector<LlvmStorage>
storageFacts(const Session &session,
             const std::map<SymbolId, llvm::GlobalVariable *> &globals) {
  llvm::DenseMap<const llvm::GlobalVariable *, SymbolId> symbols;
  for (const auto &[symbol, global] : globals)
    symbols.try_emplace(global, symbol);
  std::vector<LlvmStorage> result;
  result.reserve(globals.size());
  const auto &mir = session.program().mir();
  for (const auto &[symbol, global] : globals) {
    auto &row = result.emplace_back(LlvmStorage{.symbol = symbol});
    Facts facts(session, symbols, row);
    facts.datum(*global);
    if (const auto *declared = session.program().findSymbol(symbol)) {
      facts.number(static_cast<unsigned>(declared->kind));
      facts.number(declared->mutableBinding);
      facts.number(declared->internalLinkage);
    } else {
      facts.unknown();
    }
    const auto &steps = mir.programInitializationPlan().steps;
    if (const auto step = std::ranges::find(
            steps, symbol, &MirProgramInitializationStep::symbol);
        step != steps.end()) {
      facts.number(static_cast<unsigned>(step->storageKind));
      facts.number(static_cast<unsigned>(step->role));
      facts.number(static_cast<unsigned>(step->dataInitialization));
      facts.number(step->requiresActiveCleanup);
      facts.number(step->nativeRetirement.has_value());
      facts.number(step->sourceCleanup.has_value());
    }
    const auto &locals = mir.threadLocalStorage();
    if (const auto local =
            std::ranges::find(locals, symbol, &MirThreadLocalStorage::symbol);
        local != locals.end())
      facts.number(local->dataInitializer.has_value());
    facts.finish();
  }
  return result;
}

} // namespace lang::native_llvm
