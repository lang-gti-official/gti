#include "mir_storage_effects.h"

#include "gti/mir_effects.h"
#include "mir_borrow_audits.h"
#include "mir_carrier_flow.h"
#include "mir_invocation_queries.h"
#include "mir_verification_support.h"

#include <algorithm>
#include <deque>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <utility>

namespace lang {
namespace {

// Keep sanitizer-annotated queue operations distinct from prebuilt libraries.
struct StorageWorkItem {
  std::size_t value;
};

using AddressKey = std::pair<MirBodyKind, std::size_t>;
AddressKey key(MirBodyAddress address) { return {address.kind, address.owner}; }

struct Invocation {
  MirBlockId block = 0;
  MirInstructionId instruction = 0;
  SymbolId initializerGuard = 0;
  std::vector<std::size_t> targets;
  bool unknown = false;
};

struct Node {
  MirBodyAddress address;
  const MirBody *body = nullptr;
  std::vector<MirPersistentStorageAccess> direct;
  // The direct accesses with their instructions, to name a rejection's
  // transitive access site.
  std::vector<MirPersistentStorageAccess> directSites;
  std::vector<MirPersistentStorageAccess> summary;
  std::vector<Invocation> invocations;
  std::vector<std::size_t> callers;
  bool requiresClassInventory = false;
  bool unknown = false;
  bool conditionalEffects = false;
  bool consumerCallback = false;
  bool requiresSourceForCallbackStorage = false;
  bool callsThroughPointer = false;
  std::set<SymbolId> initializes;
};

bool sourceBody(const MirProgram &program, MirBodyAddress address) {
  switch (address.kind) {
  case MirBodyKind::Function:
    return program.findFunctionInstance(address.owner)->definitionKind ==
           MirDefinitionKind::Source;
  case MirBodyKind::Constructor:
    return program.findConstructorInstance(address.owner)->definitionKind ==
           MirDefinitionKind::Source;
  case MirBodyKind::Destructor:
    return program.findDestructorInstance(address.owner)->definitionKind ==
           MirDefinitionKind::Source;
  case MirBodyKind::Lambda:
    return program.findLambda(address.owner)->definitionKind ==
           MirDefinitionKind::Source;
  default:
    return true;
  }
}

bool mergeAccess(std::vector<MirPersistentStorageAccess> &into,
                 MirPersistentStorageAccess access) {
  // SSA value identities belong to the callee, never to its caller. Constants
  // and field/base identities are portable; a dynamic index remains unknown.
  access.block = 0;
  access.instruction = 0;
  for (auto &projection : access.projections)
    projection.index = 0;
  const auto found =
      std::find_if(into.begin(), into.end(), [&](const auto &old) {
        return old.symbol == access.symbol &&
               old.projections == access.projections;
      });
  if (found == into.end()) {
    into.push_back(std::move(access));
    return true;
  }
  if (found->access == AccessMode::ReadOnly &&
      access.access == AccessMode::Mutable) {
    found->access = AccessMode::Mutable;
    return true;
  }
  return false;
}

// Drops whose every obligation is certainly not available where they run:
// moved out, transferred or never initialized on every path. Such a Drop
// runs no cleanup (a moved-from owner's destructor is not executed), so it
// cannot reach a destructor's storage effects. A forward may-analysis over
// the body's lifecycle events, following the verifier's lifecycle states.
std::set<MirInstructionId> inertDrops(const MirBody &body) {
  std::set<MirInstructionId> result;
  const std::size_t count = body.dropObligations.size();
  if (count == 0 || body.findBlock(body.entry) == nullptr)
    return result;
  // The obligations that may be available, as a sorted set. Only a few are
  // live at any point (most are short temporaries), so a sparse state keeps
  // this forward analysis linear in body size; a dense vector per block was
  // quadratic for one long body (issue #247).
  using Available = std::vector<MirDropObligationId>;
  const auto contains = [](const Available &state, MirDropObligationId id) {
    return std::binary_search(state.begin(), state.end(), id);
  };
  const auto set = [count](Available &state, MirDropObligationId id,
                           bool available) {
    if (id == 0 || id > count)
      return;
    const auto position = std::lower_bound(state.begin(), state.end(), id);
    const bool present = position != state.end() && *position == id;
    if (available && !present)
      state.insert(position, id);
    else if (!available && present)
      state.erase(position);
  };
  // Adds every member of `from` to `into`; returns whether `into` grew.
  const auto unite = [](Available &into, const Available &from) {
    Available merged;
    merged.reserve(into.size() + from.size());
    std::set_union(into.begin(), into.end(), from.begin(), from.end(),
                   std::back_inserter(merged));
    const bool grew = merged.size() != into.size();
    into = std::move(merged);
    return grew;
  };
  const auto advance = [&](Available &state, const MirLifecycleEvent &event) {
    switch (event.kind) {
    case MirLifecycleEventKind::Initialize:
      set(state, event.target, true);
      break;
    case MirLifecycleEventKind::Move:
    case MirLifecycleEventKind::Reparent:
    case MirLifecycleEventKind::Replace:
      set(state, event.source, false);
      set(state, event.target, true);
      break;
    case MirLifecycleEventKind::TransferOut:
    case MirLifecycleEventKind::Drop:
      set(state, event.source, false);
      break;
    }
  };
  std::vector<std::optional<Available>> entries(body.blocks.size());
  Available initial;
  for (const auto &obligation : body.dropObligations)
    if (obligation.initiallyActive && obligation.id != 0 &&
        obligation.id <= count)
      initial.push_back(obligation.id);
  std::sort(initial.begin(), initial.end());
  initial.erase(std::unique(initial.begin(), initial.end()), initial.end());
  entries[body.entry - 1] = initial;
  std::set<MirInstructionId> live;
  std::set<MirInstructionId> seen;
  std::vector<MirBlockId> pending{body.entry};
  const auto join = [&](MirBlockId target, const Available &state) {
    const MirBlock *successor = body.findBlock(target);
    if (successor == nullptr)
      return;
    auto &entry = entries[target - 1];
    bool changed = !entry.has_value();
    if (!entry)
      entry = state;
    else
      changed = unite(*entry, state);
    if (changed)
      pending.push_back(target);
  };
  while (!pending.empty()) {
    const MirBlockId id = pending.back();
    pending.pop_back();
    const MirBlock &block = body.blocks[id - 1];
    Available state = *entries[id - 1];
    Available beforeInvoke = state;
    for (const auto &instruction : block.instructions) {
      if (instruction.tombstone)
        continue;
      if (instruction.id == block.terminator.invokeInstruction)
        beforeInvoke = state;
      if (instruction.kind == MirInstructionKind::Drop) {
        seen.insert(instruction.id);
        for (const auto &event : instruction.lifecycle)
          if (event.kind == MirLifecycleEventKind::Drop &&
              (event.source == 0 || event.source > count ||
               contains(state, event.source)))
            live.insert(instruction.id);
      }
      for (const auto &event : instruction.lifecycle)
        advance(state, event);
    }
    const auto &terminator = block.terminator;
    if (terminator.kind == MirTerminatorKind::Invoke) {
      Available success = state;
      for (const auto &event : terminator.successLifecycle)
        advance(success, event);
      join(terminator.target, success);
      // A failure edge leaves before the invocation's own transitions may
      // have happened; keep both states.
      unite(beforeInvoke, state);
      join(terminator.elseTarget, beforeInvoke);
    } else {
      join(terminator.target, state);
      join(terminator.elseTarget, state);
    }
    for (const auto &target : terminator.switchTargets)
      join(target.target, state);
  }
  for (const auto id : seen)
    if (!live.contains(id))
      result.insert(id);
  return result;
}

// A checked definition that this program does not hold.
bool importedBody(const MirProgram &program, MirBodyAddress body) {
  switch (body.kind) {
  case MirBodyKind::Function:
    return program.checkedPackageDefinition(body.owner);
  case MirBodyKind::Constructor:
    return program.packageConstructor(body.owner) != nullptr;
  case MirBodyKind::Destructor:
    return program.packageDestructor(body.owner);
  case MirBodyKind::Lambda:
    return program.packageLambda(body.owner);
  default:
    return false;
  }
}

bool certifiedDirectCall(const MirProgram &program,
                         const MirInstruction &instruction) {
  return instruction.kind == MirInstructionKind::Call &&
         instruction.dispatch == CallDispatch::Static &&
         instruction.functionTarget && !instruction.nativeCallbackAdapter &&
         !instruction.nativeCalleeType &&
         instruction.intrinsic == IntrinsicKind::None &&
         !instruction.elementCleanup &&
         instruction.synchronization.kind ==
             SynchronizationOperationKind::None &&
         (program.importedWithoutAmbientStorage(*instruction.functionTarget) ||
          program.checkedPackageDefinition(*instruction.functionTarget));
}

// Only certify operations whose storage is explicit in their places and
// invocation targets. New MIR operations and unmodeled teardown stay opaque.
bool representedForStorageExport(const MirInstruction &instruction) {
  if (instruction.intrinsic != IntrinsicKind::None ||
      instruction.synchronization.kind != SynchronizationOperationKind::None)
    return false;
  switch (instruction.kind) {
  case MirInstructionKind::Compute:
  case MirInstructionKind::Load:
  case MirInstructionKind::Initialize:
  case MirInstructionKind::Assign:
  case MirInstructionKind::Modify:
  case MirInstructionKind::Move:
  case MirInstructionKind::Borrow:
  case MirInstructionKind::ActivateBorrow:
  case MirInstructionKind::CallInput:
  case MirInstructionKind::EndBorrow:
  case MirInstructionKind::Lifecycle:
  case MirInstructionKind::CallBody:
    return true;
  case MirInstructionKind::Call:
    return !instruction.elementCleanup && !instruction.nativeCalleeType &&
           !instruction.nativeCallbackAdapter;
  default:
    return false;
  }
}

bool unknownSourceInvocation(const MirProgram &program, const MirBody &body,
                             const MirInstruction &instruction,
                             const MirInvocationTargets &targets) {
  if (!targets.boundary || certifiedDirectCall(program, instruction))
    return false;
  if (instruction.nativeCalleeType || instruction.nativeCallbackAdapter)
    return false; // Native invocation keeps its explicit unsafe ABI
                  // obligations.
  if (instruction.functionTarget) {
    const auto *function =
        program.findFunctionInstance(*instruction.functionTarget);
    if (function && function->linkage == LanguageLinkage::C &&
        function->definitionKind != MirDefinitionKind::Source)
      return false; // A declared foreign boundary, not an unknown GTI body.
  }
  if (instruction.kind == MirInstructionKind::Drop) {
    for (const auto &event : instruction.lifecycle)
      if (event.kind == MirLifecycleEventKind::Drop && event.source != 0 &&
          event.source <= body.dropObligations.size() &&
          mirDropHasPolymorphicCleanup(
              body.dropObligations[event.source - 1].dropType))
        return true;
    return false;
  }
  if (instruction.kind == MirInstructionKind::CleanupBeforeAssign)
    return instruction.elementCleanup
               ? mirDropHasPolymorphicCleanup(*instruction.elementCleanup)
           : instruction.replacementCleanup
               ? mirDropHasPolymorphicCleanup(*instruction.replacementCleanup)
               : !targets.addresses.empty();
  // Base initialization retains its existing separate contract. A proved
  // bodyless Construct already returned above with boundary=false; an
  // unproven Construct must not hide a possible GTI persistent write.
  if (instruction.kind == MirInstructionKind::InitializeBase)
    return false;
  // What a constructor defined elsewhere touches is known.
  if (instruction.kind == MirInstructionKind::Construct)
    return !instruction.constructorTarget ||
           !program.packageConstructor(*instruction.constructorTarget);
  // So is what such a lambda does.
  if (instruction.kind == MirInstructionKind::Call && instruction.lambdaTarget)
    return !program.packageLambda(*instruction.lambdaTarget);
  // So is what a virtual call on a whole object reaches.
  if (instruction.kind == MirInstructionKind::Call &&
      instruction.dispatch == CallDispatch::Virtual &&
      !targets.addresses.empty() &&
      std::ranges::all_of(targets.addresses, [&](const auto target) {
        return importedBody(program, target);
      }))
    return false;
  return instruction.kind == MirInstructionKind::Call &&
         instruction.intrinsic == IntrinsicKind::None &&
         instruction.synchronization.kind == SynchronizationOperationKind::None;
}

void record(std::vector<MirBorrowAuditFinding> &findings, const MirBody &body,
            MirBodyAddress address, const MirVerificationResult &proof,
            const char *kind) {
  const auto &error = proof.errors.front();
  MirBorrowAuditFinding finding{.body = address,
                                .block = error.block,
                                .instruction = error.instruction,
                                .detail =
                                    std::string(kind) + ": " + error.message};
  attachMirFindingSource(body, finding);
  if (error.message.find("call input is invalidated") != std::string::npos)
    finding.context = "Earlier reference or borrowed-state inputs are already "
                      "bound while this later input is evaluated.";
  else if (const MirBlock *block = body.findBlock(error.block))
    for (const auto &instruction : block->instructions) {
      if (instruction.id != error.instruction)
        continue;
      const MirPlace *place = instruction.destination
                                  ? body.findPlace(*instruction.destination)
                                  : nullptr;
      if (instruction.kind == MirInstructionKind::CleanupBeforeAssign)
        finding.context =
            "Replacing this live object runs its previous value's cleanup.";
      else if (instruction.kind != MirInstructionKind::Drop)
        break;
      else if (block->activeFailure != 0)
        finding.context = "Earlier untransferred temporaries are cleaned if "
                          "this operation propagates a failure.";
      else if (place != nullptr && place->root == MirPlaceRootKind::Binding)
        finding.context = "This automatic object's cleanup runs at scope exit.";
      else
        finding.context = "Remaining temporaries are cleaned at this "
                          "full-expression boundary.";
    }
  if (error.borrow.loan != 0)
    finding.loans.push_back(error.borrow.loan);
  findings.push_back(std::move(finding));
}

// A body requires the class inventory if it, or anything it calls or forms an
// adapter to, needs it there. Asking one body solves its carrier flow, so the
// closure asks only where no callee already decides it: by strongly connected
// component, callees first. With `wanted`, only those bodies and what they
// reach are decided, and every other body is marked as requiring it.
void requireClassInventory(
    std::vector<Node> &nodes,
    const std::vector<std::pair<std::size_t, std::size_t>> &adapterEdges,
    const std::map<AddressKey, std::size_t> &indices, const MirProgram &program,
    MirCarrierAnalysis &analysis, const std::vector<MirBodyAddress> *wanted) {
  const std::size_t count = nodes.size();
  std::vector<std::vector<std::size_t>> callees(count);
  for (std::size_t caller = 0; caller < count; ++caller)
    for (const auto &invocation : nodes[caller].invocations)
      callees[caller].insert(callees[caller].end(), invocation.targets.begin(),
                             invocation.targets.end());
  for (const auto &[target, caller] : adapterEdges)
    callees[caller].push_back(target);
  std::vector<std::size_t> roots;
  if (wanted) {
    for (const auto address : *wanted)
      if (const auto found = indices.find(key(address)); found != indices.end())
        roots.push_back(found->second);
  } else {
    for (std::size_t index = 0; index < count; ++index)
      roots.push_back(index);
  }
  const auto local = [&](std::size_t index) {
    const auto &node = nodes[index];
    if (node.address.owner == 0 && node.body->blocks.empty())
      return false; // Not of the program.
    // A checked package definition is a leaf the producer has closed.
    if (node.address.kind == MirBodyKind::Function &&
        program.checkedPackageDefinition(node.address.owner))
      return false;
    return analysis.requiresClassInventory(*node.body);
  };
  // Tarjan's algorithm emits each component after all it reaches.
  constexpr std::size_t unvisited = static_cast<std::size_t>(-1);
  std::vector<std::size_t> order(count, unvisited), low(count, 0);
  std::vector<bool> onStack(count, false);
  std::vector<std::size_t> stack;
  std::size_t next = 0;
  struct Frame {
    std::size_t node;
    std::size_t edge;
  };
  const auto enter = [&](std::size_t index, std::vector<Frame> &frames) {
    order[index] = low[index] = next++;
    stack.push_back(index);
    onStack[index] = true;
    frames.push_back({index, 0});
  };
  for (const auto root : roots) {
    if (order[root] != unvisited)
      continue;
    std::vector<Frame> frames;
    enter(root, frames);
    while (!frames.empty()) {
      auto &frame = frames.back();
      if (frame.edge < callees[frame.node].size()) {
        const auto target = callees[frame.node][frame.edge++];
        if (order[target] == unvisited)
          enter(target, frames);
        else if (onStack[target])
          low[frame.node] = std::min(low[frame.node], order[target]);
        continue;
      }
      const auto index = frame.node;
      frames.pop_back();
      if (!frames.empty())
        low[frames.back().node] = std::min(low[frames.back().node], low[index]);
      if (low[index] != order[index])
        continue;
      std::vector<std::size_t> component;
      std::size_t member = 0;
      do {
        member = stack.back();
        stack.pop_back();
        onStack[member] = false;
        component.push_back(member);
      } while (member != index);
      // Callees outside the component are decided already.
      bool required = std::ranges::any_of(component, [&](std::size_t caller) {
        return std::ranges::any_of(callees[caller], [&](std::size_t target) {
          return nodes[target].requiresClassInventory;
        });
      });
      if (!required)
        required = std::ranges::any_of(component, local);
      for (const auto caller : component)
        nodes[caller].requiresClassInventory = required;
    }
  }
  for (std::size_t index = 0; index < count; ++index)
    if (order[index] == unvisited)
      nodes[index].requiresClassInventory = true;
}

enum class StorageExport { Closed, Application, NativePackage };

// With `findings`, every rejected invocation is collected (the audit form);
// without, the first rejection is the verification result.
MirVerificationResult analyzePersistentStorageEffects(
    const MirProgram &program, std::vector<MirBorrowAuditFinding> *findings,
    MirStorageSummaries *exports = nullptr,
    StorageExport exportKind = StorageExport::Closed,
    const std::vector<MirBodyAddress> *wanted = nullptr,
    const mir_detail::NativeBorrowVerification *native = nullptr) {
  if (program.requiresNativeBorrowProof() && !native)
    return {{{.message = "MIR requires native borrow proof authority"}}};
  // Diagnostics may collect failures under the same private policy, but
  // cannot publish an ordinary reusable storage summary. The closed form only
  // tells which functions touch no such storage, which no borrow rule decides.
  if (native && (!program.requiresNativeBorrowProof() ||
                 (exports && exportKind != StorageExport::Closed)))
    return {{{.message = "native verification cannot publish ordinary storage "
                         "summaries"}}};
  const bool nativePackage = exportKind == StorageExport::NativePackage;
  std::vector<SymbolId> persistent;
  for (const auto &step : program.programInitializationPlan().steps)
    persistent.push_back(step.symbol);
  for (const auto &storage : program.threadLocalStorage())
    persistent.push_back(storage.symbol);
  for (const auto &storage : program.omittedStatics())
    persistent.push_back(storage.symbol);
  std::sort(persistent.begin(), persistent.end());
  persistent.erase(std::unique(persistent.begin(), persistent.end()),
                   persistent.end());
  if (persistent.empty() && !exports && program.lifecycleStorage().empty() &&
      std::ranges::none_of(program.checkedPackageDefinitions(),
                           [](const auto &row) { return !row.second.empty(); }))
    return {};
  // Reuse whole-program verification's analysis (and its call summaries)
  // when this query runs inside it.
  std::optional<MirCarrierAnalysis> ownAnalysis;
  MirCarrierAnalysis *activeAnalysis = activeMirCarrierAnalysis(program);
  if (!activeAnalysis)
    activeAnalysis = &ownAnalysis.emplace(program);
  MirCarrierAnalysis &carrierAnalysis = *activeAnalysis;
  const auto isPersistent = [&](SymbolId symbol) {
    return std::binary_search(persistent.begin(), persistent.end(), symbol);
  };

  std::vector<Node> nodes;
  std::map<AddressKey, std::size_t> indices;
  for (const auto address : enumerateMirBodyAddresses(program)) {
    if (!sourceBody(program, address))
      continue; // Native/unsafe obligations are not ambient GTI proofs.
    indices.emplace(key(address), nodes.size());
    nodes.push_back(
        {.address = address, .body = findMirBody(program, address)});
  }

  // A checked definition is a leaf in this graph. The producer already
  // closed its transitive accesses. Keep those accesses attached to the
  // invocation, so the usual CFG loan checker sees them at the call site.
  std::vector<std::pair<MirBodyAddress, const std::vector<HirStorageAccess> *>>
      imports;
  // What the record of a body says that it accesses. The node of all calls
  // through a pointer follows those of the imports.
  std::vector<std::size_t> throughPointer;
  const auto known = [&](Node &leaf,
                         const std::vector<HirStorageAccess> &effects) {
    for (const auto &effect : effects) {
      if (effect.throughPointer) {
        throughPointer.push_back(nodes.size());
        continue;
      }
      if (!effect.symbol) {
        leaf.unknown = true;
        leaf.invocations.push_back({.unknown = true});
        continue;
      }
      if (!isPersistent(effect.symbol))
        return false;
      if (effect.initializer) {
        const auto found = indices.find(
            key({MirBodyKind::ThreadLocalInitializer, effect.symbol}));
        if (found == indices.end())
          return false;
        leaf.invocations.push_back(
            {.initializerGuard = effect.symbol, .targets = {found->second}});
        continue;
      }
      MirPersistentStorageAccess row{.symbol = effect.symbol,
                                     .access = effect.access,
                                     .destructiveTransfer =
                                         effect.destructiveTransfer};
      for (const auto &part : effect.parts)
        row.projections.push_back({.kind = part.kind,
                                   .field = part.field,
                                   .constantIndex = part.constantIndex});
      mergeAccess(leaf.direct, std::move(row));
    }
    leaf.summary = leaf.direct;
    return true;
  };
  for (const auto &[id, effects] : program.checkedPackageDefinitions()) {
    if (effects.empty())
      continue;
    const auto *fn = program.findFunctionInstance(id);
    if (!fn || fn->definitionKind != MirDefinitionKind::Declaration ||
        program.importedWithoutAmbientStorage(id))
      return mir_detail::verificationFailure(
          program.module(), 0, "invalid package storage definition");
    imports.push_back({{MirBodyKind::Function, id}, &effects});
  }
  for (const auto &[body, effects] : program.lifecycleStorage()) {
    const auto [kind, id] = body;
    if (!importedBody(program, {kind, id}))
      return mir_detail::verificationFailure(
          program.module(), 0, "invalid package storage definition");
    imports.push_back({{kind, id}, &effects});
  }
  const MirBody noBody;
  for (const auto &storage : program.omittedStatics())
    if (storage.initializer)
      imports.push_back({{MirBodyKind::ThreadLocalInitializer, storage.symbol},
                         &*storage.initializer});
  // One initializer can be the first to use another's storage.
  std::ranges::stable_partition(imports, [](const auto &row) {
    return row.first.kind == MirBodyKind::ThreadLocalInitializer;
  });
  for (std::size_t at = 0; at < imports.size(); ++at)
    if (imports[at].first.kind == MirBodyKind::ThreadLocalInitializer)
      indices.emplace(key(imports[at].first), nodes.size() + at);
  for (const auto &[address, effects] : imports) {
    if (const auto [at, unique] = indices.emplace(key(address), nodes.size());
        !unique && at->second != nodes.size())
      return mir_detail::verificationFailure(
          program.module(), 0, "invalid package storage definition");
    const bool omitted = address.kind == MirBodyKind::ThreadLocalInitializer;
    Node leaf{.address = address,
              .body = omitted ? &noBody : findMirBody(program, address)};
    if (!known(leaf, *effects))
      return mir_detail::verificationFailure(program.module(), 0,
                                             "absent imported storage root");
    nodes.push_back(std::move(leaf));
  }
  // A call through a pointer can access whatever any address-taken body can:
  // those of this program, and those that an edited one omits. The record of an
  // application's body says only that it makes such a call, because the next
  // build can have other targets. It says the same of the thread-local storage
  // that it may initialize, because a check asks whether that is new.
  const bool symbolic = exports && exportKind == StorageExport::Application;
  const std::size_t pointerCall = nodes.size();
  {
    Node call{.body = &noBody};
    const auto &assumed = program.assumedPointerTargets();
    if (!known(call, assumed.storage))
      return mir_detail::verificationFailure(program.module(), 0,
                                             "absent imported storage root");
    std::vector<MirBodyAddress> targets;
    mir_detail::addressTakenTargets(program, targets);
    // One without a body or accesses here is a native function, or a definition
    // that is known to have none.
    const auto silent = [&](MirBodyAddress address) {
      const auto *function = address.kind == MirBodyKind::Function
                                 ? program.findFunctionInstance(address.owner)
                                 : nullptr;
      if (address.kind == MirBodyKind::Lambda)
        return program.packageLambda(address.owner) != nullptr;
      return function && (function->linkage == LanguageLinkage::C ||
                          program.checkedPackageDefinition(function->id) ||
                          program.importedWithoutAmbientStorage(function->id));
    };
    Invocation any;
    for (const auto address : targets)
      if (const auto found = indices.find(key(address)); found != indices.end())
        any.targets.push_back(found->second);
      else if (!silent(address))
        call.unknown = any.unknown = true;
    call.invocations.push_back(std::move(any));
    nodes.push_back(std::move(call));
  }
  // A package or an incremental build can introduce implementations that
  // were absent here. Propagate that proof dependency through the same
  // transitive call graph as storage effects, including recursive callers.
  const bool checkInventory = exports && exportKind != StorageExport::Closed;
  std::vector<std::pair<std::size_t, std::size_t>> adapterEdges;
  mir_detail::MirInvocationQueries invocations(program);
  for (const auto index : throughPointer)
    if (index != pointerCall)
      nodes[index].invocations.push_back({.targets = {pointerCall}});
  for (std::size_t index = 0; index < pointerCall; ++index) {
    auto &node = nodes[index];
    if (node.body == &noBody || importedBody(program, node.address))
      continue;
    // Without a persistent symbol place there can be no canonical direct
    // access to that storage. Calls are still closed below for every body.
    if (std::any_of(node.body->places.begin(), node.body->places.end(),
                    [&](const auto &place) {
                      return place.root == MirPlaceRootKind::Symbol &&
                             isPersistent(place.symbol);
                    })) {
      std::vector<MirPersistentStorageAccess> direct;
      auto proof = verifyMirPersistentStorageLoanFlow(
          *node.body, node.address.owner, {}, &direct, nullptr, {}, &program,
          &carrierAnalysis, native);
      if (!proof.valid()) {
        if (findings == nullptr)
          return proof;
        if (isPersistent(proof.errors.front().conflictingStorage))
          record(*findings, *node.body, node.address, proof, "direct");
      }
      node.directSites = direct;
      for (const auto &access : direct)
        if (isPersistent(access.symbol)) {
          if (access.destructiveTransfer)
            return mir_detail::verificationFailure(
                *node.body, node.address.owner,
                "persistent storage cannot be destructively transferred "
                "without a represented restoration proof",
                access.block, access.instruction);
          mergeAccess(node.summary, access);
        }
      node.direct = node.summary;
    }
    // Named storage summaries describe transitive accesses to persistent
    // roots. Native entries also account for callbacks the consumer may
    // introduce. Raw dereferences and native callees keep their explicit
    // unsafe obligations in both forms.
    //
    // The older ambient-storage import proof (functionsWithoutAmbientStorage)
    // stays stronger than a local loan check: taking a persistent address, an
    // unchecked raw dereference, or a call outside the closed graph prevents
    // it from certifying a function as free of ambient storage.
    const bool closedExport = exports && exportKind == StorageExport::Closed;
    if (closedExport)
      node.unknown =
          std::ranges::any_of(node.body->places, [&](const auto &place) {
            return (place.root == MirPlaceRootKind::Symbol &&
                    (isPersistent(place.symbol) ||
                     program.findForeignStorage(place.symbol))) ||
                   std::ranges::any_of(
                       place.projections, [](const auto &projection) {
                         return projection.kind ==
                                    MirProjectionKind::RawIndex ||
                                projection.kind ==
                                    MirProjectionKind::RawDereference;
                       });
          });
    const auto inert = inertDrops(*node.body);
    // An async body suspends after its await_suspend report: other code runs
    // before it resumes, as if that call invoked an unknown GTI target.
    std::set<MirInstructionId> suspensionReports;
    for (const auto &block : node.body->blocks) {
      const MirBlock *target =
          block.terminator.kind == MirTerminatorKind::Branch
              ? node.body->findBlock(block.terminator.target)
              : nullptr;
      if (target != nullptr &&
          target->terminator.kind == MirTerminatorKind::Suspend &&
          block.terminator.value &&
          block.terminator.value->kind == MirOperandKind::Value)
        if (const MirValue *report =
                node.body->findValue(block.terminator.value->value))
          suspensionReports.insert(report->definition);
    }
    for (const auto &block : node.body->blocks) {
      if (!block.reachable)
        continue;
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone || inert.contains(instruction.id))
          continue;
        // Forming an adapter can expose its private target without a call.
        // These are dependencies of the proof, not storage accesses now.
        if (checkInventory) {
          const auto add = [&](MirBodyKind kind, std::size_t id) {
            const auto found = indices.find({kind, id});
            if (found != indices.end())
              adapterEdges.emplace_back(found->second,
                                        indices.at(key(node.address)));
          };
          if (instruction.functionPointerFunctionTarget)
            add(MirBodyKind::Function,
                *instruction.functionPointerFunctionTarget);
          if (instruction.functionPointerLambdaTarget)
            add(MirBodyKind::Lambda, *instruction.functionPointerLambdaTarget);
          if (instruction.nativeCallbackAdapter)
            if (auto *cb = program.findNativeCallbackAdapter(
                    *instruction.nativeCallbackAdapter))
              add(MirBodyKind::Function, cb->target);
          if (instruction.threadTaskAdapter)
            if (auto *task = program.findThreadTaskAdapter(
                    *instruction.threadTaskAdapter)) {
              if (task->functionTarget)
                add(MirBodyKind::Function, *task->functionTarget);
              if (task->lambdaTarget)
                add(MirBodyKind::Lambda, *task->lambdaTarget);
            }
        }
        const bool invokesPointer =
            instruction.intrinsic == IntrinsicKind::FunctionPointerInvoke;
        auto targets = invocations.targets(*node.body, instruction);
        // The producer's address-taken targets do not bound a consumer's
        // callback. Keep known edges and assume any ambient access here.
        const bool consumerCallback = nativePackage && invokesPointer;
        node.consumerCallback |= consumerCallback;
        Invocation invocation{
            .block = block.id,
            .instruction = instruction.id,
            .initializerGuard =
                instruction.kind == MirInstructionKind::EnsureThreadLocal
                    ? instruction.threadLocalStorage
                    : 0,
            .unknown = consumerCallback ||
                       (!invokesPointer &&
                        unknownSourceInvocation(program, *node.body,
                                                instruction, targets)) ||
                       suspensionReports.contains(instruction.id)};
        const bool certified = certifiedDirectCall(program, instruction);
        if (certified &&
            program.checkedPackageDefinition(*instruction.functionTarget) &&
            !program.importedWithoutAmbientStorage(
                *instruction.functionTarget)) {
          // Bodyless GTI calls need not be enumerated as executable targets.
          auto found = indices.find(
              key({MirBodyKind::Function, *instruction.functionTarget}));
          if (found == indices.end())
            return mir_detail::verificationFailure(
                *node.body, node.address.owner,
                "missing checked package storage effects", block.id,
                instruction.id);
          invocation.targets.push_back(found->second);
        }
        if (closedExport && !certified &&
            (targets.boundary || !representedForStorageExport(instruction)))
          invocation.unknown = true;
        if (invokesPointer) {
          invocation.targets.push_back(pointerCall);
          targets.addresses.clear();
        }
        for (const auto address : targets.addresses) {
          const auto found = indices.find(key(address));
          if (found != indices.end()) {
            if (invocation.targets.empty() ||
                invocation.targets.front() != found->second)
              invocation.targets.push_back(found->second);
          } else if (closedExport && !certified)
            invocation.unknown = true;
        }
        if (invocation.unknown || !invocation.targets.empty()) {
          node.unknown |= invocation.unknown;
          node.invocations.push_back(std::move(invocation));
        }
      }
    }
  }

