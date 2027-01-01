// Turn a judgment on the diagnostic program into compiler diagnostics while
// its source and body identities still belong to the same analysis.
#include "gti/region_check.h"

#include "diagnostic_registry.h"
#include "mir_invocation_queries.h"
#include "mir_text_contracts.h"
#include "regions/body.h"
#include "regions/suggestion.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <tuple>

namespace lang {
std::optional<SourceSpan> regionDeclaration(const HirProgram &hir,
                                            MirBodyAddress address) {
  const auto named = [](const auto *instance) -> std::optional<SourceSpan> {
    if (instance && instance->source)
      return tokenSpan(instance->source->name());
    return std::nullopt;
  };
  switch (address.kind) {
  case MirBodyKind::Function:
    return named(hir.findFunctionInstance(address.owner));
  case MirBodyKind::Constructor:
    return named(hir.findConstructorInstance(address.owner));
  case MirBodyKind::Destructor:
    return named(hir.findDestructorInstance(address.owner));
  case MirBodyKind::Lambda:
    if (const auto *lambda = hir.findLambda(address.owner);
        lambda && lambda->source)
      return tokenSpan(lambda->source->bracket());
    break;
  case MirBodyKind::FieldInitializers:
  case MirBodyKind::StaticFieldInitializers:
    if (address.owner && address.owner <= hir.classInstances().size())
      return named(&hir.classInstances()[address.owner - 1]);
    break;
  case MirBodyKind::ThreadLocalInitializer:
    for (const auto &storage : hir.threadLocalStorage())
      if (storage.symbol == address.owner && storage.source)
        return tokenSpan(storage.source->name());
    break;
  case MirBodyKind::Module:
  case MirBodyKind::HostedStartup:
    break;
  }
  return std::nullopt;
}

namespace {
using Key = std::pair<MirBodyKind, std::size_t>;

// Whether what is borrowed ends while something still needs the borrow.
bool ends(const RegionCheckError &error) {
  return error.kind == "destroyed-while-borrowed";
}

// Whether the borrow leaves the body although a destructor that runs on the way
// out can still write to what is borrowed. Nothing that is borrowed ends.
bool outlivesDestructor(const RegionCheckError &error) {
  return ends(error) && !error.destroyer.empty() &&
         (error.returned || error.laterReturn || error.store);
}

// Whether an override keeps what it was passed. Lifetimes on the override alone
// do not help, because calls go through the base.
bool overrideKeeps(const RegionCheckError &error) {
  return error.overriding ||
         (error.inOverride && !error.lender.empty() &&
          (error.kind == "not-static" ||
           (error.kind == "relation-missing" && !error.keeper.empty())));
}

// What a signature or a base method leaves out.
std::string relationMessage(const RegionCheckError &error) {
  const auto quoted = [](const std::string &name) { return "'" + name + "'"; };
  if (overrideKeeps(error)) {
    if (error.overriding && error.returned)
      return "This override's result does not live as long as the result of "
             "the "
             "method it overrides.";
    return "An override cannot keep text or references it was passed, because "
           "a call through the base type cannot tell that it does.";
  }
  if (!error.lender.empty() && !error.keeper.empty())
    return error.lender == error.keeper
               ? "This stores one borrow of " + quoted(error.lender) +
                     " in place of another, but the function's lifetimes do "
                     "not say that it lives as long."
               : "This stores " + quoted(error.lender) + " in " +
                     quoted(error.keeper) +
                     ", but the function's lifetimes do not say that " +
                     quoted(error.lender) + " lives as long as what " +
                     quoted(error.keeper) + " holds.";
  if (!error.lender.empty())
    return "The result can borrow from " + quoted(error.lender) +
           ", but the function's lifetimes do not say so.";
  if (!error.keeper.empty())
    return "What the result borrows must live as long as what " +
           quoted(error.keeper) +
           " holds, but the function's lifetimes do not say so.";
  return "Missing lifetime relation: " + error.message + ".";
}

constexpr std::string_view oneLifetimeMessage =
    "This callable takes borrows of one lifetime only, such as 'static', but "
    "it can be called with shorter ones.";
constexpr std::string_view oneLifetimeHint =
    "Use a function whose parameters name no lifetime.";

std::string conflictMessage(const RegionCheckError &error) {
  using Access = RegionCheckError::Access;
  if (error.kind == callableForOneLifetimeKind)
    return std::string(oneLifetimeMessage);
  if (error.kind == "relation-missing")
    return relationMessage(error);
  if (error.kind == "not-static" && error.inOverride && overrideKeeps(error))
    return relationMessage(error);
  if (error.kind == "not-static")
    return "This use requires a borrow with static lifetime.";
  if (outlivesDestructor(error))
    return error.returned || error.laterReturn
               ? "Cannot return a borrow of storage that a destructor may "
                 "still change as the function returns."
               : "Cannot store a borrow that outlives the function: a "
                 "destructor may still change what it refers to when the "
                 "function returns.";
  if (error.returned || error.kind == "lifetime-too-short") {
    if (error.persistent == RegionCheckError::Persistent::Global)
      return "A borrow of a mutable global cannot leave this function, because "
             "other code can change the global while it is held.";
    if (error.persistent == RegionCheckError::Persistent::ThreadLocal)
      return "A borrow of a 'thread_local' variable cannot leave this "
             "function, because the variable ends with its thread.";
  }
  if (error.returned)
    return "A returned borrow does not outlive the function: it depends on "
           "storage the function owns.";
  if (error.kind == "lifetime-too-short" &&
      error.demand == RegionCheckError::Demand::Written)
    return "The lifetime named here outlives this function, but the borrowed "
           "value does not live that long.";
  if (error.kind == "lifetime-too-short" &&
      error.demand == RegionCheckError::Demand::StaticCall)
    return "This call can keep the borrow for the whole program, but the "
           "borrowed value does not live that long.";
  if (error.kind == "lifetime-too-short")
    return "This stores a borrow in something that outlives this function, "
           "but the borrowed value does not live that long.";
  if (ends(error)) {
    if (error.temporary)
      return "Borrowed value is derived from temporary storage that is "
             "destroyed while the borrow may still be live.";
    if (error.laterUse)
      return "Cannot use a borrowed value after its owner or retained "
             "dependency has become unavailable.";
    return "The borrowed value would be destroyed before its last use.";
  }
  switch (error.access) {
  case Access::Callee:
    return "This call accesses persistent storage through an overlapping path "
           "while a conflicting borrow is live.";
  case Access::Suspension:
    return "Other code can change this storage while the task waits, and a "
           "borrow of it is still live.";
  case Access::MoveOnlyReceiver:
    return "Mutable method cannot use move-only storage while a reference "
           "borrowed from it may still be live.";
  case Access::MutableCall:
    return "A mutable call cannot use storage while a reference borrowed from "
           "it may still be live.";
  case Access::MutableBorrow:
    return "Cannot create a mutable borrow while an overlapping borrow may "
           "still be live.";
  case Access::SharedBorrow:
    return "Cannot create a read-only borrow while an overlapping mutable "
           "borrow may still be live.";
  case Access::Move:
    return "Cannot move storage while an overlapping borrow may still be live.";
  case Access::Read:
    return "Cannot read storage while an overlapping mutable borrow may still "
           "be live.";
  case Access::Write:
    return "Cannot assign to storage while an overlapping borrow may still be "
           "live.";
  case Access::End:
  case Access::None:
    break;
  }
  return "This operation conflicts with a live borrow.";
}

// The place to look at first. A borrow that is used after its owner has ended
// is reported at that use.
SourceSpan conflictPlace(const RegionCheckError &error, SourceSpan site) {
  if (outlivesDestructor(error) && error.store && !error.returned)
    return *error.store;
  if (error.laterUse && (error.returned || (ends(error) && !error.temporary)))
    return *error.laterUse;
  if (error.kind == "lifetime-too-short" && error.store)
    return *error.store;
  return error.source.value_or(std::move(site));
}

// The source of a body, if the program's author or a library wrote one.
const HirBody *writtenBody(const HirProgram &hir, MirBodyAddress address) {
  const auto of = [](const auto *instance) -> const HirBody * {
    return instance ? &instance->body : nullptr;
  };
  switch (address.kind) {
  case MirBodyKind::Function:
    return of(hir.findFunctionInstance(address.owner));
  case MirBodyKind::Constructor:
    return of(hir.findConstructorInstance(address.owner));
  case MirBodyKind::Destructor:
    return of(hir.findDestructorInstance(address.owner));
  case MirBodyKind::Lambda:
    return of(hir.findLambda(address.owner));
  case MirBodyKind::Module:
    return &hir.module();
  case MirBodyKind::FieldInitializers:
    if (address.owner && address.owner <= hir.classInstances().size())
      return &hir.classInstances()[address.owner - 1].fieldInitializers;
    break;
  case MirBodyKind::StaticFieldInitializers:
    if (address.owner && address.owner <= hir.classInstances().size())
      return &hir.classInstances()[address.owner - 1].staticFieldInitializers;
    break;
  case MirBodyKind::ThreadLocalInitializer:
    for (const auto &storage : hir.threadLocalStorage())
      if (storage.symbol == address.owner)
        return &storage.initializer;
    break;
  case MirBodyKind::HostedStartup:
    break;
  }
  return nullptr;
}

const MirInstruction *findInstruction(const MirBody &body,
                                      MirInstructionId id) {
  for (const MirBlock &block : body.blocks)
    for (const MirInstruction &one : block.instructions)
      if (id != 0 && one.id == id)
        return &one;
  return nullptr;
}

// What an operation is done to: `x` of `x = 2` and `v` of `v.clear()`. Without
// such a part, or if the source has another shape, the whole operation.
SourceSpan operand(const RegionCheckError &error, const HirBody *source,
                   const MirBody *code, SourceSpan whole) {
  using Access = RegionCheckError::Access;
  if (!source)
    return whole;
  // What a statement returns is all of it but the word.
  for (const HirStatement &one : source->statements)
    if (one.value && one.source &&
        one.source->stmtKind() == StmtKind::ReturnStmt &&
        one.source->extent() && *one.source->extent() == whole) {
      const HirValue *value = source->findValue(*one.value);
      while (value && !value->source && value->operands.size() == 1)
        value = source->findValue(value->operands.front());
      if (const auto place = value && value->source
                                 ? regions::writtenPlace(*value->source)
                                 : std::nullopt;
          place && place->source == whole.source &&
          whole.start <= place->start && place->end <= whole.end)
        return *place;
      return whole;
    }
  const auto assigns = [&](const HirValue &value) {
    if (!value.source)
      return false;
    switch (value.source->exprKind()) {
    case ExprKind::Assign:
    case ExprKind::PlaceSet:
    case ExprKind::Set:
    case ExprKind::IndexSet:
    case ExprKind::DereferenceSet:
      return value.source->writtenOrigin() &&
             *value.source->writtenOrigin() == whole;
    default:
      return false;
    }
  };
  const auto assignment = std::ranges::find_if(source->values, assigns);
  const HirValue *value =
      assignment == source->values.end() ? nullptr : &*assignment;
  const bool calls = error.access == Access::MutableCall ||
                     error.access == Access::MoveOnlyReceiver ||
                     error.access == Access::SharedBorrow ||
                     error.access == Access::Read;
  if (!value && code && calls && !ends(error) && !error.returned &&
      whole == error.source) {
    const MirInstruction *one = findInstruction(*code, error.instruction);
    // A receiver may be borrowed in the call itself, after the arguments.
    if (one && one->kind == MirInstructionKind::Call && one->receiver &&
        one->receiver->kind == MirOperandKind::Value) {
      const MirValueId receiver = one->receiver->value;
      for (const MirBlock &block : code->blocks)
        for (const MirInstruction &input : block.instructions)
          if (input.kind == MirInstructionKind::CallInput && input.result &&
              *input.result == receiver)
            one = &input;
    }
    if (one && one->kind == MirInstructionKind::CallInput)
      value = source->findValue(one->hirValue);
  }
  if (!value || !value->source)
    return whole;
  const Token name = writtenPlaceToken(*value->source);
  if (name.kind != TokenKind::IDENTIFIER && name.kind != TokenKind::THIS)
    return whole;
  SourceSpan part = tokenSpan(name);
  // What a macro writes has its place in the macro.
  return part.source == whole.source && whole.start <= part.start &&
                 part.end <= whole.end
             ? part
             : whole;
}

// Where the borrow was made, and of what.
std::optional<RelatedDiagnostic> originNote(const RegionCheckError &error,
                                            const SourceSpan &primary) {
  if (!error.borrow || (*error.borrow == primary && error.borrowed.empty()))
    return std::nullopt;
  std::string message = "Retained borrow originates here.";
  if (!error.borrowed.empty())
    message += " This borrows '" + error.borrowed + "'.";
  return RelatedDiagnostic{*error.borrow, std::move(message)};
}

void explainConflict(const RegionCheckError &error, Diagnostic &diagnostic) {
  if (error.kind == "relation-missing" || error.kind == "not-static") {
    if (error.borrow && *error.borrow != diagnostic.primary)
      diagnostic.related.push_back(
          {*error.borrow, error.overriding
                              ? "This is the method that it overrides."
                              : "The lifetime requirement originates here."});
    if (overrideKeeps(error))
      diagnostic.hints.push_back(
          error.overriding && error.returned
              ? "Give the override's result the lifetime that the base "
                "method's "
                "result has, or return an owned value from both."
              : "Store a copy instead, such as a std::string, or give the base "
                "method and the override lifetimes that allow the store.");
    else if (error.kind == "not-static")
      diagnostic.hints.push_back(
          "Pass something that lives for the whole program, or store an owned "
          "value. If the borrow is kept in an object, let the object's type "
          "name its lifetime.");
    else if (!error.lender.empty() && !error.keeper.empty() &&
             error.lender != error.keeper)
      diagnostic.hints.push_back("Give '" + error.lender +
                                 "' the lifetime that '" + error.keeper +
                                 "' holds, or require 'outlives' between their "
                                 "lifetimes.");
    else if (!error.lender.empty() && error.keeper.empty())
      diagnostic.hints.push_back(
          "Give '" + error.lender +
          "' and the result the same named lifetime, or return an owned "
          "value.");
    return;
  }
  if (auto origin = originNote(error, diagnostic.primary))
    diagnostic.related.push_back(std::move(*origin));
  if (outlivesDestructor(error)) {
    if (error.destroyerPlace)
      diagnostic.related.push_back(
          {*error.destroyerPlace,
           "'" + error.destroyer +
               "' is destroyed when the function returns. Its destructor can "
               "write through the 'mut' reference it holds."});
    diagnostic.hints.push_back(
        error.returned || error.laterReturn
            ? "Keep the borrow within the carrier's lifetime, or return an "
              "owned value."
            : "Store an owned value, or make the borrow from its owner "
              "directly.");
    return;
  }
  // Where the value lives. The primary place says where its borrow leaves.
  if ((error.returned || error.kind == "lifetime-too-short") &&
      error.persistent == RegionCheckError::Persistent::No &&
      !error.owner.empty() && error.ownerPlace)
    diagnostic.related.push_back(
        {*error.ownerPlace,
         "'" + error.owner + "' is destroyed " +
             (error.ownerEndsWithFunction ? "when the function returns."
                                          : "at the end of its scope.")});
  if (error.returned) {
    diagnostic.hints.push_back(
        error.persistent == RegionCheckError::Persistent::No
            ? "Return an owned value, or return a borrow of storage the caller "
              "provides."
            : "Return an owned value, or use the variable where it is needed "
              "instead of a borrow of it.");
    return;
  }
  if (error.kind == "lifetime-too-short") {
    diagnostic.hints.push_back("Store an owned value, or let the caller own "
                               "what is borrowed and pass it in.");
    return;
  }
  if (error.laterUse && *error.laterUse != diagnostic.primary)
    diagnostic.related.push_back(
        {*error.laterUse,
         error.laterIteration
             ? "The borrowed value can be used again here on a later loop "
               "iteration."
             : "The borrowed value is used later here."});
  const std::string owner =
      error.borrowed.empty() ? "the owner" : "'" + error.borrowed + "'";
  if (error.temporary && ends(error))
    diagnostic.hints.push_back("Store the temporary in a named local that "
                               "outlives every use of the borrowed value.");
  else if (!error.holder.empty() && error.holder == error.borrowed)
    diagnostic.hints.push_back("'" + error.holder +
                               "' keeps a borrow of itself, which its "
                               "destructor can still use.");
  else if (!error.holder.empty())
    diagnostic.hints.push_back(
        "The destructor of '" + error.holder + "' can still use the borrow. " +
        (ends(error) ? "Declare " + owner + " before '" + error.holder + "'."
                     : "End the scope of '" + error.holder + "' before using " +
                           owner + " again."));
  else if (error.access == RegionCheckError::Access::Callee) {
    // Name every function that a note names: who repairs only the first one
    // gets the same error again.
    std::vector<std::string> functions;
    for (const RegionCheckError::CallsBack &one : error.callsBack)
      if (std::ranges::find(functions, one.function) == functions.end())
        functions.push_back(one.function);
    if (!functions.empty()) {
      std::string names;
      for (std::size_t i = 0; i < functions.size(); ++i)
        names += (i == 0                      ? "'"
                  : i + 1 == functions.size() ? " and '"
                                              : ", '") +
                 functions[i] + "'";
      diagnostic.hints.push_back(
          "If " + names +
          (functions.size() == 1 ? " runs no callback" : " run no callback") +
          ", write `unsafe { ... }` around " +
          (functions.size() == 1 ? "its" : "their") +
          (error.callsBack.size() == 1 ? " call." : " calls."));
    }
    diagnostic.hints.push_back("End the borrow of persistent storage before "
                               "this call, or avoid accessing the same storage "
                               "inside the call.");
  } else if (ends(error))
    diagnostic.hints.push_back("Keep the owner alive until the last use of "
                               "the borrow, or store an owned value.");
  else if (error.laterUse)
    diagnostic.hints.push_back(
        "Finish using the borrowed value before changing or moving its owner, "
        "or perform the owner operation before creating the borrow. Choose an "
        "order that preserves the intended effects.");
}

// Why an instruction without a call in the source runs code.
std::optional<std::string> cleanupNote(const MirBody &code,
                                       MirInstructionId id) {
  for (const MirBlock &block : code.blocks)
    for (const MirInstruction &one : block.instructions) {
      if (one.id != id)
        continue;
      if (one.kind == MirInstructionKind::CleanupBeforeAssign)
        return "Replacing this live object runs its previous value's cleanup.";
      if (one.kind != MirInstructionKind::Drop)
        return std::nullopt;
      if (block.activeFailure != 0)
        return "Earlier untransferred temporaries are cleaned if this "
               "operation propagates a failure.";
      const MirPlace *const place =
          one.destination ? code.findPlace(*one.destination) : nullptr;
      return place && place->root == MirPlaceRootKind::Binding
                 ? "This automatic object's cleanup runs at scope exit."
                 : "Remaining temporaries are cleaned at this full-expression "
                   "boundary.";
    }
  return std::nullopt;
}

// Where the code that an instruction runs first uses the global storage that
// is borrowed: a change, if only a change conflicts.
std::optional<SourceSpan> globalAccess(const RegionCheckError &error,
                                       const HirProgram &hir,
                                       const MirProgram &mir,
                                       const HirBody &source,
                                       const MirBody &code) {
  const auto written = [](const HirBody &body, HirValueId id) {
    const HirValue *const value = id ? body.findValue(id) : nullptr;
    return value && value->source ? regions::writtenPlace(*value->source)
                                  : std::nullopt;
  };
  const auto symbol = [](const MirBody &body, MirPlaceId id) -> SymbolId {
    const MirPlace *const place = id ? body.findPlace(id) : nullptr;
    return place && place->root == MirPlaceRootKind::Symbol ? place->symbol : 0;
  };
  std::set<SymbolId> borrowed;
  for (const MirBlock &block : code.blocks)
    for (const MirInstruction &one : block.instructions) {
      if (!error.borrow || written(source, one.hirValue) != error.borrow)
        continue;
      for (const MirOperand &operand : one.operands)
        borrowed.insert(symbol(code, operand.place));
      if (const MirLoan *loan = one.loan ? code.findLoan(*one.loan) : nullptr)
        borrowed.insert(symbol(code, loan->source));
    }
  borrowed.erase(0);
  const MirInstruction *const start = findInstruction(code, error.instruction);
  if (borrowed.empty() || !start)
    return std::nullopt;

  const auto uses = [&](const MirBody &body, const MirInstruction &one) {
    if (one.destination && borrowed.contains(symbol(body, *one.destination)))
      return true;
    const MirLoan *const loan = one.loan ? body.findLoan(*one.loan) : nullptr;
    const bool exclusive =
        one.kind == MirInstructionKind::Move ||
        (one.kind == MirInstructionKind::CallInput &&
         one.callInputKind == HirCallInputKind::MutableBorrow) ||
        (loan && loan->access == AccessMode::Mutable);
    if (!error.exclusiveBorrow && !exclusive)
      return false;
    return (loan && borrowed.contains(symbol(body, loan->source))) ||
           std::ranges::any_of(one.operands, [&](const MirOperand &operand) {
             return borrowed.contains(symbol(body, operand.place));
           });
  };
  mir_detail::MirInvocationQueries queries(mir);
  std::vector<MirBodyAddress> work = queries.targets(code, *start).addresses;
  std::set<Key> met;
  for (std::size_t next = 0; next < work.size(); ++next) {
    const MirBodyAddress address = work[next];
    const MirBody *const body = findMirBody(mir, address);
    const HirBody *const text = writtenBody(hir, address);
    if (!body || !text || !met.emplace(address.kind, address.owner).second)
      continue;
    for (const MirBlock &block : body->blocks)
      for (const MirInstruction &one : block.instructions) {
        if (one.tombstone)
          continue;
        if (uses(*body, one))
          if (const auto place = written(*text, one.hirValue))
            return place;
        const auto calls = queries.targets(*body, one).addresses;
        work.insert(work.end(), calls.begin(), calls.end());
      }
  }
  return std::nullopt;
}

// What a called function does with the storage that an error is about.
void explainCallee(const RegionCheckError &error, const HirProgram &hir,
                   const MirProgram &mir, const HirBody *source,
                   const MirBody *code, Diagnostic &diagnostic) {
  if (!source || !code)
    return;
  std::vector<RelatedDiagnostic> notes;
  if (error.access == RegionCheckError::Access::Callee) {
    if (auto cleanup = cleanupNote(*code, error.instruction))
      notes.push_back({diagnostic.primary, std::move(*cleanup)});
    if (auto place = globalAccess(error, hir, mir, *source, *code))
      notes.push_back(
          {std::move(*place),
           "The conflicting transitive storage access occurs here."});
    for (const RegionCheckError::CallsBack &one : error.callsBack)
      if (one.place)
        notes.push_back(
            {*one.place,
             "'" + one.function +
                 "' is a C function and may run a callback that C was given" +
                 (one.callback.empty()
                      ? ". This program does not show which."
                      : ". '" + one.callback + "' is one, and running it " +
                            (error.exclusiveBorrow ? "uses " : "changes ") +
                            (one.global.empty() ? "the borrowed storage."
                                                : "'" + one.global + "'."))});
    // The library that compiled the function proved nothing about it.
    const MirInstruction *const call =
        findInstruction(*code, error.instruction);
    const auto *callee =
        call && call->functionTarget && call->dispatch == CallDispatch::Static
            ? mir.findFunctionInstance(*call->functionTarget)
            : nullptr;
    if (notes.empty() && callee &&
        callee->definitionKind == MirDefinitionKind::Declaration &&
        callee->linkage == LanguageLinkage::Gti &&
        !mir.importedWithoutAmbientStorage(callee->id))
      diagnostic.message = "This call has unresolved GTI storage effects while "
                           "a borrow of persistent storage is live.";
  }
  if (error.kind == "lifetime-too-short" &&
      error.demand == RegionCheckError::Demand::StaticCall &&
      !error.path.empty()) {
    const MirInstruction *const call =
        findInstruction(*code, error.path.back().instruction);
    const auto *const target =
        call && call->functionTarget
            ? hir.findFunctionInstance(*call->functionTarget)
            : nullptr;
    const auto *const lowered =
        target ? mir.findFunctionInstance(target->id) : nullptr;
    if (lowered && target->source)
      notes.push_back(
          {tokenSpan(target->source->name()),
           std::ranges::any_of(lowered->parameterTypes,
                               [&](const SemanticType &type) {
                                 return mir_detail::mayHoldText(mir, type);
                               })
               ? "This function can retain text in static storage."
               : "This function can keep the borrow in static storage."});
  }
  diagnostic.related.insert(diagnostic.related.begin(), notes.begin(),
                            notes.end());
}

// Whether a written type names a lifetime, such as `static`.
bool namesLifetime(const TypeRef &type) {
  return type.referenceLifetime || !type.lifetimeArguments.empty() ||
         (type.qualifiedOwner && namesLifetime(*type.qualifiedOwner)) ||
         std::ranges::any_of(type.arguments, namesLifetime);
}

// Where a body turns a function or a closure into a callable, if only one such
// place can be the one that is for one lifetime: the only one, or the only one
// whose function names a lifetime. The library does it in a constructor.
std::optional<SourceSpan> callableMade(const MirBody &code,
                                       const HirBody &source,
                                       const HirProgram &hir,
                                       const MirProgram &mir) {
  std::vector<SourceSpan> all;
  std::vector<SourceSpan> naming;
  const auto names = [](const std::vector<Parameter> &parameters) {
    return std::ranges::any_of(parameters, [](const Parameter &one) {
      return namesLifetime(one.type);
    });
  };
  const auto converts = [](const MirInstruction &one) {
    return !one.tombstone && (one.functionPointerFunctionTarget ||
                              one.functionPointerLambdaTarget);
  };
  const auto conversion =
      [&](const MirInstruction &one) -> const MirInstruction * {
    if (one.tombstone || converts(one) || !one.constructorTarget)
      return converts(one) ? &one : nullptr;
    const MirBody *const made =
        findMirBody(mir, {.kind = MirBodyKind::Constructor,
                          .owner = *one.constructorTarget});
    if (made)
      for (const MirBlock &block : made->blocks)
        for (const MirInstruction &inner : block.instructions)
          if (converts(inner))
            return &inner;
    return nullptr;
  };
  for (const MirBlock &block : code.blocks)
    for (const MirInstruction &one : block.instructions) {
      const MirInstruction *const made = conversion(one);
      if (!made)
        continue;
      const HirValue *const value = source.findValue(one.hirValue);
      const auto place = value && value->source
                             ? regions::writtenPlace(*value->source)
                             : std::nullopt;
      if (!place)
        return std::nullopt;
      if (std::ranges::find(all, *place) != all.end())
        continue;
      all.push_back(*place);
      const auto *const function =
          made->functionPointerFunctionTarget
              ? hir.findFunctionInstance(*made->functionPointerFunctionTarget)
              : nullptr;
      const auto *const lambda =
          made->functionPointerLambdaTarget
              ? hir.findLambda(*made->functionPointerLambdaTarget)
              : nullptr;
      if ((function && function->source &&
           names(function->source->parameters())) ||
          (lambda && lambda->source && names(lambda->source->parameters())))
        naming.push_back(*place);
    }
  if (all.size() == 1)
    return all.front();
  return naming.size() == 1 ? std::optional(naming.front()) : std::nullopt;
}

// Shows what to write for a relation that the signature leaves out: the
// declaration with the error in a hint, and the others at their places. It is
// all of it or nothing, and only what the check accepted. A body that still
// writes a lifetime that its signature had before may have to change as well.
bool suggestDeclarations(const RegionBodyReport &body,
                         const SourceManager &sources,
                         const std::set<std::string> &foreign,
                         Diagnostic &diagnostic) {
  // More rules than those of the check bind what a constructor stores.
  if (body.address.kind == MirBodyKind::Constructor || !body.suggestion ||
      !body.suggestion->accepted || !body.suggestion->callees.empty())
    return false;
  const auto &declarations = body.suggestion->declarations;
  if (std::ranges::any_of(declarations, [&](const auto &declaration) {
        return foreign.contains(declaration.name.source) ||
               std::ranges::any_of(declaration.edits,
                                   &LifetimeSuggestion::Edit::partial);
      }))
    return false;
  const auto written = writeSuggestion(*body.suggestion, sources);
  if (!written || !written->uses.empty() || written->heads.empty() ||
      written->heads.size() != declarations.size())
    return false;
  // To replace a lifetime that the author chose, or to leave one open, changes
  // what the declaration promises.
  for (const auto &edit : written->edits) {
    const std::string *const text = sources.find(edit.source);
    const std::size_t length = edit.end - edit.start;
    if (!text || (length != 0 && text->compare(edit.start, length, "_") != 0))
      return false;
  }
  const std::size_t others = written->heads.size() - 1;
  for (std::size_t i = 1; i <= others; ++i)
    diagnostic.related.push_back(
        {declarations[i].name, "Write '" + written->heads[i].text + "' here."});
  diagnostic.hints.push_back(
      "Name the lifetime: write '" + written->heads.front().text + "'" +
      (others == 0   ? "."
       : others == 1 ? ", and change the declaration in the note."
                     : ", and change the " + std::to_string(others) +
                           " declarations in the notes."));
  return true;
}

using Reports = std::map<Key, const RegionBodyReport *>;

constexpr std::string_view callsUncovered =
    "a call of a body that is not covered";

// The functions that a body calls and that have no proof, which leaves this
// body without one. One that lacks it for the same reason stands for those
// that it calls.
std::vector<const RegionBodyReport *> unprovenCallees(const MirBody &body,
                                                      const MirProgram &mir,
                                                      const Reports &reports) {
  mir_detail::MirInvocationQueries queries(mir);
  std::vector<const MirBody *> work{&body};
  std::set<Key> met;
  std::vector<const RegionBodyReport *> found;
  for (std::size_t next = 0; next < work.size(); ++next)
    for (const MirBlock &block : work[next]->blocks)
      for (const MirInstruction &one : block.instructions) {
        if (one.tombstone)
          continue;
        for (const MirBodyAddress &address :
             queries.targets(*work[next], one).addresses) {
          const Key key{address.kind, address.owner};
          const auto report = reports.find(key);
          if (report == reports.end() ||
              report->second->verdict == RegionVerdict::Accepted ||
              !met.insert(key).second)
            continue;
          const auto &reasons = report->second->unsupported;
          const MirBody *const code = findMirBody(mir, address);
          if (report->second->verdict == RegionVerdict::Unsupported && code &&
              reasons.size() == 1 &&
              reasons.contains(std::string(callsUncovered)))
            work.push_back(code);
          else
            found.push_back(report->second);
        }
      }
  return found;
}

constexpr std::string_view globalUnresolved = "a borrow of a mutable global";

// The reason to tell of those that a body has: the first in the source that is
// its own. That calls are not covered, or what they do to a global, follows
// from another reason or another body.
const std::string &toldReason(const RegionBodyReport &body,
                              const SourceSpan &site) {
  const auto rank = [&](const std::string &reason) {
    const auto found = body.unsupportedAt.find(reason);
    const SourceSpan *place =
        found == body.unsupportedAt.end() ? nullptr : &found->second;
    if (reason == callableForOneLifetime && body.oneLifetimeCallable)
      place = &*body.oneLifetimeCallable;
    return std::tuple(reason == callsUncovered     ? 2
                      : reason == globalUnresolved ? 1
                                                   : 0,
                      !place                         ? 2
                      : place->source == site.source ? 0
                                                     : 1,
                      place ? place->start : 0);
  };
  return std::ranges::min_element(
             body.unsupported, {},
             [&](const auto &one) { return rank(one.first); })
      ->first;
}

// A missing body is never an empty function. Inspect the actual program as
// well as the totals, so another body's duplicate verdict cannot fill a gap.
bool complete(const RegionCheckReport &report, const HirProgram &hir,
              const MirProgram &mir) {
  if (!report.hasMir || !mir.incompleteBodies().empty())
    return false;
  std::set<Key> judged;
  std::size_t count = 0;
  for (const auto &body : report.bodies) {
    // A constant with no MIR has its own Unsupported diagnostic below.
    if (body.address.kind == MirBodyKind::Function && !body.address.owner &&
        body.verdict == RegionVerdict::Unsupported) {
      ++count;
      continue;
    }
    if (!judged.emplace(body.address.kind, body.address.owner).second)
      return false;
  }
  // Runtime bindings and external declarations do not define a body here.
  // An omitted definition is different. It needs a checked producer, so
  // this source-only path cannot yet vouch for it.
  std::size_t empty = 0;
  std::size_t startup = 0;
  const auto isOmitted = [](const auto *instance) {
    return instance && instance->bodyOmitted;
  };
  for (const auto address : enumerateMirBodyAddresses(mir)) {
    const auto *body = findMirBody(mir, address);
    if (!body)
      return false;
    bool defines = true;
    bool initializes = false;
    switch (address.kind) {
    case MirBodyKind::HostedStartup:
      ++startup;
      ++count;
      continue;
    case MirBodyKind::Function:
      if (isOmitted(hir.findFunctionInstance(address.owner)))
        return false;
      defines = mir.findFunctionInstance(address.owner)->definitionKind ==
                MirDefinitionKind::Source;
      break;
    case MirBodyKind::Constructor: {
      if (isOmitted(hir.findConstructorInstance(address.owner)))
        return false;
      const auto *ctor = mir.findConstructorInstance(address.owner);
      defines = ctor->definitionKind == MirDefinitionKind::Source;
      initializes = defines && std::ranges::any_of(ctor->initializers,
                                                   regions::needsInstruction);
      break;
    }
    case MirBodyKind::Destructor:
      if (isOmitted(hir.findDestructorInstance(address.owner)))
        return false;
      defines = mir.findDestructorInstance(address.owner)->definitionKind ==
                MirDefinitionKind::Source;
      break;
    case MirBodyKind::Module:
    case MirBodyKind::FieldInitializers:
    case MirBodyKind::StaticFieldInitializers:
    case MirBodyKind::ThreadLocalInitializer:
    case MirBodyKind::Lambda:
      break;
    }
    if (!defines)
      continue;
    ++count;
    if (judged.erase({address.kind, address.owner}))
      continue;
    if (initializes || std::ranges::any_of(body->blocks, [](const auto &block) {
          return !block.instructions.empty() ||
                 block.terminator.value.has_value();
        }))
      return false;
    ++empty;
  }
  if (!judged.empty() || !count || count != report.programBodies)
    return false;
  for (const auto &address : report.unjudged)
    if (address.kind != MirBodyKind::HostedStartup ||
        !findMirBody(mir, address))
      return false;
  for (const auto &[reason, n] : report.skipped) {
    if (!n)
      continue;
    if (reason == "empty" && n == empty)
      empty = 0;
    else if (reason == "startup" && n == startup)
      startup = 0;
    else
      return false;
  }
  return !empty && !startup;
}

// Whether calls of functions that are declared and not defined are all that
// keeps `body` from being judged.
bool lacksOnlyDefinitions(const RegionBodyReport &body, const HirProgram &hir,
                          const MirProgram &mir) {
  if (body.verdict != RegionVerdict::Unsupported || !body.errors.empty() ||
      body.unsupported.size() != 1 ||
      !body.unsupported.contains(std::string(regions::missingCalleeBody)))
    return false;
  const MirBody *const code = findMirBody(mir, body.address);
  if (!code)
    return false;
  bool found = false;
  for (const MirBlock &block : code->blocks)
    for (const MirInstruction &call : block.instructions) {
      if (call.tombstone)
        continue;
      if (call.constructorTarget) {
        const auto *const made =
            hir.findConstructorInstance(*call.constructorTarget);
        if (!made || made->bodyOmitted)
          return false;
      }
      if (call.functionTarget) {
        const auto *const called =
            hir.findFunctionInstance(*call.functionTarget);
        if (!called || called->bodyOmitted)
          return false;
        found |= called->source && !called->source->body();
      }
    }
  return found;
}
} // namespace

std::vector<Diagnostic>
regionCheckDiagnostics(const RegionCheckReport &report, const HirProgram &hir,
                       const MirProgram &mir, const SourceManager &sources,
                       std::string_view compilation, bool proofHints,
                       bool fragment, const SourceGraph *graph) {
  const SourceSpan entry{std::string(compilation), 0, 0, 1};
  if (const auto internal = regionInternalErrors(report); !internal.empty())
    return {makeDiagnostic("GTI-B0001", DiagnosticPhase::Backend, entry,
                           "Internal compiler error in the lifetime checker. " +
                               internal)};
  std::vector<Diagnostic> result;
  // Those that end with the repair of another body, told after all others.
  std::vector<Diagnostic> following;
  if (!complete(report, hir, mir))
    result.push_back(makeDiagnostic(DiagnosticId::RegionProofIncomplete, entry,
                                    {"the complete program"}));
  const auto column = [&](const std::optional<SourceSpan> &span) {
    return span && sources.find(span->source) ? sources.locate(*span).column
                                              : 0;
  };
  const std::set<std::string> foreign =
      graph ? regions::foreignFiles(*graph) : std::set<std::string>{};
  Reports reports;
  for (const auto &body : report.bodies)
    reports.emplace(Key{body.address.kind, body.address.owner}, &body);
  for (const auto &body : report.bodies) {
    if (body.verdict == RegionVerdict::Accepted && body.row.determined &&
        body.errors.empty() && body.unsupported.empty())
      continue;
    if (fragment && lacksOnlyDefinitions(body, hir, mir))
      continue;
    const auto site = body.missingConstant.value_or(
        regionDeclaration(hir, body.address).value_or(entry));
    const auto identify = [&] {
      return "region-proof " +
             formatRegionProofIdentity(body.address, compilation);
    };
    if (body.verdict != RegionVerdict::Rejected || body.errors.empty()) {
      auto diagnostic =
          makeDiagnostic(DiagnosticId::RegionProofIncomplete, site,
                         {body.name.empty() ? "this body" : body.name});
      bool follows = false;
      if (!body.unsupported.empty()) {
        const std::string &reason = toldReason(body, site);
        if (reason == callableForOneLifetime) {
          if (!proofHints && body.oneLifetimeCallable)
            diagnostic.primary = *body.oneLifetimeCallable;
          diagnostic.message = oneLifetimeMessage;
          diagnostic.hints.emplace_back(oneLifetimeHint);
        } else {
          follows = reason == callsUncovered;
          const MirBody *const code = !proofHints && reason == callsUncovered
                                          ? findMirBody(mir, body.address)
                                          : nullptr;
          std::string callee;
          if (code)
            for (const auto *one : unprovenCallees(*code, mir, reports))
              if (const auto place = regionDeclaration(hir, one->address);
                  place && diagnostic.related.size() < 3) {
                if (callee.empty())
                  callee = one->name;
                diagnostic.related.push_back(
                    {*place, "'" + one->name +
                                 "' has no proof of its own, so no call of it "
                                 "can be proven."});
              }
          if (!proofHints && reason == globalUnresolved &&
              body.unknownEffects) {
            follows = true;
            const auto &unknown = *body.unknownEffects;
            const auto one =
                reports.find(Key{unknown.address.kind, unknown.address.owner});
            if (const auto place = regionDeclaration(hir, unknown.address))
              diagnostic.related.push_back(
                  {*place, "It is not known which globals '" + unknown.name +
                               "' changes, and this body can run it while it "
                               "borrows one."});
            if (one == reports.end() ||
                one->second->verdict != RegionVerdict::Accepted)
              callee = unknown.name;
          }
          diagnostic.hints.push_back(
              callee.empty() ? "The checker could not resolve " + reason + "."
                             : "Repair '" + callee + "' first. " +
                                   (body.name.empty() ? "This body"
                                                      : "'" + body.name + "'") +
                                   " may need no change.");
        }
      }
      if (proofHints && body.verdict == RegionVerdict::Unsupported)
        diagnostic.hints.push_back(identify() + " verdict=unsupported");
      (follows ? following : result).push_back(std::move(diagnostic));
      continue;
    }
    // One error for each message, place and origin. A cleanup may contain
    // several accesses at that same pair of positions.
    using Site = std::tuple<std::string, std::string, int, std::size_t,
                            std::string, int, std::size_t>;
    std::set<Site> seen;
    // One operation is one mistake, however many borrows it conflicts with.
    // Relations stay apart: each needs its own change to the signature.
    std::map<std::tuple<std::string, std::size_t, std::size_t>, std::size_t>
        operations;
    std::set<std::pair<std::string, std::size_t>> kept;
    const std::size_t before = result.size();
    // One suggestion holds for all the relations that the body lacks.
    bool suggested = false;
    const HirBody *const source = writtenBody(hir, body.address);
    const MirBody *const code = findMirBody(mir, body.address);
    for (const RegionCheckError &error : body.errors) {
      const auto primary = conflictPlace(error, site);
      const auto borrowLine = error.borrow ? error.borrow->line : 0;
      const auto borrowColumn = column(error.borrow);
      const std::string message = conflictMessage(error);
      if (!seen.emplace(message, primary.source, primary.line, column(primary),
                        error.borrow ? error.borrow->source : "", borrowLine,
                        borrowColumn)
               .second)
        continue;
      // The end of an owner is not another mistake when its borrow is already
      // reported: the owner was moved or changed, or the borrow gets out.
      const auto toldElsewhere = [&](const RegionCheckError &ended) {
        return std::ranges::any_of(
            body.errors, [&](const RegionCheckError &other) {
              return !ends(other) && other.borrow == ended.borrow;
            });
      };
      if (ends(error) && toldElsewhere(error))
        continue;
      // A call borrows again what its argument borrowed. The argument is told.
      const auto within = [](const SourceSpan &inner, const SourceSpan &outer) {
        return inner != outer && inner.source == outer.source &&
               outer.start <= inner.start && inner.end <= outer.end;
      };
      if (!proofHints && ends(error) && error.borrow &&
          !error.borrowed.empty() &&
          std::ranges::any_of(body.errors, [&](const RegionCheckError &other) {
            return ends(other) && other.borrow &&
                   within(*other.borrow, *error.borrow) &&
                   other.borrowed == error.borrowed &&
                   other.holder == error.holder &&
                   other.laterUse == error.laterUse && !toldElsewhere(other);
          }))
        continue;
      // Nor is the destructor that needs the borrow, when a use of it before
      // that is reported as well.
      if (!proofHints && ends(error) && !error.laterUse &&
          error.source == error.borrow &&
          std::ranges::any_of(body.errors, [&](const RegionCheckError &other) {
            return ends(other) && other.laterUse &&
                   other.borrow == error.borrow &&
                   other.borrowed == error.borrowed;
          }))
        continue;
      // An `await` that calls a function is told for all that it lets run.
      if (!proofHints && error.access == RegionCheckError::Access::Callee &&
          std::ranges::any_of(body.errors, [&](const RegionCheckError &other) {
            return other.access == RegionCheckError::Access::Suspension &&
                   other.borrow == error.borrow && other.source &&
                   error.source &&
                   other.source->source == error.source->source &&
                   other.source->start <= error.source->start &&
                   error.source->end <= other.source->end;
          }))
        continue;
      // A borrow that is kept too long is one mistake, however many paths lead
      // to where it is kept.
      if (!proofHints &&
          (error.kind == "lifetime-too-short" || outlivesDestructor(error)) &&
          !error.returned && error.borrow &&
          !kept.emplace(error.borrow->source, error.borrow->start).second)
        continue;
      // An operation that changes or returns what it first reads is told once.
      const auto reads = [](const RegionCheckError &one) {
        return !one.returned && !ends(one) &&
               (one.access == RegionCheckError::Access::Read ||
                one.access == RegionCheckError::Access::SharedBorrow);
      };
      if (!proofHints && reads(error) &&
          std::ranges::any_of(body.errors, [&](const RegionCheckError &other) {
            const auto place = conflictPlace(other, site);
            return !reads(other) && !ends(other) &&
                   other.kind != "relation-missing" &&
                   place.source == primary.source &&
                   place.start < primary.end && primary.start < place.end;
          }))
        continue;
      if (!proofHints && error.kind != "relation-missing") {
        const auto [first, added] = operations.try_emplace(
            {primary.source, primary.start, primary.end}, result.size());
        if (!added) {
          Diagnostic &reported = result[first->second];
          if (reported.message == message)
            if (auto origin = originNote(error, primary);
                origin && std::ranges::find(reported.related, *origin) ==
                              reported.related.end())
              reported.related.push_back(std::move(*origin));
          continue;
        }
      }
      const DiagnosticId id =
          error.kind == callableForOneLifetimeKind ||
                  (error.kind == "relation-missing" && !overrideKeeps(error))
              ? DiagnosticId::LifetimeRelationship
          : (error.kind == "lifetime-too-short" && !error.returned) ||
                  (error.kind == "not-static" &&
                   !(error.inOverride && overrideKeeps(error))) ||
                  (ends(error) && error.temporary) ||
                  error.access == RegionCheckError::Access::Callee ||
                  error.access == RegionCheckError::Access::Suspension
              ? DiagnosticId::RegionBorrowEscape
              : DiagnosticId::RegionBorrowConflict;
      auto diagnostic = makeDiagnostic(id, primary, {message});
      explainConflict(error, diagnostic);
      if (error.kind == callableForOneLifetimeKind) {
        if (code && source)
          if (const auto place = callableMade(*code, *source, hir, mir);
              place && *place != primary)
            diagnostic.related.push_back(
                {*place, "This is where the callable is made."});
        diagnostic.hints.emplace_back(oneLifetimeHint);
      }
      explainCallee(error, hir, mir, source, code, diagnostic);
      if (graph && !proofHints && !suggested && !error.inOverride &&
          !error.overriding && error.kind == "relation-missing")
        suggested = suggestDeclarations(body, sources, foreign, diagnostic);
      // Errors are told apart by the whole operation, and shown at its part.
      if (!proofHints)
        diagnostic.primary = operand(error, source, code, primary);
      if (proofHints)
        diagnostic.hints.push_back(
            identify() + " verdict=rejected kind=" + std::string(error.kind) +
            " borrow-line=" + std::to_string(borrowLine) +
            " borrow-column=" + std::to_string(borrowColumn) + " borrow-file=" +
            regionProofFile(error.borrow ? error.borrow->source : ""));
      result.push_back(std::move(diagnostic));
    }
    // Whether a program builds hangs on these messages. Leaving out repeats
    // never leaves a rejected body without one.
    if (result.size() == before)
      result.push_back(
          makeDiagnostic(DiagnosticId::RegionProofIncomplete, site,
                         {body.name.empty() ? "this body" : body.name}));
  }
  result.insert(result.end(), std::make_move_iterator(following.begin()),
                std::make_move_iterator(following.end()));
  return result;
}
} // namespace lang
