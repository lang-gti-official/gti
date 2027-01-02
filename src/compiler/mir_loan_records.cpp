#include "mir_loan_records.h"

#include <algorithm>
#include <string>
#include <vector>

namespace lang::mir_detail {
namespace {

// Instructions that give a loan its address. Others only end a loan, or change
// what it permits.
[[nodiscard]] bool makesLoan(const MirInstruction &instruction) {
  switch (instruction.kind) {
  case MirInstructionKind::Compute:
  case MirInstructionKind::Borrow:
  case MirInstructionKind::CallInput:
  case MirInstructionKind::Call:
  case MirInstructionKind::Construct:
  case MirInstructionKind::CallBody:
    return !instruction.tombstone && instruction.loan.has_value();
  default:
    return false;
  }
}

struct Loan {
  const MirInstruction *maker = nullptr;
  MirBlockId block = 0;
  std::size_t makers = 0;
  bool used = false;
  // The first store that keeps the borrow in a variable and names its place.
  const MirInstruction *store = nullptr;
  // The one place that the instructions it is handed to name for it.
  MirPlaceId named = 0;
  bool namedTwice = false;
};

[[nodiscard]] const std::vector<HirBindingId> *
parametersOf(const MirProgram &program, const MirBody &body,
             std::size_t owner) {
  switch (body.kind) {
  case MirBodyKind::Function:
    if (const auto *one = program.findFunctionInstance(owner))
      return &one->parameterBindings;
    break;
  case MirBodyKind::Constructor:
    if (const auto *one = program.findConstructorInstance(owner))
      return &one->parameterBindings;
    break;
  case MirBodyKind::Lambda:
    if (const auto *one = program.findLambda(owner))
      return &one->parameterBindings;
    break;
  default:
    break;
  }
  return nullptr;
}

// Whether a loan of `one` also lends `other`: the same place, or the object
// that a reference in it refers to.
[[nodiscard]] bool sameObject(const MirPlace &one, const MirPlace &other) {
  if (one.id == other.id)
    return true;
  return one.type.kind == SemanticType::Reference && one.root == other.root &&
         one.binding == other.binding && one.symbol == other.symbol &&
         one.capture == other.capture && one.temporary == other.temporary &&
         one.value == other.value && one.loan == other.loan &&
         other.projections.size() == one.projections.size() + 1 &&
         other.projections.back().kind == MirProjectionKind::Dereference &&
         std::equal(one.projections.begin(), one.projections.end(),
                    other.projections.begin());
}

// Whether two places are one storage. A place below a borrowed object starts at
// its loan, or at the variable that the loan was stored in.
[[nodiscard]] bool sameStorage(const MirBody &body, const MirPlace &one,
                               const MirPlace &other, MirLoanId loan) {
  if (one.id == other.id)
    return true;
  const auto *throughLoan = one.root == MirPlaceRootKind::Loan ? &one : &other;
  const auto *throughVariable = throughLoan == &one ? &other : &one;
  if (throughLoan->root != MirPlaceRootKind::Loan ||
      throughLoan->loan != loan ||
      throughVariable->root != MirPlaceRootKind::Binding ||
      throughVariable->projections.empty() ||
      throughVariable->projections.front().kind !=
          MirProjectionKind::Dereference ||
      !std::equal(throughLoan->projections.begin(),
                  throughLoan->projections.end(),
                  throughVariable->projections.begin() + 1,
                  throughVariable->projections.end()))
    return false;
  for (const MirBlock &block : body.blocks)
    for (const MirInstruction &store : block.instructions) {
      if (store.tombstone || store.kind != MirInstructionKind::Initialize ||
          !store.destination || store.operands.size() != 1 ||
          store.operands.front().loan != loan)
        continue;
      const MirPlace *filled = body.findPlace(*store.destination);
      if (filled && filled->root == MirPlaceRootKind::Binding &&
          filled->binding == throughVariable->binding)
        return true;
    }
  return false;
}

// The value that a borrow is made for. A return names it where the borrow does
// not.
[[nodiscard]] MirValueId borrowedValue(const MirBody &body,
                                       const MirOperand &operand,
                                       const MirLoan &loan) {
  if (operand.value != 0)
    return operand.value;
  MirValueId value = 0;
  for (const MirBlock &block : body.blocks) {
    const MirTerminator &end = block.terminator;
    if (end.returnLoan != loan.id)
      continue;
    if (value != 0 || !end.value)
      return 0;
    value = end.value->value;
  }
  return value;
}

// Whether the instruction only notes what a copied value borrows. The value was
// read through a loan made for the same expression, and the operand names what
// is stored in the object behind that loan. A stored loan of the caller has no
// address, so nothing may read the address of the new loan.
[[nodiscard]] bool copiedOutOfCarrier(const MirBody &body,
                                      const MirInstruction &borrow,
                                      const MirLoan &loan, bool addressRead) {
  const MirOperand &operand = borrow.operands.front();
  if (addressRead || borrow.result || loan.storedField != 0)
    return false;
  const MirValue *copy = body.findValue(borrowedValue(body, operand, loan));
  const MirBlock *block =
      copy ? body.findBlock(copy->definitionBlock) : nullptr;
  if (!block)
    return false;
  const auto load = std::ranges::find(block->instructions, copy->definition,
                                      &MirInstruction::id);
  if (load == block->instructions.end() || load->tombstone ||
      load->kind != MirInstructionKind::Load || load->result != copy->id ||
      load->operands.size() != 1 ||
      load->operands.front().kind != MirOperandKind::Copy)
    return false;
  const MirPlace *read = body.findPlace(load->operands.front().place);
  const MirLoan *through = read && read->root == MirPlaceRootKind::Loan
                               ? body.findLoan(read->loan)
                               : nullptr;
  return through && through->storedDependency == operand.loan &&
         borrow.hirValue != 0 && through->producedBy == borrow.hirValue;
}

} // namespace

const MirPlace *referentBehindCarrier(const MirBody &body,
                                      const MirOperand &operand,
                                      const MirLoan &produced) {
  if (operand.kind != MirOperandKind::Loan || operand.place)
    return nullptr;
  const auto *provenance = body.findLoan(operand.loan);
  if (!provenance || provenance->source == 0 || produced.source == 0 ||
      produced.parent != provenance->id)
    return nullptr;
  const auto *carrier = body.findPlace(provenance->source);
  const auto *referent = body.findPlace(produced.source);
  if (!carrier || !referent || referent->type != operand.type)
    return nullptr;
  if (carrier->type != operand.type)
    return referent;
  // A construction or call that produces the provenance loan publishes its
  // own result under it -- the carrier -- whatever referent the loan names
  // as its source.
  for (const auto &block : body.blocks)
    for (const auto &stage : block.instructions)
      if (!stage.tombstone && stage.loan == provenance->id &&
          (stage.kind == MirInstructionKind::Construct ||
           stage.kind == MirInstructionKind::Call ||
           stage.kind == MirInstructionKind::CallBody) &&
          stage.info.type != operand.type)
        return referent;
  return nullptr;
}

MirVerificationResult verifyMirLoanRecords(const MirProgram &program,
                                           const MirBody &body,
                                           std::size_t owner) {
  MirVerificationResult result;
  const auto refuse = [&](const MirLoan &loan, std::string message,
                          const Loan &known) {
    result.errors.push_back({.bodyKind = body.kind,
                             .owner = owner,
                             .block = known.block,
                             .instruction = known.maker ? known.maker->id : 0,
                             .message = "loan " + std::to_string(loan.id) +
                                        " " + std::move(message)});
  };

  std::vector<Loan> loans(body.loans.size() + 1);
  const auto use = [&](const MirOperand &operand) {
    if (operand.loan != 0 && operand.loan < loans.size())
      loans[operand.loan].used = true;
  };
  const auto handTo = [&](const MirOperand &operand) {
    if (operand.kind != MirOperandKind::Loan || operand.place == 0 ||
        operand.loan == 0 || operand.loan >= loans.size())
      return;
    Loan &handed = loans[operand.loan];
    if (handed.named != 0 && handed.named != operand.place)
      handed.namedTwice = true;
    handed.named = operand.place;
  };
  const auto useAll = [&](const std::vector<MirOperand> &operands) {
    std::for_each(operands.begin(), operands.end(), use);
  };
  for (const MirPlace &place : body.places)
    if (place.root == MirPlaceRootKind::Loan && place.loan < loans.size())
      loans[place.loan].used = true;
  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.tombstone)
        continue;
      useAll(instruction.operands);
      if (instruction.receiver)
        use(*instruction.receiver);
      // One that makes a loan itself names the parent, and borrows from there.
      if (!instruction.loan ||
          (!instruction.operands.empty() &&
           instruction.operands.front().kind == MirOperandKind::Loan &&
           instruction.operands.front().loan == *instruction.loan)) {
        std::ranges::for_each(instruction.operands, handTo);
        if (instruction.receiver)
          handTo(*instruction.receiver);
      }
      if (makesLoan(instruction) && *instruction.loan < loans.size()) {
        Loan &made = loans[*instruction.loan];
        ++made.makers;
        made.maker = &instruction;
        made.block = block.id;
      }
      if (instruction.kind == MirInstructionKind::Initialize &&
          instruction.operands.size() == 1 && instruction.destination &&
          instruction.operands.front().place != 0 &&
          instruction.operands.front().loan < loans.size() &&
          !loans[instruction.operands.front().loan].store)
        loans[instruction.operands.front().loan].store = &instruction;
    }
    const auto pass = [&](const std::vector<MirOperand> &arguments) {
      useAll(arguments);
      std::ranges::for_each(arguments, handTo);
    };
    if (block.terminator.value)
      pass({*block.terminator.value});
    pass(block.terminator.targetArguments);
    pass(block.terminator.elseArguments);
    for (const MirSwitchTarget &target : block.terminator.switchTargets)
      pass(target.arguments);
  }

  const auto *parameters = parametersOf(program, body, owner);
  const auto isParameter = [&](HirBindingId binding) {
    return parameters && std::find(parameters->begin(), parameters->end(),
                                   binding) != parameters->end();
  };
  for (const MirLoan &loan : body.loans) {
    if (loan.id == 0 || loan.id >= loans.size())
      continue;
    const Loan &known = loans[loan.id];
    const MirPlace *source = body.findPlace(loan.source);
    if (!source)
      continue; // Refused by the checks of its shape.

    if (loan.entry) {
      if (known.makers != 0) {
        refuse(loan, "of the caller is made by the body", known);
        continue;
      }
      // An argument goes into the slot of every loan that names its parameter
      // as a carrier. Stored loans get no argument: a constructor reads their
      // source, which the native judgment compares with the initializer. A
      // closure's own loan of a capture gets its address from the closure.
      if (loan.kind == MirLoanKind::Stored)
        continue;
      const bool capture =
          source->root == MirPlaceRootKind::Symbol && source->capture != 0;
      const auto brought = std::ranges::count_if(loan.carriers, isParameter);
      if (capture ? brought != 0
                  : source->root != MirPlaceRootKind::Binding ||
                        !isParameter(source->binding) || brought != 1 ||
                        std::ranges::count(loan.carriers, source->binding) != 1)
        refuse(loan,
               "of the caller does not name the parameter that brings it in",
               known);
      continue;
    }

    // An optimized body can keep the record of a loan that it no longer makes.
    if (known.makers > 1 || (known.makers == 0 && known.used)) {
      refuse(loan, "is not made by exactly one instruction", known);
      continue;
    }
    if (!known.maker || known.maker->kind != MirInstructionKind::Borrow ||
        known.maker->operands.size() != 1)
      continue;
    const MirOperand &operand = known.maker->operands.front();

    // A selected payload has its address in the value of the selection, which
    // the checks of its shape compare with the instruction.
    if (loan.referenceSelection)
      continue;

    // Without a place, the address is the one in the slot of the operand's
    // loan. That loan is the parent, or it was made for the value that the
    // instruction borrows. The sources can differ then: a returned borrow names
    // its owner only. If no loan was made for the value, both lend one object.
    if (operand.kind == MirOperandKind::Loan && operand.place == 0 &&
        operand.loan != loan.parent &&
        !copiedOutOfCarrier(body, *known.maker, loan, known.used)) {
      const MirLoan *from = body.findLoan(operand.loan);
      const auto madeForValue = [&](const MirLoan &one) {
        return !one.entry && one.id != loan.id && known.maker->hirValue != 0 &&
               one.producedBy == known.maker->hirValue;
      };
      const MirPlace *lender = from ? body.findPlace(from->source) : nullptr;
      if (!lender || from->id == loan.id ||
          (!madeForValue(*from) &&
           (std::ranges::any_of(body.loans, madeForValue) ||
            !sameObject(*lender, *source)))) {
        refuse(loan, "is not borrowed from the loan of its value", known);
        continue;
      }
    }

    // With a place, the address is the one of that place. The native judgment
    // takes the place from the first store of the borrow, or the one that all
    // its users name. If they name several, it takes the borrow's own.
    const MirPlaceId judged = known.store
                                  ? known.store->operands.front().place
                                  : (known.namedTwice ? 0 : known.named);
    if (const MirPlace *lent = body.findPlace(operand.place);
        lent && judged != 0 && !known.maker->result) {
      const MirPlace *place = body.findPlace(judged);
      if (!place || (!sameStorage(body, *place, *lent, operand.loan) &&
                     !sameObject(*lent, *place))) {
        refuse(loan, "does not borrow the place that its users name", known);
        continue;
      }
    }

    // Code generation takes the address from the source where the borrow names
    // the loan of a carrier and no place. The native judgment takes the place
    // from the first store of the borrow.
    const MirPlace *referent = referentBehindCarrier(body, operand, loan);
    if (!referent || !known.store)
      continue;
    const MirPlace *stored =
        body.findPlace(known.store->operands.front().place);
    if (!stored || !sameStorage(body, *stored, *referent, operand.loan))
      refuse(loan, "does not name the place that its first store keeps", known);
  }
  return result;
}

} // namespace lang::mir_detail