  for (std::size_t caller = 0; caller < nodes.size(); ++caller)
    for (const auto &invocation : nodes[caller].invocations)
      for (const auto target : invocation.targets)
        if (symbolic && target == pointerCall)
          nodes[caller].callsThroughPointer = true;
        else if (symbolic && invocation.initializerGuard)
          nodes[caller].initializes.insert(invocation.initializerGuard);
        else
          nodes[target].callers.push_back(caller);
  // One entry per distinct caller: a body with many invocations of the same
  // callee (a long sequence of formatted writes, say) must not be merged into
  // once per invocation on every closure step (issue #247).
  for (auto &node : nodes) {
    std::sort(node.callers.begin(), node.callers.end());
    node.callers.erase(std::unique(node.callers.begin(), node.callers.end()),
                       node.callers.end());
  }

  // A finite monotone closure over structural place/access facts, including
  // recursion. Source order and effect-summary claims confer no authority.
  std::deque<StorageWorkItem> work;
  std::vector<bool> queued(nodes.size(), true);
  for (std::size_t index = 0; index < nodes.size(); ++index)
    work.push_back({index});
  while (!work.empty()) {
    const auto target = work.front().value;
    work.pop_front();
    queued[target] = false;
    for (const auto caller : nodes[target].callers) {
      bool changed = false;
      if (nodes[target].unknown && !nodes[caller].unknown) {
        nodes[caller].unknown = true;
        changed = true;
      }
      if (nodes[target].consumerCallback && !nodes[caller].consumerCallback) {
        nodes[caller].consumerCallback = true;
        changed = true;
      }
      if (nodes[target].callsThroughPointer &&
          !nodes[caller].callsThroughPointer) {
        nodes[caller].callsThroughPointer = true;
        changed = true;
      }
      if (caller != target)
        for (const auto symbol : nodes[target].initializes)
          changed |= nodes[caller].initializes.insert(symbol).second;
      // Recursive self-edges must not mutate a vector while iterating it.
      if (caller != target)
        for (const auto &access : nodes[target].summary)
          changed |= mergeAccess(nodes[caller].summary, access);
      if (changed && !queued[caller]) {
        queued[caller] = true;
        work.push_back({caller});
      }
    }
  }

  const auto hasEffects = [&](const Invocation &invocation) {
    return invocation.unknown ||
           std::ranges::any_of(invocation.targets, [&](auto target) {
             return nodes[target].unknown || !nodes[target].summary.empty() ||
                    nodes[target].callsThroughPointer;
           });
  };
  const auto emitSummaries = [&] {
    if (!symbolic && !program.threadLocalStorage().empty()) {
      // The loan checker skips a ready TLS initializer at each invocation,
      // whereas an exported summary unions all paths. Seed only guards
      // whose target closure contributes a known or unknown effect.
      std::vector<std::size_t> pending;
      for (std::size_t index = 0; index < nodes.size(); ++index) {
        auto &node = nodes[index];
        if (std::ranges::any_of(node.invocations, [&](const auto &invocation) {
              return invocation.initializerGuard != 0 && hasEffects(invocation);
            })) {
          node.conditionalEffects = true;
          pending.push_back(index);
        }
      }
      for (std::size_t next = 0; next < pending.size(); ++next)
        for (const auto caller : nodes[pending[next]].callers)
          if (!nodes[caller].conditionalEffects) {
            nodes[caller].conditionalEffects = true;
            pending.push_back(caller);
          }
    }
    if (checkInventory)
      requireClassInventory(nodes, adapterEdges, indices, program,
                            carrierAnalysis, wanted);
    exports->functions.resize(program.functionInstances().size());
    exports->constructors.resize(program.constructorInstances().size());
    exports->destructors.resize(program.destructorInstances().size());
    if (checkInventory)
      exports->lambdas.resize(program.lambdaInstances().size());
    for (auto &node : nodes) {
      auto *rows =
          node.address.kind == MirBodyKind::Function ? &exports->functions
          : node.address.kind == MirBodyKind::Constructor
              ? &exports->constructors
          : node.address.kind == MirBodyKind::Lambda     ? &exports->lambdas
          : node.address.kind == MirBodyKind::Destructor ? &exports->destructors
                                                         : nullptr;
      auto *row =
          rows && node.address.owner && node.address.owner <= rows->size()
              ? &(*rows)[node.address.owner - 1]
          : node.address.kind == MirBodyKind::ThreadLocalInitializer &&
                  node.body != &noBody
              ? &exports->threadLocals[node.address.owner]
              : nullptr;
      if (row)
        *row = {.accesses = std::move(node.summary),
                .unknown = node.unknown,
                .requiresClassInventory = node.requiresClassInventory,
                .conditionalEffects = node.conditionalEffects,
                .callsThroughPointer = node.callsThroughPointer,
                .initializes = std::move(node.initializes),
                .requiresSourceForCallbackStorage =
                    node.requiresSourceForCallbackStorage};
    }
  };
  if (exports && !nativePackage) {
    emitSummaries();
    return {};
  }

  for (auto &node : nodes) {
    if (nativePackage && (persistent.empty() || !node.consumerCallback))
      continue;
    const bool protectedPersistentInput = std::any_of(
        node.body->blocks.begin(), node.body->blocks.end(),
        [&](const auto &block) {
          return block.reachable &&
                 std::any_of(
                     block.instructions.begin(), block.instructions.end(),
                     [&](const auto &input) {
                       const auto direct = [&](const MirOperand &operand) {
                         const auto *place =
                             node.body->findPlace(operand.place);
                         return (operand.kind == MirOperandKind::BorrowRead ||
                                 operand.kind == MirOperandKind::BorrowWrite) &&
                                place &&
                                place->root == MirPlaceRootKind::Symbol &&
                                place->capture == 0 &&
                                isPersistent(place->symbol);
                       };
                       if (!input.tombstone &&
                           ((input.receiver && direct(*input.receiver)) ||
                            std::any_of(input.operands.begin(),
                                        input.operands.end(), direct)))
                         return true;
                       if (input.tombstone ||
                           input.kind != MirInstructionKind::CallInput ||
                           (input.callInputKind !=
                                HirCallInputKind::ReadBorrow &&
                            input.callInputKind !=
                                HirCallInputKind::MutableBorrow) ||
                           input.operands.size() != 1)
                         return false;
                       const auto *place =
                           node.body->findPlace(input.operands.front().place);
                       return place &&
                              place->root == MirPlaceRootKind::Symbol &&
                              place->capture == 0 &&
                              isPersistent(place->symbol);
                     });
        });
    if (node.body->loans.empty() && !protectedPersistentInput)
      continue;
    std::vector<MirPersistentStorageAccess> hidden;
    std::map<MirInstructionId, const Invocation *> roots;
    for (const auto &invocation : node.invocations) {
      if (!hasEffects(invocation))
        continue;
      roots.emplace(invocation.instruction, &invocation);
      hidden.push_back(
          {.block = invocation.block, .instruction = invocation.instruction});
    }
    if (hidden.empty() && !protectedPersistentInput)
      continue;
    using QueryKey = std::pair<MirInstructionId, std::vector<SymbolId>>;
    std::map<QueryKey, std::vector<MirPersistentStorageAccess>> cache;
    std::optional<std::pair<MirBlockId, QueryKey>> lastQuery;
    const auto walkInvocation = [&](const Invocation &root,
                                    const QueryKey &queryKey,
                                    const auto &visitTarget) {
      bool unknown = false;
      std::vector<bool> visited(nodes.size(), false);
      std::vector<std::size_t> pending;
      const auto visitInvocation = [&](const Invocation &invocation) {
        if (invocation.initializerGuard != 0 &&
            std::binary_search(queryKey.second.begin(), queryKey.second.end(),
                               invocation.initializerGuard))
          return;
        unknown |= invocation.unknown;
        for (const auto target : invocation.targets)
          if (!visited[target] &&
              (nodes[target].unknown || !nodes[target].summary.empty())) {
            visited[target] = true;
            pending.push_back(target);
          }
      };
      visitInvocation(root);
      while (!pending.empty()) {
        const auto target = pending.back();
        pending.pop_back();
        visitTarget(nodes[target]);
        for (const auto &invocation : nodes[target].invocations)
          visitInvocation(invocation);
      }
      return unknown;
    };
    const MirPersistentStorageEffectQuery query =
        [&](MirBlockId block, MirInstructionId instruction,
            std::span<const SymbolId> readySymbols) {
          lastQuery.reset();
          // With no live persistent/unknown origin there is no ambient loan to
          // conflict with. Ordinary local/parameter/capture loans still use
          // the existing checker; callers validate their concrete arguments.
          if (std::none_of(readySymbols.begin(), readySymbols.end(),
                           [&](SymbolId symbol) {
                             return symbol == 0 || isPersistent(symbol);
                           }))
            return std::vector<MirPersistentStorageAccess>{};
          std::vector<SymbolId> ready;
          for (const auto symbol : readySymbols)
            if (program.findThreadLocalStorage(symbol))
              ready.push_back(symbol);
          std::sort(ready.begin(), ready.end());
          ready.erase(std::unique(ready.begin(), ready.end()), ready.end());
          QueryKey queryKey{instruction, std::move(ready)};
          if (findings)
            lastQuery.emplace(block, queryKey);
          if (const auto found = cache.find(queryKey); found != cache.end())
            return found->second;
          std::vector<MirPersistentStorageAccess> accesses;
          const auto root = roots.find(instruction);
          if (root == roots.end() || root->second->block != block)
            return accesses;
          const bool unknown =
              walkInvocation(*root->second, queryKey, [&](const Node &target) {
                for (const auto &access : target.direct)
                  mergeAccess(accesses, access);
              });
          if (unknown)
            for (const auto symbol : persistent)
              mergeAccess(accesses,
                          {.symbol = symbol, .access = AccessMode::Mutable});
          cache.emplace(std::move(queryKey), accesses);
          return accesses;
        };
    if (findings == nullptr) {
      auto proof = verifyMirPersistentStorageLoanFlow(
          *node.body, node.address.owner, hidden, nullptr, &query, persistent,
          &program, &carrierAnalysis, native);
      if (!proof.valid()) {
        if (!nativePackage)
          return proof;
        // The producer checked its own callback targets; a consumer can
        // introduce a target that conflicts with this body's loan.
        node.requiresSourceForCallbackStorage = true;
      }
      continue;
    }
    // Names what a rejected invocation reaches: an unknown GTI target, or the
    // first transitive direct access to the protected persistent symbol.
    const auto explain = [&](MirBorrowAuditFinding &finding,
                             const MirBody &body, const Invocation &root) {
      std::vector<SymbolId> protectedSymbols;
      if (const MirLoan *loan = body.findLoan(
              finding.loans.empty() ? 0 : finding.loans.front())) {
        const auto symbolOf = [&](MirPlaceId id) {
          const MirPlace *place = body.findPlace(id);
          if (place != nullptr && place->root == MirPlaceRootKind::Symbol)
            protectedSymbols.push_back(place->symbol);
        };
        symbolOf(loan->source);
        for (const auto &dependency : loan->additionalDependencies)
          symbolOf(dependency.source);
      }
      std::vector<bool> visited(nodes.size(), false);
      std::vector<std::size_t> pending;
      const auto visitInvocation = [&](const Invocation &invocation) {
        finding.unknownEffects |= invocation.unknown;
        for (const auto target : invocation.targets)
          if (!visited[target]) {
            visited[target] = true;
            pending.push_back(target);
          }
      };
      visitInvocation(root);
      while (!pending.empty() && !finding.accessBody) {
        const auto target = pending.front();
        pending.erase(pending.begin());
        for (const auto &site : nodes[target].directSites)
          if (std::find(protectedSymbols.begin(), protectedSymbols.end(),
                        site.symbol) != protectedSymbols.end()) {
            finding.accessBody = nodes[target].address;
            finding.accessBlock = site.block;
            finding.accessInstruction = site.instruction;
            break;
          }
        for (const auto &invocation : nodes[target].invocations)
          visitInvocation(invocation);
      }
    };
    const auto collectPackageSources = [&](MirBorrowAuditFinding &finding,
                                           const MirVerificationError &error,
                                           const Invocation &root) {
      if (!lastQuery || lastQuery->first != error.block ||
          lastQuery->second.first != error.instruction)
        return;
      const auto &queryKey = lastQuery->second;
      const auto effects = cache.find(queryKey);
      if (effects == cache.end() ||
          std::ranges::none_of(effects->second, [&](const auto &effect) {
            return effect.symbol == error.conflictingStorage &&
                   (effect.access == AccessMode::Mutable) == error.borrow.write;
          }))
        return;
      bool ambiguous = false;
      const bool unknown =
          walkInvocation(root, queryKey, [&](const Node &target) {
            const auto address = target.address;
            if (address.kind != MirBodyKind::Function ||
                !program.checkedPackageDefinition(address.owner))
              return;
            const auto *fn = program.findFunctionInstance(address.owner);
            if (!fn || fn->definitionKind != MirDefinitionKind::Declaration ||
                target.body != &fn->body) {
              ambiguous = true;
              return;
            }
            if (target.unknown ||
                std::ranges::any_of(target.direct, [&](const auto &effect) {
                  return effect.symbol == error.conflictingStorage;
                }))
              finding.packageSourceCandidates.push_back(address);
          });
      finding.packageCandidateCoverageComplete =
          !unknown && !ambiguous && !finding.packageSourceCandidates.empty();
    };
    // The loan-flow engine stops at its first rejection. Retire each rejected
    // invocation and re-run until the body is accepted or the rejection is not
    // an invocation's. Every continuing iteration erases one hidden site.
    for (;;) {
      lastQuery.reset();
      auto proof = verifyMirPersistentStorageLoanFlow(
          *node.body, node.address.owner, hidden, nullptr, &query, persistent,
          &program, &carrierAnalysis, native);
      if (proof.valid())
        break;
      const auto &error = proof.errors.front();
      // Structural failures from the shared loan verifier remain internal
      // errors. Only an actual access to a persistent symbol is a finding.
      if (!isPersistent(error.conflictingStorage))
        break;
      const auto rejected =
          std::find_if(hidden.begin(), hidden.end(), [&](const auto &access) {
            return access.block == error.block &&
                   access.instruction == error.instruction;
          });
      record(*findings, *node.body, node.address, proof,
             rejected == hidden.end() ? "direct" : "invocation");
      if (rejected == hidden.end())
        break;
      if (const auto root = roots.find(rejected->instruction);
          root != roots.end()) {
        explain(findings->back(), *node.body, *root->second);
        collectPackageSources(findings->back(), error, *root->second);
      }
      roots.erase(rejected->instruction);
      hidden.erase(rejected);
    }
  }
  if (nativePackage) {
    // Propagate through both invocation and adapter edges.
    for (const auto &[target, caller] : adapterEdges)
      nodes[target].callers.push_back(caller);
    std::vector<std::size_t> pending;
    for (std::size_t index = 0; index < nodes.size(); ++index)
      if (nodes[index].requiresSourceForCallbackStorage)
        pending.push_back(index);
    for (std::size_t next = 0; next < pending.size(); ++next)
      for (const auto caller : nodes[pending[next]].callers)
        if (!nodes[caller].requiresSourceForCallbackStorage) {
          nodes[caller].requiresSourceForCallbackStorage = true;
          pending.push_back(caller);
        }
    emitSummaries();
  }
  return {};
}

} // namespace

MirVerificationResult verifyMirPersistentStorageEffects(
    const MirProgram &program,
    const mir_detail::NativeBorrowVerification *native) {
  return analyzePersistentStorageEffects(
      program, nullptr, nullptr, StorageExport::Closed, nullptr, native);
}

MirStorageSummaries
packageStorageSummaries(const MirProgram &program,
                        const std::vector<MirBodyAddress> *wanted) {
  MirStorageSummaries result;
  if (!analyzePersistentStorageEffects(program, nullptr, &result,
                                       StorageExport::Application, wanted)
           .valid())
    result = {};
  return result;
}

MirStorageSummaries nativePackageStorageSummaries(const MirProgram &program) {
  MirStorageSummaries result;
  if (!analyzePersistentStorageEffects(program, nullptr, &result,
                                       StorageExport::NativePackage)
           .valid())
    result = {};
  return result;
}

std::vector<MirStorageSummary>
functionStorageSummaries(const MirProgram &program,
                         const mir_detail::NativeBorrowVerification *native) {
  MirStorageSummaries result;
  if (!analyzePersistentStorageEffects(program, nullptr, &result,
                                       StorageExport::Closed, nullptr, native)
           .valid())
    return {};
  return std::move(result.functions);
}

std::unordered_set<HirFunctionInstanceId> functionsWithoutAmbientStorage(
    const MirProgram &program,
    const mir_detail::NativeBorrowVerification *native) {
  std::unordered_set<HirFunctionInstanceId> result;
  const auto summaries = functionStorageSummaries(program, native);
  for (std::size_t i = 0; i < summaries.size(); ++i)
    if (!summaries[i].unknown && summaries[i].accesses.empty())
      result.insert(i + 1);
  return result;
}

std::vector<MirBorrowAuditFinding> auditMirPersistentStorageBorrows(
    const MirProgram &program,
    const mir_detail::NativeBorrowVerification *native) {
  std::vector<MirBorrowAuditFinding> findings;
  (void)analyzePersistentStorageEffects(program, &findings, nullptr,
                                        StorageExport::Closed, nullptr, native);
  return findings;
}

} // namespace lang
