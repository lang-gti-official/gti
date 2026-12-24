#include "mir_carrier_flow.h"
#include "mir_carrier_types.h"

#include "gti/application_functions.h"
#include "gti/instance_identities.h"
#include "gti/mir_editor.h"
#include "gti/mir_effects.h"
#include "gti/optimization/dataflow.h"
#include "gti/source_graph.h"
#include "mir_flow_array.h"
#include "mir_flow_map.h"
#include "mir_function_summary.h"
#include "mir_text_contracts.h"
#include "mir_verification_queries.h"
#include <cstdlib>

#include <limits>
#include <llvm/ADT/ScopeExit.h>
#include <llvm/Support/thread.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <exception>
#include <functional>
#include <iterator>
#include <mutex>
#include <set>
#include <sstream>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace lang {
bool mirCleanupObservesContents(const MirProgram *program, const MirBody &body,
                                const MirInstruction &instruction) {
  // Body-only verification has no class inventory. The program pass checks
  // each destructor against its own receiver, not unrelated sibling fields.
  if (!program)
    return false;
  const auto observes = [&](const auto &self, const MirDropType &step) -> bool {
    if (step.destructor) {
      const auto *target = program->findDestructorInstance(*step.destructor);
      const auto *owner =
          target ? program->findClassInstance(target->owner) : nullptr;
      const auto observesElement = [&](const auto &visit,
                                       const SemanticType &type) -> bool {
        if (type.kind == SemanticType::Class) {
          const auto *element =
              findMirClassByType(*program, type, MirClassTypeMatch::First);
          if (element && element->lifecycleBoundBorrowCarrier)
            return true;
        }
        return std::any_of(type.arguments.begin(), type.arguments.end(),
                           [&](const auto &arg) { return visit(visit, arg); });
      };
      if (!owner || owner->lifecycleBoundBorrowCarrier ||
          observesElement(observesElement, owner->type))
        return true;
    }
    return step.polymorphicCleanup ||
           std::any_of(step.aggregate.begin(), step.aggregate.end(),
                       [&](const auto &child) { return self(self, child); });
  };
  if (instruction.kind == MirInstructionKind::CleanupBeforeAssign)
    return instruction.replacementCleanup &&
           observes(observes, *instruction.replacementCleanup);
  if (instruction.kind == MirInstructionKind::Drop)
    for (const auto &event : instruction.lifecycle)
      if (event.kind == MirLifecycleEventKind::Drop)
        if (const auto *drop = body.findDropObligation(event.source);
            drop && observes(observes, drop->dropType))
          return true;
  return false;
}

bool mirTypeMayHoldDependencies(const SemanticType &type,
                                const SemanticTypeTraits &traits) {
  return traits.containsBorrowedState || type.kind == SemanticType::Unknown ||
         type.kind == SemanticType::TypeParameter ||
         type.kind == SemanticType::Reference ||
         type.kind == SemanticType::StringView ||
         type.kind == SemanticType::CString ||
         type.kind == SemanticType::Class || type.kind == SemanticType::Enum ||
         type.kind == SemanticType::Array || type.kind == SemanticType::Lambda;
}

bool mirPlainStoredDependency(const MirLoan *loan, bool allowLifecycleBound) {
  return loan && loan->kind == MirLoanKind::Stored && !loan->entry &&
         !loan->escapes && !loan->parent && !loan->storedDependency &&
         (allowLifecycleBound || !loan->lifecycleBound) && !loan->twoPhase &&
         std::all_of(
             loan->additionalDependencies.begin(),
             loan->additionalDependencies.end(),
             [](const auto &dependency) { return dependency.parent == 0; });
}

bool mirPlainReadOnlyDependency(const MirLoan *loan, bool allowLifecycleBound) {
  return mirPlainStoredDependency(loan, allowLifecycleBound) &&
         loan->access == AccessMode::ReadOnly &&
         std::all_of(loan->additionalDependencies.begin(),
                     loan->additionalDependencies.end(),
                     [](const auto &dependency) {
                       return dependency.access == AccessMode::ReadOnly;
                     });
}

bool mirPlainSharedDependency(const MirLoan *loan, bool allowLifecycleBound) {
  return mirPlainReadOnlyDependency(loan, allowLifecycleBound) &&
         !loan->exclusiveSource;
}

bool mirReborrowedOwnerDependency(const MirBody &body, const MirLoan *loan) {
  if (!loan || loan->kind != MirLoanKind::Stored || loan->entry ||
      loan->escapes || !loan->parent || loan->storedDependency ||
      loan->lifecycleBound || loan->twoPhase || loan->storedField ||
      loan->referenceSelection || loan->access != AccessMode::ReadOnly ||
      !loan->additionalDependencies.empty() || !loan->conditions.empty())
    return false;
  const auto *source = body.findPlace(loan->source);
  return source && source->root == MirPlaceRootKind::Binding &&
         !source->capture && source->type.kind != SemanticType::Reference &&
         std::none_of(source->projections.begin(), source->projections.end(),
                      [](const MirPlaceProjection &projection) {
                        return projection.kind ==
                                   MirProjectionKind::Dereference ||
                               projection.kind == MirProjectionKind::Index;
                      });
}

std::optional<std::pair<MirPlaceId, AccessMode>>
mirHeldFieldReferent(const MirLoan &group, const std::vector<SymbolId> &fields,
                     bool soleReference) {
  if (group.additionalDependencies.empty() && soleReference) {
    if (!group.conditions.empty() ||
        (!group.designatedFields.empty() && group.designatedFields != fields))
      return std::nullopt;
    return std::pair{group.source, group.access};
  }
  std::optional<std::pair<MirPlaceId, AccessMode>> held;
  const auto select = [&](const auto &dependency) {
    if (dependency.designatedFields != fields)
      return true;
    if (held || !dependency.conditions.empty())
      return false;
    held.emplace(dependency.source, dependency.access);
    return true;
  };
  if (!select(group))
    return std::nullopt;
  for (const auto &dependency : group.additionalDependencies)
    if (!select(dependency))
      return std::nullopt;
  return held;
}

bool mirRootedGroup(const MirBody &body, const MirLoan &group,
                    MirLoanId reference) {
  if (group.kind != MirLoanKind::Stored || group.entry ||
      group.storedDependency || group.lifecycleBound || group.twoPhase ||
      !group.conditions.empty() || (group.parent && group.parent != reference))
    return false;
  // A reference to one of several owners needs the group to borrow each.
  const auto protects = [&](const MirLoan &loan) {
    const auto named = [&](MirPlaceId source) {
      return source == group.source ||
             std::any_of(group.additionalDependencies.begin(),
                         group.additionalDependencies.end(),
                         [&](const auto &held) {
                           return held.source == source && !held.parent;
                         });
    };
    return loan.additionalDependencies.empty() ||
           (loan.access == AccessMode::ReadOnly && named(loan.source) &&
            std::all_of(loan.additionalDependencies.begin(),
                        loan.additionalDependencies.end(),
                        [&](const auto &dependency) {
                          return !dependency.parent &&
                                 dependency.access == AccessMode::ReadOnly &&
                                 named(dependency.source);
                        }));
  };
  // The owner's contents, which flow follows, include what it holds.
  const auto held = [&](MirLoanId id) {
    const auto *contents = body.findLoan(id);
    return contents && contents->kind == MirLoanKind::Stored &&
           !contents->storedDependency && !contents->lifecycleBound &&
           !contents->twoPhase;
  };
  for (const auto *next = body.findLoan(reference); next;
       next = next->parent < next->id ? body.findLoan(next->parent) : nullptr)
    if (next->kind == MirLoanKind::Stored) {
      // A carrier's reference: the group names the owner itself, not the
      // carrier's field.
      const auto *owner = body.findPlace(group.source);
      const auto lends = [&](MirPlaceId source) {
        const auto *lent = body.findPlace(source);
        return lent && lent->root == owner->root &&
               lent->binding == owner->binding &&
               lent->projections.size() <= owner->projections.size() &&
               std::equal(lent->projections.begin(), lent->projections.end(),
                          owner->projections.begin());
      };
      // A view made through another view reaches the owner through that view's
      // own references, which the walk checks next.
      MirLoan carrier = *next;
      carrier.parent = 0;
      if (carrier.storedDependency && held(carrier.storedDependency))
        carrier.storedDependency = 0;
      if (!mirPlainStoredDependency(&carrier) || !owner ||
          !group.additionalDependencies.empty() ||
          (!lends(next->source) &&
           std::none_of(next->additionalDependencies.begin(),
                        next->additionalDependencies.end(),
                        [&](const auto &dependency) {
                          return lends(dependency.source);
                        })) ||
          owner->root != MirPlaceRootKind::Binding ||
          std::any_of(owner->projections.begin(), owner->projections.end(),
                      [](const auto &part) {
                        return part.kind != MirProjectionKind::Field;
                      }))
        return false;
    } else if ((next->kind != MirLoanKind::Local &&
                next->kind != MirLoanKind::Parameter &&
                next->kind != MirLoanKind::CallResult) ||
               (next->storedDependency && !held(next->storedDependency)) ||
               next->lifecycleBound || next->twoPhase ||
               next->referenceSelection || !protects(*next))
      return false;
  return true;
}

bool mirCoveredReference(const MirBody &body,
                         const std::vector<MirLoanId> &held,
                         MirLoanId reference) {
  const auto *loan = body.findLoan(reference);
  return loan &&
         (loan->kind == MirLoanKind::CallResult ||
          (loan->kind == MirLoanKind::Parameter && loan->entry)) &&
         !loan->escapes && loan->access == AccessMode::ReadOnly &&
         !loan->storedDependency && loan->additionalDependencies.empty() &&
         std::any_of(held.begin(), held.end(), [&](MirLoanId id) {
           const auto *group = body.findLoan(id);
           return mirPlainSharedDependency(group) &&
                  group->source == loan->source &&
                  mirRootedGroup(body, *group, reference);
         });
}

const MirLoan *
mappedTextStorageLoan(const MirBody &body, const MirLoan &access,
                      const ExpressionInfo &info, BorrowOriginKind origin,
                      std::span<const BorrowedFieldOrigin> fields) {
  if (access.kind != MirLoanKind::CallResult ||
      access.access != AccessMode::ReadOnly ||
      info.category != ValueCategory::Place ||
      (info.type.kind != SemanticType::StringView &&
       info.type.kind != SemanticType::CString) ||
      origin != BorrowOriginKind::Receiver || fields.size() != 1 ||
      fields.front().origin != BorrowOriginKind::Receiver ||
      fields.front().access != AccessMode::ReadOnly ||
      fields.front().sourceFields.empty() ||
      !fields.front().resultFields.empty() ||
      !fields.front().sourceConditions.empty() ||
      !fields.front().resultConditions.empty())
    return nullptr;
  const auto *owner = body.findPlace(access.source);
  const auto *parent = body.findLoan(access.parent);
  if (!owner || owner->root != MirPlaceRootKind::Binding ||
      !owner->projections.empty() || owner->type.kind != SemanticType::Class ||
      owner->traits.copyable || !mirPlainSharedDependency(parent) ||
      parent->source != access.source)
    return nullptr;
  return parent;
}

std::optional<std::size_t> mirRetainingParameterIndex(
    const MirBody &body, const std::vector<SemanticType> &parameterTypes,
    const std::vector<HirBindingId> &parameterBindings, MirCarrierRoot root) {
  if (root.kind != MirPlaceRootKind::Binding)
    return std::nullopt;
  std::optional<std::size_t> result;
  std::size_t offset = 0;
  std::set<HirBindingId> seen;
  for (const auto binding : parameterBindings) {
    if (!binding || !seen.insert(binding).second)
      return std::nullopt;
    const auto place = std::find_if(
        body.places.begin(), body.places.end(), [&](const auto &candidate) {
          return candidate.root == MirPlaceRootKind::Binding &&
                 candidate.binding == binding && candidate.projections.empty();
        });
    const bool pack = place != body.places.end() &&
                      place->type.kind == SemanticType::TypePack;
    if (pack && !place->type.concretePack)
      return std::nullopt;
    const auto count = pack ? place->type.arguments.size() : 1;
    if (offset > parameterTypes.size() ||
        count > parameterTypes.size() - offset)
      return std::nullopt;
    if (pack)
      for (std::size_t lane = 0; lane < count; ++lane)
        if (place->type.arguments[lane] != parameterTypes[offset + lane])
          return std::nullopt;
    if (binding == root.identity) {
      if (pack != root.packElement.has_value() ||
          (root.packElement && *root.packElement >= count))
        return std::nullopt;
      result = offset + root.packElement.value_or(0);
    }
    offset += count;
  }
  return offset == parameterTypes.size() ? result : std::nullopt;
}

namespace {
using Fact = MirCarriedLoans;
using Root = MirCarrierRoot;
using Aliases = std::optional<std::vector<Root>>;
// What a formal held on entry. The caller keeps it alive for the whole call,
// so it never expires here. Only the solver sees this ID.
constexpr MirLoanId callerContents = std::numeric_limits<MirLoanId>::max();
// The part of a fact that names this body's own loans. The caller's contents
// alone name none, which must not read as ownerless.
constexpr Root callerReach = mirCallerReach;
// RFC 0003 M6: beside callerReach, says that a virtual call stores there. What
// it keeps is assumed from its inputs' types, not read from a body.
constexpr Root overrideReach{MirPlaceRootKind::This, 2};
// RFC 0003 M6: a callee whose only stores in its caller are those of virtual
// calls modelled input by input, each input one of its formals or its
// receiver, names this target. A caller maps it input by input as well: each
// argument keeps what it holds within its own reach.
constexpr Root inputReach = mirInputReach;
Fact ownLoans(const Fact &fact) {
  if (!fact || fact->empty() || fact->back() != callerContents)
    return fact;
  if (fact->size() == 1)
    return std::nullopt;
  Fact own = fact;
  own->pop_back();
  return own;
}
// The complete objects a polymorphic owner's cleanup may select. A MIR program
// is closed: every object an owner can hold has a concrete class instance in
// it, and that instance is or derives from the owner's pointee view. A class
// with an unresolved base makes the selection unknown for every view.
// A program is partial when checked definitions stand in for application
// bodies: the previous build's, or a verified entry's.
bool omittedEntry(const MirProgram &program) {
  return program.omitsApplicationDefinitions() ||
         std::ranges::any_of(program.functionInstances(), [&](const auto &f) {
           return f.entryKind != ProgramEntryKind::None &&
                  program.checkedPackageDefinition(f.id);
         });
}

struct DynamicCleanupSelections {
  bool partial;
  bool complete = true;
  std::map<HirClassInstanceId, std::vector<HirClassInstanceId>> concrete;
  // Per view, implementations omitted application code may create although
  // this program has no instance of them (persistent class shape, and
  // whether it cannot carry a checked borrow). Only a partial program has
  // them, so a view with any never has a known cleanup selection. Records
  // come only from complete builds, which have none, so the class-inventory
  // requirement of a recorded row never depends on them.
  const HirProgram::HiddenImplementations *hidden;
  [[nodiscard]] const std::map<std::string, bool> *
  hiddenOf(HirClassInstanceId view) const {
    const auto found = hidden->find(view);
    return found == hidden->end() ? nullptr : &found->second;
  }

  explicit DynamicCleanupSelections(const MirProgram &program)
      : partial(omittedEntry(program)),
        hidden(&program.hiddenImplementations()) {
    for (const auto &owner : program.classInstances()) {
      if (owner.abstract)
        continue;
      std::set<HirClassInstanceId> views{owner.id};
      std::vector<HirClassInstanceId> pending{owner.id};
      while (!pending.empty()) {
        const auto *current = program.findClassInstance(pending.back());
        pending.pop_back();
        if (!current) {
          complete = false;
          return;
        }
        for (const auto *bases : {&current->bases, &current->structuralBases})
          for (const auto &base : *bases)
            if (views.insert(base.instance).second)
              pending.push_back(base.instance);
      }
      for (const auto view : views)
        concrete[view].push_back(owner.id);
    }
  }
  // Exact cleanup recipes of every selectable complete object, in the order
  // of concrete[view], or null when the selection is unknown. A passive
  // object has no recipe.
  using Recipes = std::vector<std::optional<MirDropType>>;
  [[nodiscard]] const Recipes *recipes(const MirProgram &program,
                                       HirClassInstanceId view) const {
    // A verified entry may hide a borrow-free implementation whose
    // destructor still has effects. Never infer a private or exhaustive
    // cleanup from just the visible implementations in that case.
    if (partial || !complete || !program.findClassInstance(view))
      return nullptr;
    const auto [cached, fresh] = recipeCache.try_emplace(view);
    if (fresh)
      if (const auto found = concrete.find(view); found != concrete.end())
        for (const auto id : found->second)
          cached->second.push_back(mirUniqueCleanupType(
              program, program.findClassInstance(id)->type));
    return &cached->second;
  }

private:
  mutable std::map<HirClassInstanceId, Recipes> recipeCache;
};
// Destructor bodies a cleanup recipe may run, including those of every
// complete object a polymorphic owner within it may select.
std::vector<HirDestructorInstanceId>
cleanupDestructorReach(const MirProgram &program,
                       const DynamicCleanupSelections &selections,
                       const MirDropType &recipe) {
  std::vector<HirDestructorInstanceId> result;
  std::set<HirClassInstanceId> views;
  const auto visit = [&](const auto &self, const MirDropType &step) -> void {
    if (step.polymorphicCleanup && step.uniquePointeeClass &&
        views.insert(*step.uniquePointeeClass).second)
      if (const auto selected =
              selections.recipes(program, *step.uniquePointeeClass))
        for (const auto &candidate : *selected)
          if (candidate) {
            const auto targets = mirDropDestructorTargets(*candidate);
            result.insert(result.end(), targets.begin(), targets.end());
            self(self, *candidate);
          }
    for (const auto &child : step.aggregate)
      self(self, child);
  };
  const auto direct = mirDropDestructorTargets(recipe);
  result.insert(result.end(), direct.begin(), direct.end());
  visit(visit, recipe);
  std::sort(result.begin(), result.end());
  result.erase(std::unique(result.begin(), result.end()), result.end());
  return result;
}
struct AnalysisContext;
struct SharedCallEffects {
  AnalysisContext *parent;
  std::mutex mutex;
  std::exception_ptr failure;
};

struct AnalysisContext {
  const MirProgram *program = nullptr;
  SharedCallEffects *shared = nullptr;
  std::span<const mir_detail::MirFunctionSummary> predecessors;
  // The same table, read only for settled store targets; worker lanes see it.
  std::span<const mir_detail::MirFunctionSummary> settledSummaries;
  bool observedPendingBody = false;
  // Call-effect solves in progress on this context. Their members hold
  // provisional effects until the outermost one reaches its fixed point.
  std::size_t activeSolves = 0;
  std::unordered_map<const SemanticType *, bool> scalarLayouts;
  // mayStoreBorrow answers, by type and access: each walks the type's whole
  // represented graph, and a body asks about every operand it reads.
  struct StoreBorrowKeyHash {
    std::size_t operator()(const SemanticType &type) const {
      std::size_t hash = static_cast<std::size_t>(type.kind);
      const auto mix = [&](std::size_t value) {
        hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
      };
      mix(type.classId);
      mix(type.enumId);
      mix(type.lambdaId);
      mix(type.arguments.size());
      for (const auto &argument : type.arguments)
        mix((*this)(argument));
      return hash;
    }
    std::size_t
    operator()(const std::tuple<SemanticType, bool, bool> &key) const {
      return (*this)(std::get<0>(key)) * 4 + std::get<1>(key) * 2 +
             std::get<2>(key);
    }
  };
  std::unordered_map<std::tuple<SemanticType, bool, bool>, bool,
                     StoreBorrowKeyHash>
      storeBorrows;
  // holdsNoBorrow answers, by type, its two modes and whether the caller
  // records a class-inventory dependency; each also keeps whether the answer
  // used the inventory. A body asks about the same few types at every
  // operand, and each answer walks the type's represented graph.
  struct NoBorrowKeyHash {
    std::size_t
    operator()(const std::tuple<SemanticType, bool, bool, bool> &key) const {
      return StoreBorrowKeyHash{}(std::get<0>(key)) * 8 + std::get<1>(key) * 4 +
             std::get<2>(key) * 2 + std::get<3>(key);
    }
  };
  struct NoBorrow {
    bool holdsNone = false;
    bool usesClassInventory = false;
  };
  std::unordered_map<std::tuple<SemanticType, bool, bool, bool>, NoBorrow,
                     NoBorrowKeyHash>
      noBorrows;
  // Unique cleanup recipes by type. Every body's flow asks for the recipes
  // of the values it destroys, and each derivation scans the class instances.
  std::unordered_map<SemanticType, std::optional<MirDropType>,
                     StoreBorrowKeyHash>
      cleanupTypes;
  [[nodiscard]] const std::optional<MirDropType> &
  cleanupType(const SemanticType &type) {
    auto found = cleanupTypes.find(type);
    if (found == cleanupTypes.end())
      found = cleanupTypes.emplace(type, mirUniqueCleanupType(*program, type))
                  .first;
    return found->second;
  }
  // Constructor recursion cannot certify itself as having no outward stores.
  std::set<HirConstructorInstanceId> activeConstructors;
  std::set<HirConstructorInstanceId> activeConstructorStores;
  std::set<HirDestructorInstanceId> activeDestructors;
  std::set<HirFunctionInstanceId> activeStores;
  std::set<HirLambdaId> activeLambdaStores;
  std::set<HirLambdaId> activeClosureResults;
  // Each activation is numbered in entry order; each cutoff records the
  // number of the activation it cut.
  std::size_t entries = 0;
  std::map<std::pair<const void *, std::size_t>, std::size_t> activations;
  std::vector<std::size_t> cutoffs;

  // A summary that cuts off an activation entered before it began depends
  // on its enclosing call stack; one that only cuts off its own does not.
  bool enter(std::set<std::size_t> &active, std::size_t id) {
    const std::pair<const void *, std::size_t> key{&active, id};
    if (active.insert(id).second) {
      activations[key] = ++entries;
      return true;
    }
    const auto found = activations.find(key);
    cutoffs.push_back(found == activations.end() ? 0 : found->second);
    return false;
  }
  // Public queries solve the reachable call graph before consuming these
  // summaries. Provisional iteration facts never escape that solver.
  std::map<HirFunctionInstanceId, MirRetainingStoreEffects> callEffects;
  // Constructor and cleanup summaries read the call summaries above. They
  // are reused only while those are unchanged: every call-summary change
  // advances the generation, so provisional fixed-point facts never persist.
  std::size_t generation = 0;
  // The generation at which each call summary last changed, and the call
  // summaries each summary being computed reads. A cached summary stays
  // valid while none of the call summaries it read has changed since.
  std::map<HirFunctionInstanceId, std::size_t> changedAt;
  std::vector<std::set<HirFunctionInstanceId> *> reading;
  template <class Value> struct Cached {
    std::size_t generation = 0;
    std::set<HirFunctionInstanceId> reads;
    Value value{};
  };
  std::map<HirConstructorInstanceId, Cached<MirRetainingStoreEffects>>
      constructorEffects;
  std::map<HirConstructorInstanceId, Cached<bool>> localConstructions;
  std::map<HirDestructorInstanceId, Cached<bool>> privateCleanups;
  // The storage outside a body that it may leave a borrow in, when every
  // store it makes is known.
  using OuterTargets = std::optional<std::vector<Root>>;
  std::map<HirFunctionInstanceId, Cached<OuterTargets>> functionTargets;
  std::map<HirConstructorInstanceId, Cached<OuterTargets>> constructorTargets;
  // Parameters that supply nothing a function stores outside itself.
  std::map<HirFunctionInstanceId, Cached<std::vector<std::size_t>>>
      unkeptParameters;
  std::map<HirDestructorInstanceId, Cached<OuterTargets>> destructorTargets;
  std::map<HirLambdaId, Cached<OuterTargets>> lambdaTargets;
  // What a lambda's results hold: nothing (false), or only what
  // its closure and its arguments hold (true). Nullopt if unknown.
  std::map<HirLambdaId, Cached<std::optional<bool>>> closureResults;
  std::optional<std::unordered_set<SymbolId>> referenceFields;
  // Program storage declared as text, by symbol: global, static field,
  // function-local static and thread-local storage.
  std::optional<std::unordered_set<SymbolId>> textStorage;
  // Polymorphic owner cleanup, keyed by the owner's pointee view.
  std::map<HirClassInstanceId, Cached<bool>> privateDynamicCleanups;
  std::set<HirClassInstanceId> activeDynamicCleanups;
  std::optional<DynamicCleanupSelections> dynamicSelections;
  std::optional<std::set<ClassId>> borrowedImplementations;
  bool abstractViews = false;
  const DynamicCleanupSelections &selections() {
    if (!dynamicSelections)
      dynamicSelections.emplace(*program);
    return *dynamicSelections;
  }

  void changed(HirFunctionInstanceId id) { changedAt[id] = ++generation; }
  void read(HirFunctionInstanceId id) {
    for (auto *reads : reading)
      reads->insert(id);
  }
  [[nodiscard]] bool
  unchangedSince(std::size_t since,
                 const std::set<HirFunctionInstanceId> &reads) const {
    for (const auto id : reads)
      if (const auto found = changedAt.find(id);
          found != changedAt.end() && found->second > since)
        return false;
    return true;
  }
  // A valid cached value; its reads become reads of every enclosing summary.
  template <class Value>
  [[nodiscard]] const Value *
  lookup(const std::map<std::size_t, Cached<Value>> &cache, std::size_t id) {
    const auto found = cache.find(id);
    if (found == cache.end() ||
        !unchangedSince(found->second.generation, found->second.reads))
      return nullptr;
    for (auto *reads : reading)
      reads->insert(found->second.reads.begin(), found->second.reads.end());
    return &found->second.value;
  }
};
// Records the call summaries read while one summary is computed.
// `entered`: the summary's own activation was the last one entered. A
// summary that cuts off only its own activation or later ones holds wherever
// it is asked: without that, a recursive callee would leave every summary
// above it uncached, and each call site would derive the callee again.
struct SummaryReads {
  AnalysisContext &context;
  std::size_t generation;
  std::size_t initialCutoffs;
  std::size_t floor;
  std::set<HirFunctionInstanceId> reads;
  explicit SummaryReads(AnalysisContext &context, bool entered = false)
      : context(context), generation(context.generation),
        initialCutoffs(context.cutoffs.size()),
        floor(entered ? context.entries : context.entries + 1) {
    context.reading.push_back(&reads);
  }
  ~SummaryReads() { context.reading.pop_back(); }
  SummaryReads(const SummaryReads &) = delete;
  SummaryReads &operator=(const SummaryReads &) = delete;
  template <class Value>
  void remember(std::map<std::size_t, AnalysisContext::Cached<Value>> &cache,
                std::size_t id, const Value &value) {
    for (auto cut = context.cutoffs.begin() + initialCutoffs;
         cut != context.cutoffs.end(); ++cut)
      if (*cut < floor)
        return;
    if (context.unchangedSince(generation, reads))
      cache[id] = {generation, reads, value};
  }
};
constexpr std::size_t minCarrierLivenessBlocks = 32;

struct EntrySelection {
  bool all = false;
  MirBlockId block = 0;
};
// A flow that is of use only if every effect in the body is known. It stops at
// the first one that is not.
enum class FlowEffects { Any, Complete };

MirCarrierFlow deriveFlow(const MirBody &body, AnalysisContext &context,
                          bool symbolicSummary = false,
                          EntrySelection entries = {},
                          const std::vector<bool> *closureContents = nullptr,
                          FlowEffects wanted = FlowEffects::Any);
MirRetainingStoreEffects deriveEffects(const MirFunctionInstance &function,
                                       AnalysisContext &context);
void solveCallEffects(const MirBody &body, AnalysisContext &context,
                      const MirFunctionInstance *root);
MirRetainingStoreEffects parentCallEffects(const MirFunctionInstance &function,
                                           SharedCallEffects &shared);
MirRetainingStoreEffects
deriveConstructorEffects(const MirConstructorInstance &constructor,
                         AnalysisContext &context);
using mir_flow::FlatMap;
using mir_flow::join;
using mir_flow::joinChanges;
using mir_flow::SharedIdSet;

struct State {
  FlatMap<Root, Fact> roots;
  FlatMap<MirValueId, Fact> values;
  FlatMap<MirValueId, Aliases> aliases;
  // Expiration belongs to the carried value, not merely to a group ID at a
  // CFG join. Recreating a group cannot repair an older copy of its value.
  FlatMap<Root, Fact> expiredRoots;
  FlatMap<MirValueId, Fact> expiredValues;
  SharedIdSet<MirLoanId> unavailable;
  // Loans that an EndBorrow ended on some path here, as opposed to loans not
  // yet produced: a read after one of these is a read after a borrow ended.
  SharedIdSet<MirLoanId> ended;
  // The fields that store references, when a place may be followed through
  // them. A symbolic summary cannot name what they refer to.
  const std::unordered_set<SymbolId> *referenceFields = nullptr;
  // Program storage whose declared type is text. Absent without a program.
  const std::unordered_set<SymbolId> *textStorage = nullptr;
  // Concrete flow names a lambda capture's storage by its symbol.
  bool captureRoots = false;
  // The program, in concrete flow only.
  const MirProgram *program = nullptr;
  // The program in every flow, symbolic summaries included, for structural
  // type queries such as recognising a guard.
  const MirProgram *types = nullptr;
  // Only while asking what a lambda's results hold: the captures, by index,
  // that hold contents of the closure its caller keeps for the call.
  const std::vector<bool> *closureContents = nullptr;
};
Fact empty() { return std::vector<MirLoanId>{}; }

// An opaque whole-carrier dependency can be matched to a named field only
// when concrete layout proves that field is its sole dependency-bearing
// component, a reference of the given access. Text, unknown layouts,
// alternatives and multiple references do not provide that proof. This query
// never changes the represented owner.
std::optional<std::vector<SymbolId>>
soleReferencePath(const MirProgram &program, const SemanticType &type,
                  AccessMode access = AccessMode::ReadOnly) {
  std::vector<SemanticType> visiting;
  std::vector<SymbolId> path, selected;
  std::size_t count = 0;
  const auto visit = [&](const auto &self,
                         const SemanticType &current) -> bool {
    if (current.kind == SemanticType::Reference) {
      if (current.referenceAccess != access || current.arguments.size() != 1 ||
          path.empty())
        return false;
      selected = path;
      return ++count == 1;
    }
    // Opaque owning storage can retain dependencies behind a pointer even
    // though its ordinary layout has no reference field.
    if (current.kind == SemanticType::RawPointer ||
        current.kind == SemanticType::SharedPointer ||
        current.kind == SemanticType::UniqueOwner)
      return false;
    if (!mirTypeMayHoldDependencies(current, {}))
      return true;
    if (current.kind != SemanticType::Class ||
        std::find(visiting.begin(), visiting.end(), current) != visiting.end())
      return false;
    const auto *record =
        findMirClassByType(program, current, MirClassTypeMatch::Unique);
    if (!record || !record->bases.empty() || !record->structuralBases.empty() ||
        record->unionLayout || record->cOpaqueHandle ||
        record->compilerCapability != CompilerCapabilityTypeKind::None)
      return false;
    visiting.push_back(current);
    for (const auto &field : record->declaredFields) {
      path.push_back(field.symbol);
      if (!field.symbol || !self(self, field.type))
        return false;
      path.pop_back();
    }
    visiting.pop_back();
    return true;
  };
  return visit(visit, type) && count == 1 ? std::optional{selected}
                                          : std::nullopt;
}

template <class Map> bool mergeMap(Map &into, const Map &from) {
  return into.unionWith(
      from,
      [](auto &target, const auto &source) { return join(target, source); },
      [](const auto &target, const auto &source) {
        return joinChanges(target, source);
      });
}
bool join(State &into, const State &from) {
  // Absence on an executable predecessor is unknown, not an empty set.
  // In particular a store on only one branch must not manufacture definite
  // provenance at the join. SSA definitions are overwritten by their own
  // instructions; block arguments have already been bound on the edge.
  const auto mergePaths = [](auto &target, const auto &incoming) {
    return target.joinPaths(
        incoming, [](auto &into, const auto &from) { return join(into, from); },
        [](const auto &into, const auto &from) {
          return joinChanges(into, from);
        });
  };
  const bool roots = mergePaths(into.roots, from.roots);
  const bool values = mergePaths(into.values, from.values);
  const bool expiredRoots = mergePaths(into.expiredRoots, from.expiredRoots);
  const bool expiredValues = mergePaths(into.expiredValues, from.expiredValues);
  const bool unavailable = into.unavailable.unionWith(from.unavailable);
  const bool ended = into.ended.unionWith(from.ended);
  return mergePaths(into.aliases, from.aliases) || values || roots ||
         expiredRoots || expiredValues || unavailable || ended;
}

struct Storage {
  std::vector<Root> roots;
  bool exact = false;
};
std::optional<Storage> storage(const MirBody &body, const State &state,
                               MirPlaceId id, std::size_t depth = 0);
std::optional<Storage> storage(const MirBody &body, const State &state,
                               const MirPlace *place, std::size_t depth);
// Everything that a reference stored in `owner` can refer to.
std::optional<Storage> referents(const MirBody &body, const State &state,
                                 const Storage &owner, std::size_t depth) {
  Storage result;
  for (const auto &root : owner.roots) {
    const auto held = state.roots.find(root);
    if (held == state.roots.end() || !held->second || held->second->empty())
      return std::nullopt;
    for (const auto id : *held->second) {
      const auto *loan = body.findLoan(id);
      if (id == callerContents || (loan && loan->entry)) {
        result.roots.push_back(callerReach);
        continue;
      }
      if (!loan)
        return std::nullopt;
      std::vector<MirPlaceId> sources{loan->source};
      for (const auto &dependency : loan->additionalDependencies)
        sources.push_back(dependency.source);
      for (const auto source : sources) {
        const auto *place = body.findPlace(source);
        if (!place)
          return std::nullopt;
        if (!mirTypeMayHoldDependencies(place->type, place->traits))
          continue;
        const auto candidate = storage(body, state, place, depth + 1);
        if (!candidate)
          return std::nullopt;
        result.roots.insert(result.roots.end(), candidate->roots.begin(),
                            candidate->roots.end());
      }
    }
  }
  if (result.roots.empty())
    return std::nullopt;
  std::sort(result.roots.begin(), result.roots.end());
  result.roots.erase(std::unique(result.roots.begin(), result.roots.end()),
                     result.roots.end());
  return result;
}
std::optional<Storage> storage(const MirBody &body, const State &state,
                               MirPlaceId id, std::size_t depth) {
  return storage(body, state, body.findPlace(id), depth);
}
std::optional<Storage> storage(const MirBody &body, const State &state,
                               const MirPlace *place, std::size_t depth) {
  if (!place || depth > body.loans.size() ||
      (place->capture &&
       !(state.captureRoots && place->root == MirPlaceRootKind::Symbol &&
         place->symbol != 0)))
    return std::nullopt;
  if (state.referenceFields &&
      mirTypeMayHoldDependencies(place->type, place->traits))
    for (std::size_t index = place->projections.size(); index-- > 1;) {
      const auto &field = place->projections[index - 1];
      if (place->projections[index].kind != MirProjectionKind::Dereference ||
          field.kind != MirProjectionKind::Field ||
          !state.referenceFields->contains(field.field))
        continue;
      // Later projections stay inside the referent.
      if (std::any_of(place->projections.begin() + index + 1,
                      place->projections.end(), [](const auto &part) {
                        return part.kind == MirProjectionKind::Dereference ||
                               part.kind == MirProjectionKind::RawDereference ||
                               part.kind == MirProjectionKind::RawIndex;
                      }))
        return std::nullopt;
      MirPlace owner = *place;
      owner.projections.resize(index);
      const auto container = storage(body, state, &owner, depth + 1);
      return container ? referents(body, state, *container, depth + 1)
                       : std::nullopt;
    }
  if (place->root == MirPlaceRootKind::Loan) {
    const auto *loan = body.findLoan(place->loan);
    // A guard's accessor reaches the storage the guard points to, not the
    // guard: what the guard holds a borrow of (L-OWN-02 phase 4).
    if (loan && loan->kind == MirLoanKind::CallResult && state.types &&
        loan->additionalDependencies.empty())
      if (const auto *guard = body.findPlace(loan->source);
          guard && guard->type.kind != SemanticType::Reference &&
          mir_detail::mirGuardType(*state.types, guard->type)) {
        const auto container = storage(body, state, guard, depth + 1);
        if (!container)
          return std::nullopt;
        auto result = referents(body, state, *container, depth + 1);
        if (result)
          result->exact = false;
        return result;
      }
    auto result =
        loan ? storage(body, state, loan->source, depth + 1) : std::nullopt;
    if (!result)
      return std::nullopt;
    for (const auto &dependency : loan->additionalDependencies) {
      const auto other = storage(body, state, dependency.source, depth + 1);
      if (!other)
        return std::nullopt;
      result->roots.insert(result->roots.end(), other->roots.begin(),
                           other->roots.end());
    }
    std::sort(result->roots.begin(), result->roots.end());
    result->roots.erase(std::unique(result->roots.begin(), result->roots.end()),
                        result->roots.end());
    result->exact = false; // Every candidate of an aliased store widens.
    return result;
  }
  if (place->root == MirPlaceRootKind::Binding && !place->projections.empty() &&
      place->projections.front().kind == MirProjectionKind::Dereference) {
    // A reference binding's current value selects the physical source, not
    // its declaration's historical carrier list. Multi-source aliases retain
    // every candidate; later projections cannot make this a strong update.
    const auto held = state.roots.find({place->root, place->binding});
    if (held == state.roots.end() || !held->second || held->second->empty() ||
        std::any_of(place->projections.begin() + 1, place->projections.end(),
                    [](const auto &part) {
                      return part.kind == MirProjectionKind::Dereference ||
                             part.kind == MirProjectionKind::RawDereference ||
                             part.kind == MirProjectionKind::RawIndex;
                    }))
      return std::nullopt;
    Storage result;
    for (const auto id : *held->second) {
      if (id == callerContents) {
        result.roots.push_back(
            mirCallerStorage(body, held->first) ? held->first : callerReach);
        continue;
      }
      const auto *loan = body.findLoan(id);
      if (!loan)
        return std::nullopt;
      std::vector<MirPlaceId> sources{loan->source};
      for (const auto &dependency : loan->additionalDependencies)
        sources.push_back(dependency.source);
      for (const auto source : sources) {
        const auto candidate = storage(body, state, source, depth + 1);
        if (!candidate)
          return std::nullopt;
        result.roots.insert(result.roots.end(), candidate->roots.begin(),
                            candidate->roots.end());
      }
    }
    std::sort(result.roots.begin(), result.roots.end());
    result.roots.erase(std::unique(result.roots.begin(), result.roots.end()),
                       result.roots.end());
    return result;
  }
  // A by-reference capture's referent is storage the closure's caller
  // supplied: the capture's own root names it, as a reference formal's
  // caller storage does. Later projections stay inside the referent.
  if (state.captureRoots && place->capture &&
      place->root == MirPlaceRootKind::Symbol && place->symbol != 0 &&
      !place->projections.empty() &&
      place->projections.front().kind == MirProjectionKind::Dereference &&
      std::none_of(place->projections.begin() + 1, place->projections.end(),
                   [](const auto &part) {
                     return part.kind == MirProjectionKind::Dereference ||
                            part.kind == MirProjectionKind::RawDereference ||
                            part.kind == MirProjectionKind::RawIndex;
                   }))
    return Storage{{{MirPlaceRootKind::Symbol, place->symbol}}, false};
  if (std::any_of(place->projections.begin(), place->projections.end(),
                  [](const auto &part) {
                    return part.kind == MirProjectionKind::Dereference ||
                           part.kind == MirProjectionKind::RawDereference ||
                           part.kind == MirProjectionKind::RawIndex;
                  }))
    return std::nullopt;
  // A capture names the closure's storage, which its caller owns: the
  // captured value, or the referent a by-reference capture reaches.
  if (state.captureRoots && place->capture &&
      place->root == MirPlaceRootKind::Symbol && place->symbol != 0)
    return Storage{{{MirPlaceRootKind::Symbol, place->symbol}},
                   place->projections.empty()};
  // Static storage is one root shared with every other body, never exact:
  // what it holds stays unknown here, and what a store puts there is seen.
  if (!place->capture && place->root == MirPlaceRootKind::Symbol &&
      place->symbol != 0 && !place->foreignStorage)
    return Storage{{{MirPlaceRootKind::Symbol, place->symbol}}, false};
  if (place->root == MirPlaceRootKind::Binding) {
    Root root{place->root, place->binding};
    if (!place->projections.empty() &&
        place->projections.front().kind == MirProjectionKind::PackElement) {
      if (!mirConcretePackElementType(body, *place))
        return std::nullopt;
      root.packElement = *place->projections.front().constantIndex;
    }
    return Storage{{root},
                   place->projections.empty() ||
                       (root.packElement && place->projections.size() == 1)};
  }
  if (place->root == MirPlaceRootKind::Temporary)
    return Storage{{{place->root, place->temporary}},
                   place->projections.empty()};
  if (place->root == MirPlaceRootKind::This)
    return Storage{{{place->root, 0}}, false};
  // A payload borrowed in place lives inside the enum it came from.
  if (place->root == MirPlaceRootKind::Value)
    if (const auto *extract = mir_detail::definitionFor(body, place->value);
        extract && !extract->tombstone &&
        extract->kind == MirInstructionKind::Compute &&
        extract->operation == MirOperation::PayloadExtract &&
        // Only a borrow of the payload in place names the enum's storage.
        extract->payloadExtractionKind == PayloadExtractionKind::BorrowValue &&
        extract->operands.size() == 1 && extract->operands.front().place)
      if (auto enclosing = storage(
              body, state, body.findPlace(extract->operands.front().place),
              depth + 1)) {
        enclosing->exact = false;
        return enclosing;
      }
  return std::nullopt;
}
// Whether storage of `root` may hold a borrow. With `ownerlessText`, text
// counts as holding none: a caller states that only ownerless text reaches it.
bool mayStoreBorrow(const MirProgram &program, const SemanticType &root,
                    bool writable, bool exactRoot = false,
                    bool ownerlessText = false);
// Whether no object of this type can hold a checked borrow: everything it is
// made of is represented, and none of it is a reference, text or a capture.
bool holdsNoBorrow(AnalysisContext &context, const SemanticType &root,
                   bool ownedPolymorphic = false, bool exactRoot = false,
                   bool *usesClassInventory = nullptr);
// A primitive scalar or a payload-free enum: copying one copies an integer,
// which carries no borrow of what it was read through. The type-only
// mirTypeMayHoldDependencies cannot tell a payload-free enum from one whose
// payload may hold a borrow; the program can. Unlike holdsNoBorrow, this
// admits no class: a class operand may be a borrowed receiver whose results
// depend on the object itself.
bool isPassiveScalarValue(const MirProgram &program, const SemanticType &type) {
  return isPassiveScalarValueType(type) ||
         (type.kind == SemanticType::Enum &&
          program.findIntegralEnum(type) != nullptr);
}
Fact placeFact(const MirBody &body, const State &state, MirPlaceId id,
               bool expired = false) {
  const auto &roots = expired ? state.expiredRoots : state.roots;
  const auto &values = expired ? state.expiredValues : state.values;
  const auto *place = body.findPlace(id);
  if (!place)
    return std::nullopt;
  // Text-only static storage holds ownerless text until stored views stop
  // reading as ownerless (L-OWN-02 phase 4, slice 3): its root only records
  // stores, and a read follows the static text rule below.
  const bool staticText = place->root == MirPlaceRootKind::Symbol &&
                          !place->capture && !place->foreignStorage &&
                          mirTextOnlyType(place->type);
  if (const auto key =
          staticText ? std::optional<Storage>{} : storage(body, state, id)) {
    Fact held = empty();
    bool known = true;
    for (const auto &root : key->roots) {
      const auto found = roots.find(root);
      if (found == roots.end()) {
        known = false;
        break;
      }
      join(held, found->second);
    }
    if (known)
      return held;
    if (key->roots.size() > 1)
      return std::nullopt;
  }
  if (place->root == MirPlaceRootKind::Value) {
    const auto found = values.find(place->value);
    if (found != values.end())
      return found->second;
  }
  // RFC 0003 M6: a view a temporary's accessor returned reaches storage that
  // temporary owns. What is stored there is what the temporary holds where no
  // stored reference path reaches: its whole-value group.
  if (place->root == MirPlaceRootKind::Loan)
    if (const auto *loan = body.findLoan(place->loan);
        loan && loan->kind == MirLoanKind::CallResult)
      if (const auto *shell = body.findPlace(loan->source);
          shell && shell->root == MirPlaceRootKind::Value &&
          findMirOpaqueTemporaryLoan(body, *shell) != nullptr)
        if (const auto found = values.find(shell->value); found != values.end())
          return found->second;
  // Storage reached through a guard's accessor result holds no loan when
  // only text could carry one there. A guard is built over storage whose
  // contents are live, holds it exclusively, and carries what is stored
  // through it until its cleanup, which rejects any stored text that has
  // become unavailable (GTI-S2045). A mutex's guard is excluded: a mutex's
  // contents are moved in at construction, where their text is not yet
  // checked (#956).
  if (state.program && place->root == MirPlaceRootKind::Loan &&
      place->type.kind != SemanticType::Unknown &&
      !mayStoreBorrow(*state.program, place->type, true, false, true))
    if (const auto *loan = body.findLoan(place->loan);
        loan && loan->kind == MirLoanKind::CallResult &&
        loan->additionalDependencies.empty())
      if (const auto *guard = body.findPlace(loan->source);
          guard && mir_detail::mirGuardType(*state.program, guard->type)) {
        const SemanticType &held =
            guard->type.kind == SemanticType::Reference &&
                    guard->type.arguments.size() == 1
                ? guard->type.arguments.front()
                : guard->type;
        const auto *record =
            findMirClassByType(*state.program, held, MirClassTypeMatch::First);
        if (record && !record->mutexGuardBorrowCarrier)
          return empty();
      }
  // Global, static and thread-local text holds only ownerless text:
  // semantics admits only ownerless initializers and stores into it, wherever
  // they are (a callee, a reference to it, another thread), and every MIR
  // write to it is a checked text write, as the text contracts rely on. It
  // therefore carries no loan of any body. The storage itself must be
  // declared as text: a symbol-rooted place typed as a borrowing carrier can
  // name storage of another type. Fields of global records and reads through
  // a reference to the global are not covered by this rule.
  if (place->root == MirPlaceRootKind::Symbol && !place->capture &&
      !place->foreignStorage && place->projections.empty() &&
      state.textStorage && state.textStorage->contains(place->symbol) &&
      (place->type.kind == SemanticType::StringView ||
       place->type.kind == SemanticType::CString))
    return empty();
  // The referent of a closure captured by reference: what that closure held.
  if (place->capture && state.closureContents &&
      place->capture <= state.closureContents->size() &&
      (*state.closureContents)[place->capture - 1] &&
      place->projections.size() == 1 &&
      place->projections.front().kind == MirProjectionKind::Dereference &&
      place->type.kind == SemanticType::Lambda)
    return expired ? empty() : Fact{std::vector<MirLoanId>{callerContents}};
  if (std::any_of(place->projections.begin(), place->projections.end(),
                  [](const auto &part) {
                    return part.kind == MirProjectionKind::Dereference ||
                           part.kind == MirProjectionKind::RawDereference ||
                           part.kind == MirProjectionKind::RawIndex;
                  }))
    return std::nullopt;
  // A by-value capture that the body never writes holds part of what the
  // closure held when it was called, which the caller keeps for the call.
  if (place->capture && state.closureContents &&
      place->capture <= state.closureContents->size() &&
      (*state.closureContents)[place->capture - 1] &&
      (!place->traits.containsBorrowedState ||
       (place->projections.empty() &&
        place->type.kind == SemanticType::Lambda)))
    return expired ? empty() : Fact{std::vector<MirLoanId>{callerContents}};
  // So does what a call returns by reference into such a capture.
  if (state.closureContents && place->root == MirPlaceRootKind::Loan &&
      !place->traits.containsBorrowedState)
    if (const auto *loan = body.findLoan(place->loan);
        loan && loan->kind == MirLoanKind::CallResult &&
        loan->additionalDependencies.empty())
      if (const auto *source = body.findPlace(loan->source);
          source && source->capture &&
          source->root == MirPlaceRootKind::Symbol &&
          source->capture <= state.closureContents->size() &&
          (*state.closureContents)[source->capture - 1])
        return expired ? empty() : Fact{std::vector<MirLoanId>{callerContents}};
  return mirTypeMayHoldDependencies(place->type, place->traits) ? Fact{}
                                                                : empty();
}
// A checked scalar reference-field access uses the carrier's current
// external owners. This is access provenance, never a physical storage target
// or a claim about borrowed contents inside the referent.
Fact scalarReferenceFieldOwners(const MirBody &body, const State &state,
                                MirPlaceId id, bool expired) {
  const auto *place = body.findPlace(id);
  if (!place || place->foreignStorage || place->capture ||
      (place->root != MirPlaceRootKind::Binding &&
       place->root != MirPlaceRootKind::This) ||
      mirTypeMayHoldDependencies(place->type, place->traits) ||
      place->projections.size() < 2 ||
      place->projections.back().kind != MirProjectionKind::Dereference ||
      !std::all_of(place->projections.begin(), place->projections.end() - 1,
                   [](const auto &part) {
                     return part.kind == MirProjectionKind::Field;
                   }))
    return std::nullopt;
  const auto &roots = expired ? state.expiredRoots : state.roots;
  const auto held =
      roots.find({place->root,
                  place->root == MirPlaceRootKind::This ? 0 : place->binding});
  return held == roots.end() ? Fact{} : held->second;
}
// A reference field of a local carrier reaches what the carrier holds, and what
// the storage those loans borrow holds in turn.
Fact referenceFieldContents(const MirBody &body, const State &state,
                            MirPlaceId id, bool expired,
                            std::map<Root, Fact> *passed = nullptr) {
  const auto *place = body.findPlace(id);
  const auto reference = [](const MirPlace *candidate) {
    return candidate && !candidate->foreignStorage &&
           candidate->root == MirPlaceRootKind::Binding &&
           std::any_of(candidate->projections.begin(),
                       candidate->projections.end(),
                       [](const auto &part) {
                         return part.kind == MirProjectionKind::Dereference;
                       }) &&
           std::all_of(candidate->projections.begin(),
                       candidate->projections.end(), [](const auto &part) {
                         return part.kind == MirProjectionKind::Field ||
                                part.kind == MirProjectionKind::Dereference;
                       });
  };
  if (!reference(place))
    return std::nullopt;
  std::vector<Root> pending{{place->root, place->binding}};
  std::set<Root> reached;
  Fact contents = empty();
  while (!pending.empty()) {
    const auto root = pending.back();
    pending.pop_back();
    if (!reached.insert(root).second)
      continue;
    const auto &observed = expired ? state.expiredRoots : state.roots;
    const auto held = state.roots.find(root);
    const auto known = observed.find(root);
    if (held == state.roots.end() || !held->second || known == observed.end() ||
        !known->second)
      return std::nullopt;
    join(contents, known->second);
    if (passed)
      passed->insert_or_assign(root, held->second);
    for (const auto loan : *held->second) {
      const auto *record = body.findLoan(loan);
      if (!record || record->entry)
        return std::nullopt;
      const auto reach = [&](MirPlaceId source) {
        if (const auto *through = body.findPlace(source); reference(through)) {
          pending.push_back({through->root, through->binding});
          return true;
        }
        const auto owner = storage(body, state, source);
        if (!owner)
          return false;
        pending.insert(pending.end(), owner->roots.begin(), owner->roots.end());
        return true;
      };
      if (!reach(record->source))
        return std::nullopt;
      for (const auto &dependency : record->additionalDependencies)
        if (!reach(dependency.source))
          return std::nullopt;
    }
  }
  return contents;
}
Fact operandFact(const MirBody &body, const State &state,
                 const MirOperand &operand, bool expired = false) {
  const auto &roots = expired ? state.expiredRoots : state.roots;
  const auto &values = expired ? state.expiredValues : state.values;
  if (operand.kind == MirOperandKind::Constant)
    return empty();
  if (operand.kind == MirOperandKind::Loan)
    return body.findLoan(operand.loan)
               ? (expired && !state.unavailable.contains(operand.loan)
                      ? empty()
                      : Fact{std::vector<MirLoanId>{operand.loan}})
               : Fact{};
  if (operand.kind == MirOperandKind::Value) {
    const auto found = values.find(operand.value);
    Fact held = found != values.end() ? found->second : Fact{};
    // A staged borrow keeps an address, not a snapshot of the referent's
    // contents. Later stores through that address can add dependencies before
    // another call reads it. Preserve the physical capability as well.
    const auto aliases = state.aliases.find(operand.value);
    if (aliases != state.aliases.end() && aliases->second)
      for (const auto root : *aliases->second) {
        const auto current = roots.find(root);
        join(held, current == roots.end() ? Fact{} : current->second);
      }
    return held;
  }
  Fact held = placeFact(body, state, operand.place, expired);
  // A staged reference to a scalar field preserves its access dependency
  // across argument evaluation and the call. It does not need the scalar's
  // nonexistent borrowed-value contents to model that reference.
  if (operand.kind == MirOperandKind::BorrowRead ||
      operand.kind == MirOperandKind::BorrowWrite)
    if (const auto owners =
            scalarReferenceFieldOwners(body, state, operand.place, expired)) {
      if (held)
        join(held, owners);
      else
        held = owners;
    }
  // Access through a reference field also uses what lets the carrier reach
  // the referent, beside anything the referent itself holds.
  if (operand.kind == MirOperandKind::BorrowRead ||
      operand.kind == MirOperandKind::BorrowWrite)
    if (const auto reach =
            referenceFieldContents(body, state, operand.place, expired)) {
      if (held)
        join(held, reach);
      else
        held = reach;
    }
  // Copying a whole borrowed value from a shared reference formal retains
  // its contents. Physical access is observed independently by operandRead.
  // Inline text also supports the existing array-element projection rule.
  const auto *copiedPlace = body.findPlace(operand.place);
  const bool wholeBorrowedCopy =
      operand.kind == MirOperandKind::Copy && copiedPlace &&
      copiedPlace->traits.copyable &&
      copiedPlace->traits.containsBorrowedState &&
      copiedPlace->root == MirPlaceRootKind::Binding &&
      copiedPlace->projections.size() == 1 &&
      copiedPlace->projections.front().kind == MirProjectionKind::Dereference;
  const SemanticType *leaf = &operand.type;
  while (leaf->kind == SemanticType::Array && leaf->arguments.size() == 1)
    leaf = &leaf->arguments.front();
  if (held &&
      (operand.kind == MirOperandKind::Copy ||
       operand.kind == MirOperandKind::Move) &&
      (wholeBorrowedCopy || leaf->kind == SemanticType::StringView ||
       leaf->kind == SemanticType::CString)) {
    const auto external = [&](MirLoanId id) {
      const auto *shell = body.findLoan(id);
      const auto *source = shell ? body.findPlace(shell->source) : nullptr;
      if (!shell || !shell->entry || shell->kind != MirLoanKind::Parameter ||
          !shell->storedDependency || !source ||
          source->type.kind != SemanticType::Reference ||
          source->type.arguments.size() != 1)
        return id;
      const SemanticType *referent = &source->type.arguments.front();
      if (wholeBorrowedCopy && source->binding == copiedPlace->binding &&
          source->type.referenceAccess == AccessMode::ReadOnly &&
          *referent == operand.type)
        return shell->storedDependency;
      if (leaf->kind != SemanticType::StringView &&
          leaf->kind != SemanticType::CString)
        return id;
      while (referent->kind == SemanticType::Array &&
             referent->arguments.size() == 1)
        referent = &referent->arguments.front();
      return referent->kind == leaf->kind ? shell->storedDependency : id;
    };
    for (auto &id : *held)
      id = external(id);
    // External data can expire while the physical reference is still live.
    // Its abstract dependency has no binding carrier to populate expiredRoots.
    if (expired)
      if (const auto current = placeFact(body, state, operand.place))
        for (const auto id : *current) {
          const auto dependency = external(id);
          // Only the abstract reference-to-contents mapping needs this extra
          // check. Ordinary copies already carry path-sensitive expiration
          // in expiredRoots; a loan absent on a literal alternative does not
          // expire the value on the branch where that loan was produced.
          if (dependency != id && state.unavailable.contains(dependency))
            held->push_back(dependency);
        }
    std::sort(held->begin(), held->end());
    held->erase(std::unique(held->begin(), held->end()), held->end());
  }
  // A direct Copy/Move can initialize storage without an intermediate Load.
  // Its independent scalar value carries no loan, just like a scalar SSA
  // result. The physical access itself is accounted for by operandRead.
  if (operand.type.kind != SemanticType::Unknown &&
      (!mirTypeMayHoldDependencies(operand.type, {}) ||
       (state.types && isPassiveScalarValue(*state.types, operand.type))))
    return empty();
  return held;
}
Fact operandRead(const MirBody &body, const State &state,
                 const MirOperand &operand, bool expired = false) {
  const auto &roots = expired ? state.expiredRoots : state.roots;
  Fact read = operandFact(body, state, operand, expired);
  // Loading an independent scalar still reads the storage that supplies it.
  // In particular a reference field may be lowered as a typed scalar Copy
  // from a carrier projection rather than as a Loan-rooted place. Erasing
  // dependencies from the produced value must not erase this access use.
  if (operand.place && (operand.kind == MirOperandKind::Copy ||
                        operand.kind == MirOperandKind::Move)) {
    auto accessed = placeFact(body, state, operand.place, expired);
    if (!accessed)
      accessed =
          scalarReferenceFieldOwners(body, state, operand.place, expired);
    join(read, accessed);
  }
  // Accessing a referent uses its physical loan even when its value is an
  // independent scalar. Apply the same rule to arguments and receivers.
  if (const auto *place = body.findPlace(operand.place);
      place && place->root == MirPlaceRootKind::Loan)
    join(read, expired && !state.unavailable.contains(place->loan)
                   ? empty()
                   : Fact{std::vector<MirLoanId>{place->loan}});
  else if (place && place->root == MirPlaceRootKind::Binding &&
           !place->projections.empty() &&
           place->projections.front().kind == MirProjectionKind::Dereference) {
    const auto held = roots.find({place->root, place->binding});
    join(read, held == roots.end() ? Fact{} : held->second);
  }
  return read;
}
std::optional<Storage> operandStorage(const MirBody &body, const State &state,
                                      const MirOperand &operand) {
  if (operand.place)
    return storage(body, state, operand.place);
  if (operand.kind == MirOperandKind::Value) {
    const auto found = state.aliases.find(operand.value);
    return found != state.aliases.end() && found->second
               ? std::optional<Storage>{{*found->second, false}}
               : std::nullopt;
  }
  if (operand.kind != MirOperandKind::Loan)
    return std::nullopt;
  const auto *loan = body.findLoan(operand.loan);
  if (!loan)
    return std::nullopt;
  auto result = storage(body, state, loan->source);
  if (!result)
    return std::nullopt;
  for (const auto &dependency : loan->additionalDependencies) {
    const auto candidate = storage(body, state, dependency.source);
    if (!candidate)
      return std::nullopt;
    result->roots.insert(result->roots.end(), candidate->roots.begin(),
                         candidate->roots.end());
  }
  std::sort(result->roots.begin(), result->roots.end());
  result->roots.erase(std::unique(result->roots.begin(), result->roots.end()),
                      result->roots.end());
  result->exact = false;
  return result;
}
template <class Key>
void record(std::map<Key, Fact> &facts, Key id, const Fact &value) {
  const auto [found, inserted] = facts.emplace(id, value);
  if (!inserted)
    join(found->second, value);
}
bool passiveObject(const MirProgram &program, const SemanticType &type);
bool privateCleanupEffects(const MirDropType &recipe, AnalysisContext &context);
// A polymorphic owner runs the cleanup of whichever complete object it holds.
// Its effects are private when every selectable complete object's are. A
// cycle through the same view has no finite proof here and stays conservative.
bool privateDynamicCleanup(HirClassInstanceId view, AnalysisContext &context) {
  if (const bool *cached = context.lookup(context.privateDynamicCleanups, view))
    return *cached;
  if (!context.enter(context.activeDynamicCleanups, view))
    return false;
  SummaryReads reads(context, true);
  const auto *selected = context.selections().recipes(*context.program, view);
  bool admitted = selected != nullptr;
  if (selected) {
    const auto &candidates = context.selections().concrete;
    const auto found = candidates.find(view);
    for (std::size_t index = 0; admitted && index < selected->size(); ++index) {
      const auto &recipe = (*selected)[index];
      admitted =
          recipe ? privateCleanupEffects(*recipe, context)
                 : passiveObject(
                       *context.program,
                       context.program->findClassInstance(found->second[index])
                           ->type);
    }
  }
  context.activeDynamicCleanups.erase(view);
  reads.remember(context.privateDynamicCleanups, view, admitted);
  return admitted;
}
// Whether a destructor writes only the object and its own storage.
bool privateDestructor(HirDestructorInstanceId target,
                       AnalysisContext &context) {
  if (context.program->packageDestructor(target))
    return true; // The producer exports no other destructor.
  if (const bool *cached = context.lookup(context.privateCleanups, target))
    return *cached;
  const auto *destructor = context.program->findDestructorInstance(target);
  if (!destructor || destructor->definitionKind != MirDefinitionKind::Source ||
      destructor->body.kind != MirBodyKind::Destructor ||
      !context.enter(context.activeDestructors, target))
    return false;
  SummaryReads reads(context, true);
  const auto cleanup = deriveFlow(destructor->body, context, false, {}, nullptr,
                                  FlowEffects::Complete);
  context.activeDestructors.erase(target);
  const auto remember = [&](bool admitted) {
    reads.remember(context.privateCleanups, target, admitted);
    return admitted;
  };
  if (!cleanup.effectsComplete)
    return remember(false);
  for (const auto &[site, targets] : cleanup.storeTargets) {
    for (const auto &destination : targets) {
      if (destination.kind == MirPlaceRootKind::This &&
          destination != callerReach)
        continue;
      // RFC 0003 M6: a global written with no loan, such as a counter a
      // destructor bumps, retains nothing.
      if (destination.kind == MirPlaceRootKind::Symbol) {
        const auto inputs = cleanup.storeInputsByTarget.find(site);
        const auto held = inputs != cleanup.storeInputsByTarget.end()
                              ? inputs->second.find(destination)
                              : decltype(inputs->second.end()){};
        if (inputs != cleanup.storeInputsByTarget.end() &&
            held != inputs->second.end() && held->second &&
            held->second->empty())
          continue;
        return remember(false);
      }
      if (destination.kind != MirPlaceRootKind::Binding ||
          std::any_of(destructor->body.places.begin(),
                      destructor->body.places.end(), [&](const auto &place) {
                        return place.root == MirPlaceRootKind::Binding &&
                               place.binding == destination.identity &&
                               place.initiallyAvailable;
                      }))
        return remember(false);
    }
  }
  return remember(true);
}
// Whether a constructor writes only the new object and its own storage.
bool localConstructor(const MirConstructorInstance &constructor,
                      AnalysisContext &context) {
  if (context.program->packageConstructor(constructor.id))
    return true; // The producer exports no other constructor.
  if (const bool *cached =
          context.lookup(context.localConstructions, constructor.id))
    return *cached;
  if (constructor.definitionKind != MirDefinitionKind::Source ||
      constructor.body.kind != MirBodyKind::Constructor ||
      !context.enter(context.activeConstructors, constructor.id))
    return false;
  SummaryReads reads(context, true);
  const auto construction = deriveFlow(constructor.body, context, false, {},
                                       nullptr, FlowEffects::Complete);
  context.activeConstructors.erase(constructor.id);
  const auto remember = [&](bool admitted) {
    reads.remember(context.localConstructions, constructor.id, admitted);
    return admitted;
  };
  if (!construction.effectsComplete)
    return remember(false);
  for (const auto &[site, targets] : construction.storeTargets) {
    (void)site;
    for (const auto &target : targets) {
      if (target.kind == MirPlaceRootKind::This && target != callerReach)
        continue;
      if (target.kind != MirPlaceRootKind::Binding ||
          std::find(constructor.parameterBindings.begin(),
                    constructor.parameterBindings.end(),
                    target.identity) != constructor.parameterBindings.end())
        return remember(false);
    }
  }
  return remember(true);
}
bool privateCleanupEffects(const MirDropType &recipe,
                           AnalysisContext &context) {
  const auto *program = context.program;
  if (!program)
    return false;
  const auto dynamicPrivate = [&](const auto &self,
                                  const MirDropType &step) -> bool {
    if (step.polymorphicCleanup &&
        (!step.uniquePointeeClass ||
         !privateDynamicCleanup(*step.uniquePointeeClass, context)))
      return false;
    return std::all_of(
        step.aggregate.begin(), step.aggregate.end(),
        [&](const MirDropType &child) { return self(self, child); });
  };
  if (!dynamicPrivate(dynamicPrivate, recipe))
    return false;
  for (const auto target : mirDropDestructorTargets(recipe)) {
    if (!privateDestructor(target, context))
      return false;
  }
  return true;
}

// A missing active-cleanup recipe is not alone evidence of trivial cleanup.
// Resolve aggregate metadata and recurse through arrays before granting it.
bool passiveObject(const MirProgram &program, const SemanticType &type) {
  if (type.kind == SemanticType::Array)
    return type.arguments.size() == 1 && type.arrayLength != 0 &&
           !type.arrayLengthParameterId &&
           passiveObject(program, type.arguments.front());
  if (type.kind == SemanticType::Class) {
    const auto owner = program.findClassByType(type);
    return owner != program.classInstances().end() &&
           owner->compilerCapability == CompilerCapabilityTypeKind::None &&
           !owner->requiresActiveCleanup && !owner->destructor &&
           owner->destructorStatus == SpecialMemberStatus::Generated;
  }
  if (type.kind == SemanticType::Enum || type.kind == SemanticType::Lambda ||
      type.kind == SemanticType::Unknown ||
      type.kind == SemanticType::TypeParameter ||
      type.kind == SemanticType::TypePack)
    return false;
  return semanticTraits(type).drop == DropKind::Trivial;
}

} // namespace

bool mirStaticTextStorage(const MirProgram &program, std::size_t symbol) {
  if (symbol == 0)
    return false;
  for (const auto &record : program.classInstances())
    for (const auto &field : record.declaredFields)
      if (field.symbol == symbol)
        return field.staticText;
  for (const auto &enumeration : program.payloadEnums())
    for (const auto &variant : enumeration.variants)
      for (std::size_t index = 0; index < variant.payloadSymbols.size();
           ++index)
        if (variant.payloadSymbols[index] == symbol)
          return variant.staticTextPayload(index);
  return false;
}

namespace {

// Whether no object of this type can hold a checked borrow: everything it is
// made of is represented, and none of it is a reference, text or a capture.
// An object held by value (`exactRoot`, and the fields, elements and bases of
// such an object) is exactly its class, so a polymorphic class is judged by
// its own members there; behind a reference or pointer, a derived object may
// add members.
static bool computeHoldsNoBorrow(AnalysisContext &context,
                                 const SemanticType &root,
                                 bool ownedPolymorphic, bool exactRoot,
                                 bool *usesClassInventory) {
  const auto &program = *context.program;
  std::vector<const SemanticType *> pending{&root};
  std::set<const SemanticType *> visited;
  std::set<const SemanticType *> inexact;
  std::set<const SemanticType *> ownedViews;
  if (ownedPolymorphic)
    ownedViews.insert(&root);
  if (!exactRoot)
    inexact.insert(&root);
  while (!pending.empty()) {
    const auto *type = pending.back();
    pending.pop_back();
    if (isPassiveScalarValueType(*type) || !visited.insert(type).second)
      continue;
    switch (type->kind) {
    // A function item, native function or signature names code, and a null
    // pointer or void argument names nothing; none carries state.
    case SemanticType::Void:
    case SemanticType::Function:
    case SemanticType::FunctionItem:
    case SemanticType::FunctionSignature:
    case SemanticType::NativeFunction:
    case SemanticType::NullPtr:
      continue;
    case SemanticType::Array:
    case SemanticType::RawPointer:
    case SemanticType::UniqueOwner:
      if (type->arguments.size() != 1)
        return false;
      // An opaque C handle is address-only in safe GTI. Its unrepresented
      // pointee is never read through this pointer without an unsafe call.
      if (type->kind == SemanticType::RawPointer &&
          type->arguments.front().kind == SemanticType::Class) {
        const auto *pointee = findMirClassByType(
            program, type->arguments.front(), MirClassTypeMatch::First);
        if (pointee && pointee->cOpaqueHandle)
          continue;
      }
      // A unique allocation cannot keep checked borrowed state (GTI-S2018),
      // so a derived object behind an owner of a polymorphic class adds no
      // borrow to what that class's own members hold, as a Rust
      // Box<dyn Trait> is 'static.
      if (type->kind == SemanticType::UniqueOwner && !ownedPolymorphic &&
          type->arguments.front().kind == SemanticType::Class) {
        if (!holdsNoBorrow(context, type->arguments.front(), true))
          return false;
        continue;
      }
      // A nested unique owner has the same allocation guarantee. Mark
      // just its pointee, not every generic class in the containing object.
      // Stay in this traversal so recursive ownership graphs terminate.
      if (type->kind == SemanticType::UniqueOwner)
        ownedViews.insert(&type->arguments.front());
      // Untyped memory is its owner's: a class names what it keeps there
      // among its generic arguments.
      if (type->arguments.front().kind != SemanticType::Void) {
        pending.push_back(&type->arguments.front());
        if (type->kind != SemanticType::Array || inexact.contains(type))
          inexact.insert(&type->arguments.front());
      } else if (type == &root)
        return false;
      continue;
    // A closure holds what it captures by value; a borrowing capture is a
    // borrow, as a Rust closure's environment is.
    case SemanticType::Lambda: {
      const auto *closure = program.findLambdaForType(*type);
      if (!closure || closure->lifecycleBoundBorrowCarrier ||
          closure->captureModes.size() != closure->captureTypes.size())
        return false;
      for (std::size_t index = 0; index < closure->captureTypes.size();
           ++index) {
        if (isBorrowingCapture(closure->captureModes[index]))
          return false;
        pending.push_back(&closure->captureTypes[index]);
      }
      continue;
    }
    case SemanticType::Enum: {
      if (program.findIntegralEnum(*type))
        continue;
      const auto *record = program.findPayloadEnum(*type);
      if (!record)
        return false;
      for (const auto &variant : record->variants)
        for (std::size_t index = 0; index < variant.payloadTypes.size();
             ++index)
          if (!variant.staticTextPayload(index))
            pending.push_back(&variant.payloadTypes[index]);
      continue;
    }
    case SemanticType::Class: {
      const auto *record =
          findMirClassByType(program, *type, MirClassTypeMatch::First);
      if (!record || record->cOpaqueHandle || record->unionLayout ||
          record->lifecycleBoundBorrowCarrier ||
          record->mutexGuardBorrowCarrier)
        return false;
      // The trusted slot's construct verifier admits only completed payloads
      // with no stored borrow. Do not treat its interface's invocation
      // arguments as stored state or enumerate dynamic cleanup selections.
      if (record->compilerCapability ==
          CompilerCapabilityTypeKind::PolymorphicStorage)
        continue;
      // An indirect polymorphic value can denote any implementation.
      // Visit every concrete alternative once.
      if ((record->polymorphic || record->abstract) && !ownedPolymorphic &&
          inexact.contains(type)) {
        const auto &choices = context.selections();
        const auto found = choices.concrete.find(record->id);
        if (!choices.complete)
          return false;
        // A client can add a borrowing implementation even when this
        // program has some borrow-free implementations already.
        if (usesClassInventory && record->abstract)
          *usesClassInventory = true;
        // Omitted application code may create an implementation this
        // program lacks. Its recorded fact holds only with the inventory.
        if (const auto *hidden = choices.hiddenOf(record->id)) {
          if (!usesClassInventory ||
              std::ranges::any_of(*hidden, [](const auto &implementation) {
                return !implementation.second;
              }))
            return false;
          *usesClassInventory = true;
        }
        if (found == choices.concrete.end()) {
          // Only a query recording that dependency can use the empty
          // selection. Still inspect the view's fields, bases and arguments.
          if (!usesClassInventory || !record->abstract)
            return false;
        } else {
          for (const auto id : found->second)
            pending.push_back(&program.findClassInstance(id)->type);
        }
      }
      switch (record->compilerCapability) {
      // Scheduler wakers are trivial runtime handles. Task frame
      // dependencies belong to the task and group, not the waker.
      case CompilerCapabilityTypeKind::AsyncWaker:
      case CompilerCapabilityTypeKind::None:
      case CompilerCapabilityTypeKind::UniqueOwner:
      case CompilerCapabilityTypeKind::OptionalStorage:
      case CompilerCapabilityTypeKind::AtomicStorage:
      case CompilerCapabilityTypeKind::UninitializedStorage:
      case CompilerCapabilityTypeKind::NativeCScalar:
      // A shared owner holds what its pointee type can hold, as Rust's
      // Rc<T> is bounded by T's lifetimes: its arguments name the pointee.
      case CompilerCapabilityTypeKind::SharedOwner:
      // A function pointer names code and carries no state.
      case CompilerCapabilityTypeKind::FunctionPointer:
      // A mutex holds what its element type can hold, as Rust's Mutex<T>
      // is bounded by T's lifetimes: its argument names the element.
      case CompilerCapabilityTypeKind::MutexStorage:
      // A managed thread's worker owns its task, whose captures are
      // transfer-safe owned values, so its handle keeps no borrow; a result
      // handle keeps only its result, named by its argument. Borrowing tasks
      // run under parallel_invoke, which joins them before it returns and
      // yields no handle.
      case CompilerCapabilityTypeKind::ThreadHandle:
        break;
      default:
        return false;
      }
      // A generic argument the class holds only behind its own unique owner
      // field is judged there, where an owned polymorphic class holds what
      // its own members hold; any other argument may name what the class
      // keeps in storage its field types do not show.
      for (const auto &field : record->declaredFields)
        if (!field.staticText)
          pending.push_back(&field.type);
      for (const auto &argument : type->arguments)
        if (!((record->polymorphic || record->abstract) &&
              ownedViews.contains(type)) &&
            (argument.kind != SemanticType::Class ||
             std::none_of(
                 record->declaredFields.begin(), record->declaredFields.end(),
                 [&](const auto &field) {
                   if (field.type.kind == SemanticType::UniqueOwner &&
                       field.type.arguments.size() == 1 &&
                       field.type.arguments.front() == argument)
                     return true;
                   const auto *storage =
                       field.type.kind == SemanticType::Class
                           ? findMirClassByType(program, field.type,
                                                MirClassTypeMatch::First)
                           : nullptr;
                   return storage &&
                          storage->compilerCapability ==
                              CompilerCapabilityTypeKind::PolymorphicStorage &&
                          field.type.arguments.size() == 1 &&
                          field.type.arguments.front() == argument;
                 }))) {
          pending.push_back(&argument);
          inexact.insert(&argument);
        }
      for (const auto *bases : {&record->bases, &record->structuralBases})
        for (const auto &base : *bases) {
          const auto *parent = program.findClassInstance(base.instance);
          if (!parent)
            return false;
          pending.push_back(&parent->type);
        }
      continue;
    }
    default:
      return false;
    }
  }
  return true;
}

bool holdsNoBorrow(AnalysisContext &context, const SemanticType &root,
                   bool ownedPolymorphic, bool exactRoot,
                   bool *usesClassInventory) {
  std::tuple<SemanticType, bool, bool, bool> key{
      root, ownedPolymorphic, exactRoot, usesClassInventory != nullptr};
  auto found = context.noBorrows.find(key);
  if (found == context.noBorrows.end()) {
    AnalysisContext::NoBorrow answer;
    answer.holdsNone = computeHoldsNoBorrow(
        context, root, ownedPolymorphic, exactRoot,
        usesClassInventory ? &answer.usesClassInventory : nullptr);
    found = context.noBorrows.emplace(std::move(key), answer).first;
  }
  if (usesClassInventory && found->second.usesClassInventory)
    *usesClassInventory = true;
  return found->second.holdsNone;
}

// A value made entirely of inline scalar data cannot carry the checked
// borrow used to read it. Opaque, indirect or unresolved layouts retain
// conservative carrier flow. Cache by exact concrete layout for this program.
bool hasScalarLayout(AnalysisContext &context, const SemanticType &type) {
  const auto &program = *context.program;
  const auto inspect = [&](const SemanticType &concrete, auto members) {
    auto [entry, fresh] = context.scalarLayouts.try_emplace(&concrete, false);
    if (!fresh)
      return entry->second;
    // A recursive by-value layout has no finite proof. Leave its provisional
    // result false, and reacquire the entry after nested insertions.
    const bool scalar = members();
    context.scalarLayouts.at(&concrete) = scalar;
    return scalar;
  };
  if (type.kind == SemanticType::Array)
    return type.arguments.size() == 1 && type.arrayLength != 0 &&
           !type.arrayLengthParameterId &&
           hasScalarLayout(context, type.arguments.front());
  if (type.kind == SemanticType::Enum) {
    if (program.findIntegralEnum(type))
      return true;
    const auto *record = program.findPayloadEnum(type);
    return record && inspect(record->type, [&] {
             return !record->traits.containsBorrowedState &&
                    !record->requiresActiveCleanup &&
                    std::all_of(record->variants.begin(),
                                record->variants.end(),
                                [&](const auto &variant) {
                                  return std::all_of(
                                      variant.payloadTypes.begin(),
                                      variant.payloadTypes.end(),
                                      [&](const auto &field) {
                                        return hasScalarLayout(context, field);
                                      });
                                });
           });
  }
  if (type.kind != SemanticType::Class)
    return constantIntegerDomain(type).has_value() ||
           semanticFloatFormat(type).has_value() ||
           type.kind == SemanticType::Bool || type.kind == SemanticType::Char;
  const auto *record =
      findMirClassByType(program, type, MirClassTypeMatch::First);
  return record && inspect(record->type, [&] {
           return record->compilerCapability ==
                      CompilerCapabilityTypeKind::None &&
                  !record->cOpaqueHandle && !record->unionLayout &&
                  !record->polymorphic &&
                  !record->lifecycleBoundBorrowCarrier &&
                  !record->requiresActiveCleanup &&
                  !record->traits.containsBorrowedState &&
                  record->bases.empty() && record->structuralBases.empty() &&
                  !record->declaredFields.empty() &&
                  std::all_of(record->declaredFields.begin(),
                              record->declaredFields.end(),
                              [&](const auto &field) {
                                return hasScalarLayout(context, field.type);
                              });
         });
}

bool asyncTaskType(const MirProgram &program, const SemanticType &type) {
  return type.kind == SemanticType::Class &&
         std::any_of(program.classInstances().begin(),
                     program.classInstances().end(), [&](const auto &record) {
                       return record.type == type &&
                              record.compilerCapability ==
                                  CompilerCapabilityTypeKind::AsyncTask;
                     });
}

// Whether an owned value of this type may hold text.
bool textHolding(const MirProgram &program, const SemanticType &type) {
  if (type.kind != SemanticType::Class && type.kind != SemanticType::Enum &&
      type.kind != SemanticType::Array)
    return false;
  return mir_detail::textReach(program, type) != mir_detail::TextReach::None;
}

// A source call can publish ownerless text in a fresh record while reading a
// temporary by reference. Its CallArgument loan protects only the temporary
// during the call. Require every other input to be ownerless, and account for
// every field of the result independently of the callee's store effects.
bool ownerlessTextPublication(AnalysisContext &context, const MirBody &body,
                              const State &state, const MirInstruction &call) {
  if (!context.program || !call.functionTarget || call.receiver ||
      call.dispatch != CallDispatch::Static ||
      call.info.category != ValueCategory::Value ||
      call.info.type.kind != SemanticType::Class ||
      call.info.traits.containsBorrowedState || call.dependentTextPublication ||
      call.borrowOrigin != BorrowOriginKind::None || !call.borrowFields.empty())
    return false;
  const auto &program = *context.program;
  const auto *target = program.findFunctionInstance(*call.functionTarget);
  if (!target || target->publishedTextFields.empty() ||
      target->definitionKind != MirDefinitionKind::Source ||
      target->linkage != LanguageLinkage::Gti || target->virtualMethod ||
      target->returnType != call.info.type || target->dependentTextReturn ||
      target->returnBorrowOrigin != BorrowOriginKind::None ||
      !target->returnBorrowFields.empty() || target->completeReturnBorrow ||
      target->parameterTypes.size() != call.operands.size())
    return false;
  bool temporary = false;
  for (std::size_t i = 0; i < call.operands.size(); ++i) {
    const auto &operand = call.operands[i];
    const auto held = operandFact(body, state, operand);
    if (!held || operandFact(body, state, operand, true) != empty())
      return false;
    const auto &type = target->parameterTypes[i];
    if (type.kind != SemanticType::Reference) {
      if (!held->empty())
        return false;
      continue;
    }
    const auto *loan =
        held->size() == 1 ? body.findLoan(held->front()) : nullptr;
    if (!loan || loan->kind != MirLoanKind::CallArgument ||
        loan->producedBy != call.hirValue || loan->storedDependency ||
        type.referenceAccess != AccessMode::ReadOnly ||
        type.arguments.size() != 1 ||
        !holdsNoBorrow(context, type.arguments.front()))
      return false;
    temporary = true;
  }
  if (!temporary)
    return false;
  const auto *record =
      findMirClassByType(program, call.info.type, MirClassTypeMatch::First);
  if (!record ||
      record->compilerCapability != CompilerCapabilityTypeKind::None ||
      record->unionLayout || record->cOpaqueHandle ||
      record->lifecycleBoundBorrowCarrier || record->mutexGuardBorrowCarrier ||
      !record->bases.empty() || !record->structuralBases.empty() ||
      !call.info.type.arguments.empty())
    return false;
  for (const auto &field : record->declaredFields) {
    if (holdsNoBorrow(context, field.type, false, true))
      continue;
    if (!mir_detail::directTextField(program, call.info.type, field.symbol) ||
        std::none_of(
            target->publishedTextFields.begin(),
            target->publishedTextFields.end(), [&](const auto &publication) {
              return publication.field == field.symbol &&
                     publication.parameter < target->parameterTypes.size() &&
                     target->parameterTypes[publication.parameter].kind ==
                         SemanticType::StringView;
            }))
      return false;
  }
  return true;
}

// The loan of a call that starts a task, if the task's owned result holds
// none of it: only references and borrowed state lend more than text, and
// text in a value's own fields never comes from those.
bool taskTextLoan(const MirProgram &program, const MirBody &body,
                  const MirLoan &loan, bool inlineText) {
  const MirInstruction *start = nullptr;
  for (const MirBlock &block : body.blocks)
    for (const MirInstruction &instruction : block.instructions)
      if (!instruction.tombstone &&
          instruction.kind == MirInstructionKind::Call &&
          instruction.loan == loan.id)
        start = &instruction;
  if (start == nullptr || start->info.category != ValueCategory::Value ||
      !asyncTaskType(program, start->info.type))
    return false;
  if (inlineText)
    return true;
  if (start->borrowOrigin != BorrowOriginKind::Argument)
    return false;
  const auto suppliers = start->borrowArguments.empty()
                             ? std::vector<std::size_t>{start->borrowArgument}
                             : start->borrowArguments;
  return std::all_of(
      suppliers.begin(), suppliers.end(), [&](std::size_t index) {
        return index < start->parameterTypes.size() &&
               (start->parameterTypes[index].kind == SemanticType::StringView ||
                start->parameterTypes[index].kind == SemanticType::CString);
      });
}

// Whether code given a value of `root` could store a checked borrow where the
// giver can still read it. `writable` says whether it may write the value
// itself; a reference, pointer or owner inside it states its own permission.
// Follows the finite graph of represented types and answers yes for any type
// whose contents are not represented: captures, polymorphic objects, native
// handles and untyped memory.
// With `exactRoot`, `root` is a by-value object, so its dynamic type is
// exactly its static type: being polymorphic alone adds no hidden storage.
bool mayStoreBorrow(const MirProgram &program, const SemanticType &root,
                    bool writable, bool exactRoot, bool ownerlessText) {
  std::vector<std::pair<const SemanticType *, bool>> pending{{&root, writable}};
  std::set<std::pair<const SemanticType *, bool>> visited;
  while (!pending.empty()) {
    const auto [type, write] = pending.back();
    pending.pop_back();
    if (isPassiveScalarValueType(*type) || !visited.emplace(type, write).second)
      continue;
    switch (type->kind) {
    case SemanticType::Void:
    case SemanticType::NullPtr:
    case SemanticType::FunctionItem:
    case SemanticType::NativeFunction:
      continue;
    case SemanticType::StringView:
    case SemanticType::CString:
      if (write && !ownerlessText)
        return true;
      continue;
    case SemanticType::Lambda:
      if (!type->hasLambdaShape() || type->lambdaCaptureCount != 0)
        return true;
      continue;
    case SemanticType::Array:
      if (type->arguments.size() != 1)
        return true;
      pending.emplace_back(&type->arguments.front(), write);
      continue;
    case SemanticType::Reference:
      // A writable reference slot can itself receive another borrow.
      if (write || type->arguments.size() != 1)
        return true;
      pending.emplace_back(&type->arguments.front(),
                           type->referenceAccess == AccessMode::Mutable);
      continue;
    case SemanticType::RawPointer:
    case SemanticType::UniqueOwner:
    case SemanticType::SharedPointer:
      if (type->arguments.size() != 1 ||
          type->arguments.front().kind == SemanticType::Void)
        return true;
      // An opaque C handle exposes only its address. Safe GTI has no
      // represented pointee storage in which to publish a checked borrow.
      if (type->kind == SemanticType::RawPointer &&
          type->arguments.front().kind == SemanticType::Class) {
        const auto *pointee = findMirClassByType(
            program, type->arguments.front(), MirClassTypeMatch::First);
        if (pointee && pointee->cOpaqueHandle)
          continue;
      }
      pending.emplace_back(&type->arguments.front(), true);
      continue;
    case SemanticType::Enum: {
      if (program.findIntegralEnum(*type))
        continue;
      const auto *record = program.findPayloadEnum(*type);
      if (!record)
        return true;
      for (const auto &argument : type->arguments)
        pending.emplace_back(&argument, true);
      // A static text payload holds only ownerless text (L-OWN-02).
      for (const auto &variant : record->variants)
        for (std::size_t index = 0; index < variant.payloadTypes.size();
             ++index)
          if (!variant.staticTextPayload(index))
            pending.emplace_back(&variant.payloadTypes[index], write);
      continue;
    }
    case SemanticType::Class: {
      const auto *record =
          findMirClassByType(program, *type, MirClassTypeMatch::First);
      const bool exact = exactRoot && type == &root;
      if (!record || (record->polymorphic && !exact) || record->abstract ||
          record->cOpaqueHandle || record->unionLayout ||
          record->lifecycleBoundBorrowCarrier ||
          record->mutexGuardBorrowCarrier ||
          (!record->virtualDispatch.empty() && !exact) ||
          !record->structuralBases.empty())
        return true;
      switch (record->compilerCapability) {
      // A verified invocation pointer is a fieldless code address. Its
      // signature describes call inputs, never storage for those inputs.
      // Program verification separately checks the exact private shape and
      // rejects targets that would erase a retaining-input contract.
      case CompilerCapabilityTypeKind::FunctionPointer:
        continue;
      case CompilerCapabilityTypeKind::None:
      case CompilerCapabilityTypeKind::UniqueOwner:
      case CompilerCapabilityTypeKind::OptionalStorage:
      case CompilerCapabilityTypeKind::AtomicStorage:
      case CompilerCapabilityTypeKind::MutexStorage:
      case CompilerCapabilityTypeKind::SharedOwner:
      case CompilerCapabilityTypeKind::UninitializedStorage:
      case CompilerCapabilityTypeKind::NativeCScalar:
        break;
      default:
        return true;
      }
      // A class can keep its generic arguments in storage whose declared type
      // does not name them, and can write there through a shared reference.
      for (const auto &argument : type->arguments)
        pending.emplace_back(&argument, true);
      // So a field addressing untyped memory adds no contents of its own,
      // and a static text field holds only ownerless text (L-OWN-02).
      for (const auto &field : record->declaredFields)
        if (!field.staticText &&
            (field.type.kind != SemanticType::RawPointer ||
             field.type.arguments.size() != 1 ||
             field.type.arguments.front().kind != SemanticType::Void))
          pending.emplace_back(&field.type, write);
      for (const auto &base : record->bases) {
        const auto *parent = program.findClassInstance(base.instance);
        if (!parent)
          return true;
        pending.emplace_back(&parent->type, write);
      }
      continue;
    }
    default:
      return true;
    }
  }
  return false;
}

bool mayStoreBorrow(AnalysisContext &context, const SemanticType &root,
                    bool writable, bool exactRoot = false) {
  if (isPassiveScalarValueType(root))
    return false;
  std::tuple<SemanticType, bool, bool> key{root, writable, exactRoot};
  if (const auto found = context.storeBorrows.find(key);
      found != context.storeBorrows.end())
    return found->second;
  const bool result =
      mayStoreBorrow(*context.program, root, writable, exactRoot);
  context.storeBorrows.emplace(std::move(key), result);
  return result;
}

// A call or construction whose body is unknown, or too complex to summarize,
// still cannot store a borrow unless an input gives it somewhere to put one.
bool hasNoStoreDestination(AnalysisContext &context,
                           const MirInstruction &instruction) {
  const MirProgram &program = *context.program;
  if ((instruction.kind != MirInstructionKind::Call &&
       instruction.kind != MirInstructionKind::Construct) ||
      instruction.intrinsic != IntrinsicKind::None ||
      instruction.rawMemoryAccess ||
      instruction.operands.size() != instruction.parameterTypes.size())
    return false;
  if (instruction.receiver) {
    const auto *target =
        instruction.functionTarget
            ? program.findFunctionInstance(*instruction.functionTarget)
            : nullptr;
    const SemanticType *receiver = &instruction.receiver->type;
    if (receiver->kind == SemanticType::Reference &&
        receiver->arguments.size() == 1)
      receiver = &receiver->arguments.front();
    if (mayStoreBorrow(context, *receiver,
                       !target ||
                           receiverAllowsMutation(target->receiverMutability)))
      return false;
  }
  return std::none_of(
      instruction.parameterTypes.begin(), instruction.parameterTypes.end(),
      [&](const auto &type) { return mayStoreBorrow(context, type, false); });
}

// Likewise for cleanup: the object's destructor receives only the object.
bool dropsNoStoreDestination(AnalysisContext &context, const MirBody &body,
                             const MirInstruction &instruction) {
  return instruction.kind == MirInstructionKind::Drop &&
         !instruction.lifecycle.empty() &&
         std::all_of(
             instruction.lifecycle.begin(), instruction.lifecycle.end(),
             [&](const auto &event) {
               const auto *obligation = body.findDropObligation(event.source);
               return event.kind == MirLifecycleEventKind::Drop && obligation &&
                      instruction.destination == obligation->place &&
                      !mayStoreBorrow(context, obligation->dropType.type, true);
             });
}

// Whether a write to `root` is visible to the body's caller. A parameter
// pack is one binding whose element places are its lanes, so a write through
// a reference lane, such as a forwarding wrapper's `args...`, reaches the
// caller's storage as a write through a reference formal does.
bool reachesCaller(const MirBody &body, const Root &root) {
  if (root == callerReach || mirCallerStorage(body, root))
    return true;
  return root.kind == MirPlaceRootKind::Binding &&
         std::any_of(body.places.begin(), body.places.end(),
                     [&](const MirPlace &place) {
                       return place.root == MirPlaceRootKind::Binding &&
                              place.binding == root.identity &&
                              place.initiallyAvailable &&
                              place.type.kind == SemanticType::Reference &&
                              !place.projections.empty() &&
                              std::all_of(
                                  place.projections.begin(),
                                  place.projections.end(),
                                  [](const MirPlaceProjection &projection) {
                                    return projection.kind ==
                                           MirProjectionKind::PackElement;
                                  });
                     });
}

const SemanticType &withoutReference(const SemanticType &type);
// RFC 0003 M6: the declaration a virtual call names when any override may
// run, it declares no stores, and no argument may hold a borrow. Its own
// checks reject every store an override makes of a borrow of its own, so it
// can store only what its receiver holds, where its receiver reaches.
const MirFunctionInstance *overrideCall(AnalysisContext &context,
                                        const MirBody &body,
                                        const MirInstruction &instruction) {
  const auto *program = context.program;
  if (!program || instruction.kind != MirInstructionKind::Call ||
      instruction.dispatch != CallDispatch::Virtual ||
      !instruction.functionTarget || !instruction.receiver)
    return nullptr;
  const auto *declared =
      program->findFunctionInstance(*instruction.functionTarget);
  if (!declared || !declared->declaredStores.empty() ||
      std::any_of(instruction.operands.begin(), instruction.operands.end(),
                  [&](const MirOperand &operand) {
                    const auto *place = body.findPlace(operand.place);
                    return mayStoreBorrow(
                        context,
                        withoutReference(
                            operand.type.kind == SemanticType::Unknown && place
                                ? place->type
                                : operand.type),
                        true);
                  }))
    return nullptr;
  return declared;
}

// RFC 0003 M6: whether an object of `type` may hold a `mut` reference, in a
// field, a by-value member's field, a base or a type argument, through which
// a borrow can be stored. A store "into the object" through such a reference
// lands in what the reference names, outside the object.
bool holdsMutableBorrowReach(AnalysisContext &context,
                             const SemanticType &type) {
  if (!context.program)
    return true;
  std::vector<const SemanticType *> pending{&type};
  std::set<HirClassInstanceId> visited;
  for (std::size_t steps = 0; !pending.empty(); ++steps) {
    if (steps > 4096)
      return true; // Too large to walk: fail closed.
    const SemanticType *current = pending.back();
    pending.pop_back();
    if (current->kind == SemanticType::Reference) {
      if (current->referenceAccess == AccessMode::Mutable &&
          (current->arguments.size() != 1 ||
           mayStoreBorrow(context, current->arguments.front(), true)))
        return true;
      continue;
    }
    for (const auto &argument : current->arguments)
      pending.push_back(&argument);
    if (current->kind != SemanticType::Class)
      continue;
    const auto *record = findMirClassByType(*context.program, *current,
                                            MirClassTypeMatch::First);
    if (!record || !visited.insert(record->id).second)
      continue;
    for (const auto &field : record->declaredFields)
      pending.push_back(&field.type);
    for (const auto &base : record->bases)
      pending.push_back(&base.type);
  }
  return false;
}

using OuterTargets = AnalysisContext::OuterTargets;
OuterTargets outerTargets(const MirBody &body, AnalysisContext &context) {
  const auto flow =
      deriveFlow(body, context, false, {}, nullptr, FlowEffects::Complete);
  if (!flow.effectsComplete)
    return std::nullopt;
  const auto among = [](const auto &sites, MirInstructionId site) {
    return std::find(sites.begin(), sites.end(), site) != sites.end();
  };
  std::vector<Root> targets;
  for (const auto &[site, writes] : flow.storeInputsByTarget)
    for (const auto &[root, held] : writes) {
      if ((held && held->empty()) || !reachesCaller(body, root))
        continue;
      // A site can be listed as both: later facts showed that it is not
      // within its inputs' own reach.
      const bool assumed =
          root == callerReach && among(flow.overrideReachSites, site);
      const bool within =
          root == callerReach && !assumed && among(flow.ownReachSites, site);
      targets.push_back(within ? inputReach : root);
      if (assumed)
        targets.push_back(overrideReach);
    }
  std::sort(targets.begin(), targets.end());
  targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
  // Another store anywhere in the caller's reach pools what each input keeps
  // within its own.
  if (std::find(targets.begin(), targets.end(), callerReach) != targets.end() &&
      std::find(targets.begin(), targets.end(), inputReach) != targets.end()) {
    std::replace(targets.begin(), targets.end(), inputReach, callerReach);
    targets.push_back(overrideReach);
    std::sort(targets.begin(), targets.end());
    targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
  }
  return targets;
}
// Without the marks for virtual calls, whose reach is the caller's.
OuterTargets callerTargets(OuterTargets targets, bool withInputReach = false) {
  if (!targets)
    return targets;
  std::replace(targets->begin(), targets->end(), overrideReach, callerReach);
  if (!withInputReach)
    std::replace(targets->begin(), targets->end(), inputReach, callerReach);
  std::sort(targets->begin(), targets->end());
  targets->erase(std::unique(targets->begin(), targets->end()), targets->end());
  return targets;
}
template <class Callable>
OuterTargets cachedTargets(
    const Callable *callable, std::size_t id, std::set<std::size_t> &active,
    std::map<std::size_t, AnalysisContext::Cached<OuterTargets>> &cache,
    AnalysisContext &context) {
  if (!callable || !callable->body.findBlock(callable->body.entry))
    return std::nullopt;
  if (const auto *cached = context.lookup(cache, id))
    return *cached;
  if (!context.enter(active, id))
    return std::nullopt;
  SummaryReads reads(context, true);
  auto result = outerTargets(callable->body, context);
  active.erase(id);
  reads.remember(cache, id, result);
  return result;
}
// A previous component's settled targets, else the cached derivation.
OuterTargets functionCallTargets(const MirFunctionInstance *callee,
                                 HirFunctionInstanceId id,
                                 AnalysisContext &context) {
  if (id && id <= context.settledSummaries.size())
    if (const auto &settled = context.settledSummaries[id - 1].storeTargets)
      return *settled;
  // A worker lane reads the call effects its parent solved, so the parent's
  // targets hold for it too. Derive them there, once for all lanes, under the
  // lock that already serializes those solves.
  if (auto *shared = context.shared) {
    OuterTargets result;
    {
      std::lock_guard lock(shared->mutex);
      if (shared->failure)
        std::rethrow_exception(shared->failure);
      try {
        result = functionCallTargets(callee, id, *shared->parent);
      } catch (...) {
        shared->failure = std::current_exception();
        throw;
      }
    }
    context.read(id);
    return result;
  }
  return cachedTargets(callee, id, context.activeStores,
                       context.functionTargets, context);
}
// The parameters whose contents `function` stores nowhere outside itself. Its
// flow must know every store it makes, and every loan stored outside must be
// one that another parameter brought in or a view of such text. A parameter
// with no loan of its own cannot be told apart, so it is never listed.
std::vector<std::size_t> unkeptParameters(const MirFunctionInstance &function,
                                          AnalysisContext &context) {
  if (auto *shared = context.shared) {
    std::vector<std::size_t> result;
    {
      std::lock_guard lock(shared->mutex);
      if (shared->failure)
        std::rethrow_exception(shared->failure);
      try {
        result = unkeptParameters(function, *shared->parent);
      } catch (...) {
        shared->failure = std::current_exception();
        throw;
      }
    }
    context.read(function.id);
    return result;
  }
  if (const auto *cached =
          context.lookup(context.unkeptParameters, function.id))
    return *cached;
  const auto &body = function.body;
  if (function.parameterBindings.size() != function.parameterTypes.size() ||
      !context.enter(context.activeStores, function.id))
    return {};
  SummaryReads reads(context, true);
  const auto flow =
      deriveFlow(body, context, false, {}, nullptr, FlowEffects::Complete);
  std::set<HirBindingId> kept;
  bool known = flow.effectsComplete;
  const auto supplier = [&](MirLoanId id) -> std::optional<HirBindingId> {
    for (std::size_t depth = 0; depth <= body.loans.size(); ++depth) {
      const auto *loan = body.findLoan(id);
      const auto *place = loan ? body.findPlace(loan->source) : nullptr;
      if (!place || !loan->additionalDependencies.empty())
        return std::nullopt;
      if (place->root == MirPlaceRootKind::Loan) {
        id = place->loan;
        continue;
      }
      return place->root == MirPlaceRootKind::Binding && !place->capture
                 ? std::optional{place->binding}
                 : std::nullopt;
    }
    return std::nullopt;
  };
  for (const auto &[site, writes] : flow.storeInputsByTarget)
    for (const auto &[root, held] : writes) {
      if (root != callerReach && !mirCallerStorage(body, root))
        continue;
      if (!held) {
        known = false;
        continue;
      }
      for (const auto id : *held) {
        const auto from = supplier(id);
        if (from && std::find(function.parameterBindings.begin(),
                              function.parameterBindings.end(),
                              *from) != function.parameterBindings.end())
          kept.insert(*from);
        else
          known = false;
      }
    }
  std::vector<std::size_t> result;
  for (std::size_t index = 0; known && index < function.parameterTypes.size();
       ++index) {
    const auto binding = function.parameterBindings[index];
    if (!kept.contains(binding) &&
        std::any_of(
            body.loans.begin(), body.loans.end(), [&](const MirLoan &loan) {
              return loan.entry &&
                     std::find(loan.carriers.begin(), loan.carriers.end(),
                               binding) != loan.carriers.end();
            }))
      result.push_back(index);
  }
  context.activeStores.erase(function.id);
  reads.remember(context.unkeptParameters, function.id, result);
  return result;
}
// What a call of a lambda returns, in terms of its closure and its
// arguments. Its body must not write storage outside itself (by-value
// captures included), may read a capture only if it holds the capture by
// value and never writes or mutably borrows it, and must return only what
// those captures and its formals hold. Then every result holds at most what
// the closure and the arguments held at the call: true if some result may,
// false if none holds anything. A borrowing capture, a write, an unknown
// read or a body loan in a result leaves the result unknown (nullopt).
// A closure (or a reference to one) whose captures borrow nothing but other
// such closures and capture no references or pointers by value.
bool closureBorrowsOnlyClosures(const MirProgram &program,
                                const SemanticType &type,
                                std::size_t depth = 0) {
  if (depth > 16)
    return false;
  if (type.kind == SemanticType::Reference && type.arguments.size() == 1)
    return type.arguments.front().kind == SemanticType::Lambda &&
           closureBorrowsOnlyClosures(program, type.arguments.front(),
                                      depth + 1);
  if (type.kind != SemanticType::Lambda)
    return false;
  const auto &lambdas = program.lambdaInstances();
  const auto found =
      std::find_if(lambdas.begin(), lambdas.end(), [&](const auto &candidate) {
        return candidate.type == type;
      });
  if (found == lambdas.end() ||
      found->captureModes.size() != found->captureTypes.size())
    return false;
  for (std::size_t index = 0; index < found->captureTypes.size(); ++index) {
    const auto &captured = found->captureTypes[index];
    if (isBorrowingCapture(found->captureModes[index]) ||
        captured.kind == SemanticType::Lambda ||
        captured.kind == SemanticType::Reference) {
      if (!closureBorrowsOnlyClosures(program, captured, depth + 1))
        return false;
      continue;
    }
    if (captured.kind == SemanticType::RawPointer ||
        captured.kind == SemanticType::SharedPointer ||
        captured.kind == SemanticType::UniqueOwner)
      return false;
  }
  return true;
}

std::optional<bool> closureResult(const MirLambdaInstance &lambda,
                                  HirLambdaId id, AnalysisContext &context) {
  if (lambda.capability != CallableInvocationCapability::Read ||
      lambda.returnType.kind == SemanticType::Reference ||
      lambda.captureModes.size() != lambda.captureTypes.size() ||
      !lambda.body.findBlock(lambda.body.entry))
    return std::nullopt;
  if (const auto *cached = context.lookup(context.closureResults, id))
    return *cached;
  if (!context.enter(context.activeClosureResults, id))
    return std::nullopt;
  const auto &body = lambda.body;
  std::vector<bool> contents(lambda.captureTypes.size());
  for (std::size_t index = 0; index < contents.size(); ++index) {
    const auto kind = lambda.captureTypes[index].kind;
    // A closure captured by reference lends its own contents for the call:
    // the caller keeps that closure, unchanged, while it lends it.
    // A captured closure, by value or by reference, relays its contents only
    // when every borrow it holds is of another such closure: the caller then
    // supplies the owners behind them all.
    if (isBorrowingCapture(lambda.captureModes[index]) ||
        kind == SemanticType::Lambda) {
      contents[index] = context.program &&
                        closureBorrowsOnlyClosures(*context.program,
                                                   lambda.captureTypes[index]);
      continue;
    }
    contents[index] = kind != SemanticType::Reference &&
                      kind != SemanticType::RawPointer &&
                      kind != SemanticType::SharedPointer &&
                      kind != SemanticType::UniqueOwner;
  }
  const auto capture = [&](MirPlaceId place) -> std::size_t {
    const auto *found = body.findPlace(place);
    return found && found->root == MirPlaceRootKind::Symbol && found->capture &&
                   found->capture <= contents.size()
               ? found->capture
               : 0;
  };
  for (const auto &loan : body.loans)
    if (const auto index = capture(loan.source);
        index && loan.access != AccessMode::ReadOnly)
      contents[index - 1] = false;
  for (const auto &block : body.blocks)
    for (const auto &instruction : block.instructions)
      if (!instruction.tombstone && instruction.destination &&
          instruction.kind != MirInstructionKind::Drop &&
          instruction.kind != MirInstructionKind::EndBorrow)
        if (const auto index = capture(*instruction.destination))
          contents[index - 1] = false;
  SummaryReads reads(context, true);
  std::optional<bool> result;
  const auto flow = deriveFlow(body, context, false, {}, &contents);
  if (flow.effectsComplete && !flow.returned.empty()) {
    result = false;
    for (const auto &[site, writes] : flow.storeInputsByTarget) {
      (void)site;
      for (const auto &[root, held] : writes)
        if ((!held || !held->empty()) && reachesCaller(body, root))
          result.reset();
    }
    bool unknown = !result, relays = false;
    for (const auto &[block, held] : flow.returned) {
      (void)block;
      unknown = unknown || !held;
      if (held)
        for (const auto loan : *held) {
          relays = relays || loan == callerContents;
          unknown = unknown || loan != callerContents;
        }
    }
    result = unknown ? std::nullopt : std::optional<bool>{relays};
  }
  context.activeClosureResults.erase(id);
  reads.remember(context.closureResults, id, result);
  return result;
}
// Every destructor that cleanup of `recipe` may run, or nullopt.
std::optional<std::vector<HirDestructorInstanceId>>
cleanupDestructors(const MirDropType &recipe, AnalysisContext &context) {
  // A polymorphic owner selects one complete object. Union the effects
  // of all possible selections, refusing to infer a bound from a partial set.
  const auto &program = *context.program;
  std::set<HirClassInstanceId> visited;
  const auto complete = [&](const auto &self, const MirDropType &step) -> bool {
    if (step.polymorphicCleanup) {
      if (!step.uniquePointeeClass)
        return false;
      const auto view = *step.uniquePointeeClass;
      if (visited.insert(view).second) {
        const auto &selections = context.selections();
        const auto *choices = selections.recipes(program, view);
        if (!choices || choices->empty())
          return false;
        const auto &owners = selections.concrete.at(view);
        for (std::size_t i = 0; i < choices->size(); ++i) {
          const auto &choice = (*choices)[i];
          if (choice ? !self(self, *choice)
                     : !passiveObject(
                           program, program.findClassInstance(owners[i])->type))
            return false;
        }
      }
    }
    return std::all_of(step.aggregate.begin(), step.aggregate.end(),
                       [&](const auto &child) { return self(self, child); });
  };
  if (!complete(complete, recipe))
    return std::nullopt;
  if (visited.empty())
    return mirDropDestructorTargets(recipe);
  return cleanupDestructorReach(program, context.selections(), recipe);
}
// Cleanup of `recipe`, as a set of targets its destructors see.
OuterTargets cleanupTargets(const MirDropType &recipe,
                            AnalysisContext &context) {
  const auto destructors = cleanupDestructors(recipe, context);
  if (!destructors)
    return std::nullopt;
  std::vector<Root> targets;
  for (const auto id : *destructors) {
    if (context.program->packageDestructor(id))
      continue; // The producer exports only private ones.
    const auto *destructor = context.program->findDestructorInstance(id);
    if (!destructor || destructor->definitionKind != MirDefinitionKind::Source)
      return std::nullopt;
    const auto found = cachedTargets(destructor, id, context.activeDestructors,
                                     context.destructorTargets, context);
    if (!found)
      return std::nullopt;
    targets.insert(targets.end(), found->begin(), found->end());
  }
  std::sort(targets.begin(), targets.end());
  targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
  return targets;
}

// The types that a value of `root` stores: itself, its fields, elements and
// owned objects, and what it refers to if `references`. Nothing if some part
// is not represented.
using StoredTypes = std::optional<std::vector<const SemanticType *>>;
StoredTypes storedTypes(const MirProgram &program, const SemanticType &root,
                        std::vector<const SemanticType *> *references) {
  std::vector<const SemanticType *> found;
  std::vector<const SemanticType *> pending{&root};
  while (!pending.empty()) {
    const auto *type = pending.back();
    pending.pop_back();
    if (std::any_of(found.begin(), found.end(),
                    [&](const auto *seen) { return *seen == *type; }))
      continue;
    found.push_back(type);
    if (isPassiveScalarValueType(*type))
      continue;
    switch (type->kind) {
    case SemanticType::Void:
    case SemanticType::NullPtr:
    case SemanticType::FunctionItem:
    case SemanticType::NativeFunction:
    case SemanticType::StringView:
    case SemanticType::CString:
      continue;
    case SemanticType::Lambda:
      if (!type->hasLambdaShape() || type->lambdaCaptureCount != 0)
        return std::nullopt;
      continue;
    case SemanticType::Reference:
      if (type->arguments.size() != 1)
        return std::nullopt;
      if (references)
        references->push_back(&type->arguments.front());
      continue;
    case SemanticType::RawPointer:
      if (type->arguments.size() != 1)
        return std::nullopt;
      if (references)
        references->push_back(&type->arguments.front());
      pending.push_back(&type->arguments.front());
      continue;
    case SemanticType::Array:
    case SemanticType::UniqueOwner:
    case SemanticType::SharedPointer:
      if (type->arguments.size() != 1)
        return std::nullopt;
      pending.push_back(&type->arguments.front());
      continue;
    case SemanticType::Enum: {
      if (program.findIntegralEnum(*type))
        continue;
      const auto *record = program.findPayloadEnum(*type);
      if (!record)
        return std::nullopt;
      for (const auto &argument : type->arguments)
        pending.push_back(&argument);
      // A static text payload stores no borrow (L-OWN-02).
      for (const auto &variant : record->variants)
        for (std::size_t index = 0; index < variant.payloadTypes.size();
             ++index)
          if (!variant.staticTextPayload(index))
            pending.push_back(&variant.payloadTypes[index]);
      continue;
    }
    case SemanticType::Class: {
      const auto *record =
          findMirClassByType(program, *type, MirClassTypeMatch::First);
      if (!record || record->polymorphic || record->abstract ||
          record->cOpaqueHandle || record->unionLayout ||
          !record->structuralBases.empty())
        return std::nullopt;
      for (const auto &argument : type->arguments)
        pending.push_back(&argument);
      // Untyped memory holds the generic arguments; a static text field
      // stores no borrow (L-OWN-02).
      for (const auto &field : record->declaredFields)
        if (!field.staticText &&
            (field.type.kind != SemanticType::RawPointer ||
             field.type.arguments.size() != 1 ||
             field.type.arguments.front().kind != SemanticType::Void))
          pending.push_back(&field.type);
      for (const auto &base : record->bases) {
        const auto *parent = program.findClassInstance(base.instance);
        if (!parent)
          return std::nullopt;
        pending.push_back(&parent->type);
      }
      continue;
    }
    default:
      return std::nullopt;
    }
  }
  return found;
}
const SemanticType &withoutReference(const SemanticType &type) {
  return type.kind == SemanticType::Reference && type.arguments.size() == 1
             ? type.arguments.front()
             : type;
}

// RFC 0003 M6: whether an object of exactly `type` holds no borrow. Its
// bases are subobjects of that same object, so an interface adds no storage
// and a base class adds only its own fields.
bool exactObjectHoldsNoBorrow(AnalysisContext &context,
                              const SemanticType &type, int depth = 0) {
  if (type.kind != SemanticType::Class)
    return !mayStoreBorrow(context, type, true, true);
  const auto *record =
      findMirClassByType(*context.program, type, MirClassTypeMatch::First);
  if (depth > 16 || record == nullptr || record->cOpaqueHandle ||
      record->unionLayout || record->lifecycleBoundBorrowCarrier ||
      record->mutexGuardBorrowCarrier ||
      record->compilerCapability != CompilerCapabilityTypeKind::None)
    return false;
  for (const auto &argument : type.arguments)
    if (mayStoreBorrow(context, argument, true))
      return false;
  for (const auto &field : record->declaredFields)
    if (!field.staticText && mayStoreBorrow(context, field.type, true))
      return false;
  for (const auto &base : record->bases) {
    const auto *parent = context.program->findClassInstance(base.instance);
    if (parent == nullptr ||
        !exactObjectHoldsNoBorrow(context, parent->type, depth + 1))
      return false;
  }
  return true;
}

} // namespace
const MirInstruction *mirClosureOf(const MirBody &body, const MirLoan &loan) {
  for (const auto &block : body.blocks)
    for (const auto &instruction : block.instructions)
      if (instruction.loan == loan.id &&
          instruction.kind == MirInstructionKind::Compute &&
          instruction.operation == MirOperation::Closure)
        return &instruction;
  return nullptr;
}

bool mirHoldsOnlyText(const MirProgram &program, const SemanticType *type) {
  if (!type)
    return false;
  const auto parts = storedTypes(program, *type, nullptr);
  return parts &&
         std::none_of(parts->begin(), parts->end(), [](const auto *part) {
           return part->kind == SemanticType::Reference ||
                  part->kind == SemanticType::Lambda;
         });
}
namespace {

// Widen what a call or cleanup may store outside itself. Its own checks reject
// every store there of a borrow it makes, so it can only pass on what its
// inputs hold. Each storage root takes all of that which fits its type.
struct AssumedWrite {
  Root root;
  Fact held;
  Fact expired;
};
std::optional<std::vector<AssumedWrite>> assumedWrites(
    AnalysisContext &context, const MirBody &body, const State &state,
    const std::vector<Root> &targets, const std::vector<MirOperand> &inputs,
    const std::function<const MirOperand *(Root)> &actual,
    const std::set<std::size_t> *closureCaptures = nullptr,
    const std::vector<std::size_t> &unkept = {}, bool passesClosure = false,
    bool contentsOnly = false, bool writable = true) {
  const MirProgram &program = *context.program;
  std::vector<AssumedWrite> writes;
  if (targets.empty())
    return writes;
  std::set<MirLoanId> seen;
  std::vector<MirLoanId> pending;
  std::vector<MirLoanId> held;
  std::set<MirLoanId> expired;
  std::set<Root> reached;
  bool fromCaller = false;
  bool text = false;
  const auto take = [&](const Fact &fact, const Fact &invalid) {
    if (!fact || !invalid)
      return false;
    pending.insert(pending.end(), fact->begin(), fact->end());
    expired.insert(invalid->begin(), invalid->end());
    return true;
  };
  const auto rootType = [&](const Root &root) -> const SemanticType * {
    for (const auto &place : body.places)
      if (place.root == root.kind && place.projections.empty() &&
          (place.root == MirPlaceRootKind::Binding
               ? place.binding == root.identity
           : place.root == MirPlaceRootKind::This
               ? root.identity == 0
               : place.root == MirPlaceRootKind::Temporary &&
                     place.temporary == root.identity))
        return &withoutReference(place.type);
    return nullptr;
  };
  // RFC 0003 M6: with `contentsOnly`, the callee may store what each input
  // refers to holds, never a borrow of that referent itself, as an override
  // does with its receiver.
  const auto receiverContents = [&](const MirOperand &input) {
    const auto storage = operandStorage(body, state, input);
    if (!storage || storage->roots.empty())
      return false;
    for (const auto &root : storage->roots) {
      const auto contents = state.roots.find(root);
      const auto invalid = state.expiredRoots.find(root);
      if (contents == state.roots.end() ||
          invalid == state.expiredRoots.end() ||
          !take(contents->second, invalid->second))
        return false;
    }
    return true;
  };
  // RFC 0003 M6: a local object, or a field or element of any object, has
  // exactly its static type. One whose type holds no borrow gives a callee
  // nothing to take and nowhere to store.
  const auto holdsNothing = [&](const MirPlace &place) {
    if (place.type.kind == SemanticType::Reference)
      return false;
    if (place.projections.empty()
            ? place.root != MirPlaceRootKind::Binding &&
                  place.root != MirPlaceRootKind::Temporary
            : place.projections.back().kind != MirProjectionKind::Field &&
                  place.projections.back().kind != MirProjectionKind::Index)
      return false;
    return exactObjectHoldsNoBorrow(context, place.type);
  };
  // So does an input naming one, as a receiver does: the override it selects
  // finds there only what that type holds.
  const auto namesNothing = [&](const MirOperand &input) {
    const MirOperand *operand = &input;
    for (int depth = 0;
         depth < 4 && !operand->place && operand->kind == MirOperandKind::Value;
         ++depth) {
      const auto *producer = mir_detail::definitionFor(body, operand->value);
      if (producer == nullptr || producer->operands.size() != 1 ||
          (producer->kind != MirInstructionKind::Load &&
           producer->kind != MirInstructionKind::CallInput))
        return false;
      operand = &producer->operands.front();
    }
    const auto *place =
        operand->place ? body.findPlace(operand->place) : nullptr;
    return place != nullptr && holdsNothing(*place);
  };
  const auto kept = [&](const MirOperand &input) {
    return std::find(unkept.begin(), unkept.end(),
                     static_cast<std::size_t>(&input - inputs.data())) ==
           unkept.end();
  };
  for (const auto &input : inputs) {
    // Text that the callee stores nowhere reaches no storage either.
    if (!kept(input) && (input.type.kind == SemanticType::StringView ||
                         input.type.kind == SemanticType::CString))
      continue;
    const auto *place = body.findPlace(input.place);
    const auto &type = withoutReference(
        input.type.kind == SemanticType::Unknown && place ? place->type
                                                          : input.type);
    if (!mayStoreBorrow(context, type, true) ||
        (contentsOnly && namesNothing(input)))
      continue;
    // RFC 0003 M6: an input modelled on its own keeps what it holds within
    // its own reach. Its own storage already holds that. One whose
    // references reach no storage able to hold a borrow (`int& style_`,
    // `mut std::vector<int>& commands_`) gives the callee nowhere else to
    // put it. Pooled inputs share one reach, so this holds only alone.
    if (contentsOnly && inputs.size() == 1 &&
        !mayStoreBorrow(context, type, false))
      continue;
    // Text is a borrow like any other: what it holds may be stored.
    if (type.kind == SemanticType::StringView ||
        type.kind == SemanticType::CString)
      text = true;
    if (contentsOnly && receiverContents(input))
      continue;
    if (!take(operandFact(body, state, input),
              operandFact(body, state, input, true)))
      return std::nullopt;
  }
  while (!pending.empty()) {
    const auto id = pending.back();
    pending.pop_back();
    if (!seen.insert(id).second)
      continue;
    const auto *loan = body.findLoan(id);
    if (id == callerContents || (loan && loan->entry)) {
      if (loan)
        held.push_back(id);
      else
        fromCaller = true;
      // RFC 0003 M6: with `contentsOnly` the callee keeps what an input holds
      // within that input's reach. A caller-owned referent that can hold no
      // borrow through this loan's access (`mut std::vector<int>&`) gives it
      // nowhere there to store one, as a local of that type does below. An
      // entry naming a stored reference path refers to that reference's
      // referent, not to the object holding the reference.
      if (contentsOnly && loan && loan->additionalDependencies.empty())
        if (const auto *source = body.findPlace(loan->source)) {
          SemanticType referent = withoutReference(source->type);
          bool mutableAccess = loan->access == AccessMode::Mutable;
          bool resolved = true;
          for (const SymbolId field : loan->designatedFields) {
            const auto *record =
                findMirClassByType(program, referent, MirClassTypeMatch::First);
            const auto found =
                record ? std::find_if(record->declaredFields.begin(),
                                      record->declaredFields.end(),
                                      [&](const auto &declared) {
                                        return declared.symbol == field;
                                      })
                       : decltype(record->declaredFields.end()){};
            if (!record || found == record->declaredFields.end()) {
              resolved = false;
              break;
            }
            referent = found->type;
            if (referent.kind == SemanticType::Reference) {
              mutableAccess = referent.referenceAccess == AccessMode::Mutable;
              referent = withoutReference(referent);
            }
          }
          if (resolved && !mayStoreBorrow(context, referent, mutableAccess))
            continue;
        }
      reached.insert(callerReach);
      continue;
    }
    if (!loan)
      return std::nullopt;
    if (loan->kind != MirLoanKind::CallArgument &&
        loan->kind != MirLoanKind::Local &&
        loan->kind != MirLoanKind::Parameter)
      held.push_back(id);
    if (state.unavailable.contains(id))
      expired.insert(id);
    if (loan->storedDependency)
      pending.push_back(loan->storedDependency);
    std::vector<MirPlaceId> sources{loan->source};
    for (const auto &dependency : loan->additionalDependencies)
      sources.push_back(dependency.source);
    for (const auto source : sources) {
      const auto *place = body.findPlace(source);
      if (!place)
        return std::nullopt;
      if (!mayStoreBorrow(context, withoutReference(place->type), true) ||
          holdsNothing(*place))
        continue;
      const auto storage = lang::storage(body, state, place, 0);
      if (!storage)
        return std::nullopt;
      for (const auto &root : storage->roots) {
        reached.insert(root);
        const auto contents = state.roots.find(root);
        const auto invalid = state.expiredRoots.find(root);
        if (contents == state.roots.end() ||
            invalid == state.expiredRoots.end() ||
            !take(contents->second, invalid->second))
          return std::nullopt;
      }
    }
  }
  std::sort(held.begin(), held.end());
  std::set<Root> destinations;
  for (const auto &target : targets) {
    // The callee stored behind a reference that some object holds. The
    // object may be an input, or one that the callee made from a reference
    // it was passed.
    if (target == callerReach) {
      // RFC 0003 M6: an override stores only into what its receiver reaches.
      if (contentsOnly) {
        destinations.insert(reached.begin(), reached.end());
        continue;
      }
      for (const auto &input : inputs) {
        if (input.type.kind == SemanticType::Reference
                ? input.type.referenceAccess != AccessMode::Mutable
                : input.kind != MirOperandKind::BorrowWrite)
          continue;
        // A closure reaches only what it captured.
        const auto &referent = withoutReference(input.type);
        if (referent.kind == SemanticType::Lambda ||
            !mayStoreBorrow(context, referent, true))
          continue;
        const auto storage = operandStorage(body, state, input);
        if (!storage)
          return std::nullopt;
        destinations.insert(storage->roots.begin(), storage->roots.end());
      }
      destinations.insert(reached.begin(), reached.end());
      continue;
    }
    // A closure's capture is storage the closure reaches: what its
    // receiver, the closure, borrows (a by-reference capture's referent).
    if (target.kind == MirPlaceRootKind::Symbol && closureCaptures &&
        closureCaptures->contains(target.identity)) {
      const auto *closure = actual({MirPlaceRootKind::This, 0});
      const auto storage =
          closure ? operandStorage(body, state, *closure) : std::nullopt;
      const auto referent =
          storage ? referents(body, state, *storage, 0) : std::nullopt;
      if (!referent)
        return std::nullopt;
      destinations.insert(referent->roots.begin(), referent->roots.end());
      continue;
    }
    // A global the callee stores into is that global here as well.
    if (target.kind == MirPlaceRootKind::Symbol) {
      destinations.insert(target);
      continue;
    }
    const auto *input = actual(target);
    const auto storage =
        input ? operandStorage(body, state, *input) : std::nullopt;
    if (!storage)
      return std::nullopt;
    destinations.insert(storage->roots.begin(), storage->roots.end());
  }
  for (const auto &root : destinations) {
    const auto *type = rootType(root);
    if (type && !mayStoreBorrow(context, *type, writable))
      continue;
    std::vector<const SemanticType *> references;
    const auto parts =
        type ? storedTypes(program, *type, &references) : std::nullopt;
    // A helper reaching through a reference field has no concrete layout
    // for the caller's storage. Publish every input loan there (fits below
    // retains them all), so the next caller maps them onto the referents.
    // A concrete destination still needs its own storage inventory.
    // A closure can name static text that has no place in the caller.
    // The program inventory establishes the destination. Keep every input
    // dependency for the static-retention check even without a local layout.
    if (text && !parts && root != callerReach &&
        !(root.kind == MirPlaceRootKind::Symbol &&
          ((state.textStorage && state.textStorage->contains(root.identity)) ||
           mirStaticTextStorage(program, root.identity))))
      return std::nullopt;
    // Text there may view any owner a held loan protects.
    const bool holdsText =
        parts &&
        std::any_of(parts->begin(), parts->end(), [](const auto *part) {
          return part->kind == SemanticType::StringView ||
                 part->kind == SemanticType::CString;
        });
    // The loan of a closure passed to a function is of its captures. The
    // lambda's checks reject a store of a borrow it makes of one, so it passes
    // on only what a capture holds, which is taken above. The loan itself is
    // kept only with the closure, or as one of the captured references.
    const bool holdsClosure = !mirHoldsOnlyText(program, type);
    const auto ofClosure = [&](const MirLoan &loan) {
      return passesClosure && !holdsClosure && mirClosureOf(body, loan);
    };
    // A borrow of the destination itself is not stored in it.
    const auto ofDestination = [&](const MirLoan &loan) {
      const auto *source = body.findPlace(loan.source);
      if (!source || !loan.additionalDependencies.empty())
        return false;
      const auto at = lang::storage(body, state, source, 0);
      return at && at->roots.size() == 1 && at->roots.front() == root;
    };
    const auto fits = [&](const MirLoan &loan) {
      if (loan.entry || !parts)
        return true;
      if (ofClosure(loan))
        return false;
      if (holdsText)
        return !ofDestination(loan);
      // A body stores no borrow of an object in that object, so it can only
      // pass on a whole borrow of it, which needs a reference of its type.
      if (const auto *source = body.findPlace(loan.source);
          source && loan.access == AccessMode::Mutable &&
          loan.additionalDependencies.empty() && source->projections.empty() &&
          source->root == root.kind && source->type == *type &&
          source->binding == root.identity &&
          source->root == MirPlaceRootKind::Binding)
        return std::any_of(
            references.begin(), references.end(),
            [&](const auto *reference) { return *reference == *type; });
      const auto refers = [&](MirPlaceId id) {
        const auto *source = body.findPlace(id);
        const auto stored =
            source
                ? storedTypes(program, withoutReference(source->type), nullptr)
                : std::nullopt;
        return !stored ||
               std::any_of(
                   stored->begin(), stored->end(), [&](const auto *part) {
                     return std::any_of(references.begin(), references.end(),
                                        [&](const auto *reference) {
                                          return *reference == *part;
                                        });
                   });
      };
      return refers(loan.source) ||
             std::any_of(loan.additionalDependencies.begin(),
                         loan.additionalDependencies.end(),
                         [&](const auto &part) { return refers(part.source); });
    };
    AssumedWrite write{.root = root, .held = empty(), .expired = empty()};
    for (const auto id : held)
      if (fits(*body.findLoan(id))) {
        write.held->push_back(id);
        if (expired.contains(id))
          write.expired->push_back(id);
      }
    if (fromCaller)
      write.held->push_back(callerContents);
    if (!write.held->empty())
      writes.push_back(std::move(write));
  }
  return writes;
}

// A void virtual sink taking only views has one writable input, its
// receiver. Every view must be covered by both the signature and the
// modeled writes, even when the particular override stores nothing.
bool declaresViewSink(const MirFunctionInstance &callee,
                      const MirRetainingStoreEffects &effects) {
  if (callee.returnType.kind != SemanticType::Void ||
      callee.receiverMutability != ReceiverMutability::Mutable ||
      callee.parameterTypes.empty() ||
      callee.parameterTypes.size() != callee.parameterBindings.size())
    return false;
  for (std::size_t i = 0; i < callee.parameterTypes.size(); ++i) {
    const auto kind = callee.parameterTypes[i].kind;
    if (kind != SemanticType::StringView && kind != SemanticType::CString)
      return false;
    const MirRetainingStoreEffect write{
        {MirPlaceRootKind::This, 0},
        {MirPlaceRootKind::Binding, callee.parameterBindings[i]}};
    if (std::ranges::find(effects.effects, write) == effects.effects.end() ||
        !std::ranges::any_of(callee.declaredStores, [&](const auto &store) {
          return store.permitted && store.assumed && !store.referent &&
                 store.source == i + 1 && store.destination == 0;
        }))
      return false;
  }
  return true;
}

// A passive text store's fixed-array guards select its destination before
// committing any value. Its SSA input was evaluated earlier; a bounds failure
// leaves the old aggregate contents intact. Other operations keep the general
// conservative failure merge, including calls, cleanup and ownership transfer.
bool boundsFailureBeforeTextStore(const MirBody &body,
                                  const MirInstruction &instruction) {
  if (instruction.kind != MirInstructionKind::Assign ||
      (instruction.operation != MirOperation::Assign &&
       instruction.operation != MirOperation::None) ||
      (instruction.info.type.kind != SemanticType::StringView &&
       instruction.info.type.kind != SemanticType::CString) ||
      instruction.info.traits.drop != DropKind::Trivial ||
      instruction.unsafeOperation != UnsafeOperationKind::None ||
      instruction.intrinsic != IntrinsicKind::None || instruction.receiver ||
      instruction.functionTarget || instruction.constructorTarget ||
      instruction.bodyTarget || instruction.lambdaTarget ||
      instruction.nativeCalleeType || !instruction.lifecycle.empty() ||
      instruction.replacementPair != 0 || instruction.replacementCleanup ||
      instruction.operands.size() != 1 ||
      instruction.operands.front().kind != MirOperandKind::Value ||
      instruction.definedFailure.propagation != FailurePropagationKind::None ||
      instruction.definedFailure.localOrigins.empty())
    return false;
  const auto *place = instruction.destination
                          ? body.findPlace(*instruction.destination)
                          : nullptr;
  if (!place || place->root != MirPlaceRootKind::Binding ||
      place->type != instruction.info.type ||
      instruction.operands.front().type != place->type ||
      !std::any_of(place->projections.begin(), place->projections.end(),
                   [](const auto &projection) {
                     return projection.kind == MirProjectionKind::Index;
                   }) ||
      !std::all_of(place->projections.begin(), place->projections.end(),
                   [](const auto &projection) {
                     return projection.kind == MirProjectionKind::Field ||
                            projection.kind == MirProjectionKind::Index;
                   }))
    return false;
  return std::all_of(instruction.definedFailure.localOrigins.begin(),
                     instruction.definedFailure.localOrigins.end(),
                     [](const auto &origin) {
                       return origin.outcomes.size() == 1 &&
                              origin.outcomes.front().code ==
                                  DefinedFailureCode::IndexOutOfBounds &&
                              origin.outcomes.front().detail ==
                                  DefinedFailureDetail::FixedArray;
                     });
}

MirCarrierFlow deriveFlow(const MirBody &body, AnalysisContext &context,
                          bool symbolicSummary, EntrySelection entries,
                          const std::vector<bool> *closureContents,
                          FlowEffects wanted) {
  const auto *program = context.program;
  MirCarrierFlow result;
  // The symbolic summary consumes effects and returned contents. Concrete
  // verification additionally observes individual loan uses and reports
  // where loans were read or already unavailable.
  const bool observeLoanUses = !symbolicSummary;
  if (!body.findBlock(body.entry)) {
    result.complete = false;
    result.effectsComplete = false;
    return result;
  }
  State initial;
  initial.closureContents = closureContents;
  // A loan ID is not a capability before its producer executes. Keep this
  // path-sensitive for direct operands; carried copies retain their own
  // validity so absence on another predecessor does not taint a valid value.
  initial.unavailable = SharedIdSet<MirLoanId>(body.loans.size());
  initial.ended = SharedIdSet<MirLoanId>(body.loans.size());
  for (const auto &loan : body.loans)
    if (!loan.entry)
      initial.unavailable.insert(loan.id);
  auto &callEffects = context.callEffects;
  for (const auto &loan : body.loans)
    if (loan.entry)
      for (const auto carrier : loan.carriers) {
        Root root{MirPlaceRootKind::Binding, carrier};
        const auto *source = body.findPlace(loan.source);
        if (source && source->root == MirPlaceRootKind::Binding &&
            source->binding == carrier && source->projections.size() == 1 &&
            source->projections.front().kind ==
                MirProjectionKind::PackElement &&
            mirConcretePackElementType(body, *source))
          root.packElement = *source->projections.front().constantIndex;
        auto [found, inserted] = initial.roots.emplace(root, empty());
        (void)inserted;
        join(found->second, Fact{std::vector<MirLoanId>{loan.id}});
        initial.expiredRoots.emplace(root, empty());
      }
  // Summary-only receiver tokens describe input contents, not a permission
  // to dereference them. Concrete program flow never takes this branch.
  if (symbolicSummary)
    for (const auto &loan : body.loans) {
      const auto *place = body.findPlace(loan.source);
      if (loan.entry && place && place->root == MirPlaceRootKind::This &&
          place->projections.empty()) {
        const Root root{MirPlaceRootKind::This, 0};
        auto [found, inserted] = initial.roots.emplace(root, empty());
        (void)inserted;
        join(found->second, Fact{std::vector<MirLoanId>{loan.id}});
        initial.expiredRoots.emplace(root, empty());
      }
    }
  if (program) {
    if (!context.textStorage) {
      context.textStorage.emplace();
      const auto text = [](const SemanticType &type) {
        return type.kind == SemanticType::StringView ||
               type.kind == SemanticType::CString;
      };
      // A symbol counts only if every declaration of it is text.
      std::unordered_set<SymbolId> other;
      const auto record = [&](SymbolId symbol, const SemanticType *type) {
        if (symbol == 0)
          return;
        if (type && text(*type))
          context.textStorage->insert(symbol);
        else
          other.insert(symbol);
      };
      for (const auto &step : program->programInitializationPlan().steps) {
        const auto *storage = program->module().findPlace(step.storagePlace);
        record(step.symbol,
               storage && storage->projections.empty() && !storage->capture
                   ? &storage->type
                   : nullptr);
      }
      for (const auto &storage : program->threadLocalStorage())
        record(storage.symbol, &storage.type);
      for (const auto &storage : program->foreignStorageDeclarations())
        other.insert(storage.symbol);
      for (const auto symbol : other)
        context.textStorage->erase(symbol);
      // Declared text from HIR, known before the storage places are lowered.
      for (const auto symbol : program->textStaticSymbols())
        context.textStorage->insert(symbol);
    }
    initial.textStorage = &*context.textStorage;
    initial.types = program;
  }
  if (!symbolicSummary && program) {
    if (!context.referenceFields) {
      context.referenceFields.emplace();
      for (const auto &owner : program->classInstances())
        for (const auto &field : owner.declaredFields)
          if (field.type.kind == SemanticType::Reference)
            context.referenceFields->insert(field.symbol);
    }
    if (!context.referenceFields->empty()) {
      initial.referenceFields = &*context.referenceFields;
      initial.roots.emplace(callerReach,
                            Fact{std::vector<MirLoanId>{callerContents}});
      initial.expiredRoots.emplace(callerReach, empty());
    }
  }
  initial.types = program;
  // A hidden temporary slot holds nothing until its producer materializes
  // it, so a path on which that producer did not run (a later short-circuit
  // operand, a conditional arm) carries it empty, not unknown, into a join.
  for (const auto &place : body.places)
    if (place.root == MirPlaceRootKind::Temporary &&
        place.projections.empty()) {
      initial.roots.emplace(Root{MirPlaceRootKind::Temporary, place.temporary},
                            empty());
      initial.expiredRoots.emplace(
          Root{MirPlaceRootKind::Temporary, place.temporary}, empty());
    }
  // Static storage holds no borrow of any live body: a store of this body's
  // borrows there is rejected, and a callee's store of its caller's borrows
  // there is rejected at that caller through its summary. Its root starts
  // empty, so reads of it, and of borrows of it, are known.
  for (const auto &place : body.places)
    if (place.root == MirPlaceRootKind::Symbol && !place.capture &&
        !place.foreignStorage && place.symbol != 0) {
      initial.roots.emplace(Root{MirPlaceRootKind::Symbol, place.symbol},
                            empty());
      initial.expiredRoots.emplace(Root{MirPlaceRootKind::Symbol, place.symbol},
                                   empty());
    }
  if (!symbolicSummary && program)
    initial.program = program;
  // A closure-result query (#938) answers for each capture itself, with its
  // own exclusions; it reads captures through `closureContents` instead.
  if (!symbolicSummary && !closureContents &&
      body.kind == MirBodyKind::Lambda) {
    initial.captureRoots = true;
    for (const auto &place : body.places) {
      if (!place.capture || place.root != MirPlaceRootKind::Symbol ||
          place.symbol == 0 || !place.projections.empty())
        continue;
      const SemanticType *contents =
          place.type.kind == SemanticType::Reference &&
                  place.type.arguments.size() == 1
              ? &place.type.arguments.front()
              : &place.type;
      if (!mirTypeMayHoldDependencies(*contents, {}))
        continue;
      const Root root{MirPlaceRootKind::Symbol, place.symbol};
      if (initial.roots
              .emplace(root, Fact{std::vector<MirLoanId>{callerContents}})
              .second)
        initial.expiredRoots.emplace(root, empty());
    }
  }
  if (!symbolicSummary)
    for (const auto &place : body.places) {
      const bool receiver = place.root == MirPlaceRootKind::This &&
                            (body.kind == MirBodyKind::Function ||
                             body.kind == MirBodyKind::Destructor);
      const SemanticType *contents =
          place.type.kind == SemanticType::Reference &&
                  place.type.arguments.size() == 1
              ? &place.type.arguments.front()
              : &place.type;
      // An element of a parameter pack is a parameter too.
      const bool packElement =
          place.root == MirPlaceRootKind::Binding && place.initiallyAvailable &&
          place.projections.size() == 1 &&
          place.projections.front().kind == MirProjectionKind::PackElement &&
          place.projections.front().constantIndex &&
          mirConcretePackElementType(body, place);
      if ((!receiver && !packElement &&
           (place.root != MirPlaceRootKind::Binding ||
            !place.initiallyAvailable || !place.projections.empty())) ||
          place.capture || !mirTypeMayHoldDependencies(*contents, {}))
        continue;
      Root root{place.root, receiver ? 0 : place.binding};
      if (packElement)
        root.packElement = *place.projections.front().constantIndex;
      if (initial.roots
              .emplace(root, Fact{std::vector<MirLoanId>{callerContents}})
              .second)
        initial.expiredRoots.emplace(root, empty());
    }
  // A constructor's receiver is a fresh object: before the constructor writes
  // it, it holds nothing of the caller's.
  if (!symbolicSummary && body.kind == MirBodyKind::Constructor)
    if (initial.roots.emplace(Root{MirPlaceRootKind::This, 0}, empty()).second)
      initial.expiredRoots.emplace(Root{MirPlaceRootKind::This, 0}, empty());
  // SSA value facts are needed only while the value can still be read.
  // Carrying every dead value through every later block makes each block's
  // state grow with the body, and the fixed point quadratic in its length.
  // Drop facts for values that are not live into an edge's target. A use
  // without a block keeps the value live everywhere, and an incomplete use
  // index disables the pruning.
  std::vector<std::vector<MirValueId>> liveIn;
  std::vector<bool> alwaysLive;
  // The values a block can leave facts for: those live into it and those it
  // defines. Only these need checking on its outgoing edges.
  std::vector<std::vector<MirValueId>> carried;
  // Small bodies carry little state; pruning only pays off on long ones. A
  // body still being lowered (MirBodyLowerer's loan-end query) has no use
  // index yet, like a prefix snapshot (deriveMirPrefixCarrierFlow): build the
  // same index here. An invalid index disables pruning rather than
  // authorizing it.
  std::vector<std::vector<MirValueUse>> collectedUses;
  const std::vector<std::vector<MirValueUse>> *valueUses = &body.valueUses;
  if (body.valueUses.size() != body.values.size() &&
      body.blocks.size() >= minCarrierLivenessBlocks &&
      collectMirValueUses(body, collectedUses))
    valueUses = &collectedUses;
  if (valueUses->size() == body.values.size() &&
      body.blocks.size() >= minCarrierLivenessBlocks) {
    const std::size_t blockCount = body.blocks.size();
    alwaysLive.assign(body.values.size() + 1, false);
    std::vector<std::set<MirValueId>> uses(blockCount + 1),
        defs(blockCount + 1);
    bool indexed = true;
    for (const auto &block : body.blocks) {
      if (block.id == 0 || block.id > blockCount) {
        indexed = false;
        break;
      }
      for (const auto &parameter : block.parameters)
        defs[block.id].insert(parameter.value);
      for (const auto &instruction : block.instructions)
        if (instruction.result)
          defs[block.id].insert(*instruction.result);
    }
    const auto useIn = [&](MirBlockId block, MirValueId value) {
      if (value == 0 || value > body.values.size())
        return;
      if (block == 0 || block > blockCount)
        alwaysLive[value] = true;
      else if (!defs[block].contains(value))
        uses[block].insert(value);
    };
    for (const auto &usesOfValue : *valueUses)
      for (const auto &use : usesOfValue)
        // Naming a place is not a use. Its root value is read where an
        // operand or destination names it, found below, and the flow reads no
        // fact through a dynamic index.
        if (use.kind != MirValueUseKind::PlaceRoot &&
            use.kind != MirValueUseKind::PlaceIndex)
          useIn(use.block, use.value);
    // placeFact reads a value-rooted place's fact from that value, even where
    // the type alone would say the place holds nothing. Every place it can be
    // asked about must therefore keep the root value live up to there.
    const auto rootValue = [&](MirPlaceId id) -> MirValueId {
      const auto *place = id ? body.findPlace(id) : nullptr;
      return place && place->root == MirPlaceRootKind::Value ? place->value : 0;
    };
    if (indexed)
      for (const auto &block : body.blocks) {
        const auto useOperands = [&](const std::vector<MirOperand> &operands) {
          for (const auto &operand : operands)
            useIn(block.id, rootValue(operand.place));
        };
        for (const auto &instruction : block.instructions) {
          if (instruction.tombstone)
            continue;
          useOperands(instruction.operands);
          if (instruction.receiver)
            useIn(block.id, rootValue(instruction.receiver->place));
          if (instruction.destination)
            useIn(block.id, rootValue(*instruction.destination));
          // A call reads a staged argument's operand again through the stage's
          // result, which may be in a later block.
          if (instruction.kind == MirInstructionKind::CallInput &&
              instruction.result && *instruction.result &&
              *instruction.result <= valueUses->size())
            for (const auto &operand : instruction.operands)
              if (const auto root = rootValue(operand.place))
                for (const auto &use : (*valueUses)[*instruction.result - 1])
                  useIn(use.block, root);
        }
        const auto &end = block.terminator;
        if (end.value)
          useIn(block.id, rootValue(end.value->place));
        useOperands(end.targetArguments);
        useOperands(end.elseArguments);
        for (const auto &target : end.switchTargets)
          useOperands(target.arguments);
      }
    const auto successors = [&](const MirBlock &block) {
      std::vector<MirBlockId> next;
      const auto &end = block.terminator;
      switch (end.kind) {
      case MirTerminatorKind::Goto:
      case MirTerminatorKind::ContinueFailure:
      case MirTerminatorKind::Suspend:
      case MirTerminatorKind::ResumeDispatch:
      case MirTerminatorKind::SuspendReturn:
        next.push_back(end.target);
        break;
      case MirTerminatorKind::Branch:
      case MirTerminatorKind::Invoke:
        next.push_back(end.target);
        next.push_back(end.elseTarget);
        break;
      case MirTerminatorKind::Switch:
        next.push_back(end.target);
        for (const auto &target : end.switchTargets)
          next.push_back(target.target);
        break;
      default:
        break;
      }
      return next;
    };
    if (indexed) {
      std::vector<std::set<MirValueId>> live(blockCount + 1);
      bool changed = true;
      while (changed) {
        changed = false;
        for (auto block = body.blocks.rbegin(); block != body.blocks.rend();
             ++block) {
          std::set<MirValueId> in = uses[block->id];
          for (const auto target : successors(*block))
            if (target != 0 && target <= blockCount)
              for (const auto value : live[target])
                if (!defs[block->id].contains(value))
                  in.insert(value);
          if (in.size() != live[block->id].size()) {
            live[block->id] = std::move(in);
            changed = true;
          }
        }
      }
      liveIn.resize(blockCount + 1);
      carried.resize(blockCount + 1);
      for (std::size_t index = 1; index <= blockCount; ++index) {
        liveIn[index].assign(live[index].begin(), live[index].end());
        std::set_union(live[index].begin(), live[index].end(),
                       defs[index].begin(), defs[index].end(),
                       std::back_inserter(carried[index]));
      }
    } else {
      alwaysLive.clear();
    }
  }
  const auto pruneDeadValues = [&](State &incoming, MirBlockId source,
                                   MirBlockId target) {
    if (liveIn.empty() || target == 0 || target >= liveIn.size())
      return;
    const auto &liveValues = liveIn[target];
    const auto dead = [&](MirValueId value) {
      return value < alwaysLive.size() && !alwaysLive[value] &&
             !std::binary_search(liveValues.begin(), liveValues.end(), value);
    };
    // Every edge prunes, so past the entry block a state holds facts only
    // for values that stay live everywhere and for those its source block
    // carries. The entry state has not been pruned and is searched whole.
    if (source != body.entry && source != 0 && source < carried.size()) {
      for (const auto value : carried[source])
        if (dead(value)) {
          incoming.values.erase(value);
          incoming.expiredValues.erase(value);
          incoming.aliases.erase(value);
        }
      return;
    }
    incoming.values.eraseIf(
        [&](const auto &entry) { return dead(entry.first); });
    incoming.expiredValues.eraseIf(
        [&](const auto &entry) { return dead(entry.first); });
    incoming.aliases.eraseIf(
        [&](const auto &entry) { return dead(entry.first); });
  };
  // Cleanup recipes are queried per instruction on every visit; the types
  // queried belong to this body, so their addresses identify them here. The
  // context keeps the recipes themselves for every body.
  std::unordered_map<const SemanticType *, const std::optional<MirDropType> *>
      cleanupRecipes;
  const auto uniqueCleanupType =
      [&](const SemanticType &type) -> const std::optional<MirDropType> & {
    const auto [found, inserted] = cleanupRecipes.try_emplace(&type, nullptr);
    if (inserted)
      found->second = &context.cleanupType(type);
    return *found->second;
  };
  // A copy through a named receiver field keeps the physical storage loan
  // alongside the owner's contents. Derive this from the selected reference
  // call, even if the scoped body no longer has the original HIR binding.
  std::map<MirLoanId, MirLoanId> mappedCopyStorageLoans;
  for (const auto &block : body.blocks)
    for (const auto &instruction : block.instructions)
      if (!instruction.tombstone &&
          instruction.kind == MirInstructionKind::Call && instruction.loan)
        if (const auto *loan = body.findLoan(*instruction.loan);
            loan && loan->kind == MirLoanKind::CallResult) {
          if (instruction.info.category == ValueCategory::Place &&
              instruction.info.traits.containsBorrowedState &&
              instruction.borrowOrigin == BorrowOriginKind::Receiver &&
              instruction.borrowFields.size() == 1 &&
              instruction.borrowFields.front().resultFields.empty() &&
              !instruction.borrowFields.front().sourceFields.empty())
            mappedCopyStorageLoans.emplace(loan->id, loan->id);
          else if (const auto *owner = mappedTextStorageLoan(
                       body, *loan, instruction.info, instruction.borrowOrigin,
                       instruction.borrowFields))
            mappedCopyStorageLoans.emplace(loan->id, owner->id);
        }

  const auto transfer =
      [&](const MirBlock &current,
          State state) -> std::vector<MirForwardDataflowEdge<State>> {
    const auto *block = &current;
    const auto id = current.id;
    // Only these parts of the pre-invoke state feed the failure edge.
    struct InvokeSnapshot {
      FlatMap<Root, Fact> roots;
      FlatMap<Root, Fact> expiredRoots;
      SharedIdSet<MirLoanId> unavailable;
      SharedIdSet<MirLoanId> ended;
    };
    std::optional<InvokeSnapshot> beforeInvoke;
    const MirInstruction *invoked = nullptr;
    // A task, or the result taken from one, that its producer puts straight
    // into temporary storage fills that storage without a store of its own.
    const auto materialize = [&](State &into, const MirInstruction &producer,
                                 const std::vector<MirLifecycleEvent> &events) {
      if (!producer.result || !program ||
          (!mir_detail::taskTake(producer) &&
           !asyncTaskType(*program, producer.info.type)))
        return;
      for (const MirLifecycleEvent &event : events) {
        const auto *drop = event.kind == MirLifecycleEventKind::Initialize
                               ? body.findDropObligation(event.target)
                               : nullptr;
        const auto *place = drop ? body.findPlace(drop->place) : nullptr;
        if (!place || place->root != MirPlaceRootKind::Temporary ||
            !place->projections.empty() || place->type != producer.info.type)
          continue;
        const Root root{place->root, place->temporary};
        const auto held = into.values.find(*producer.result);
        into.roots[root] =
            held == into.values.end() ? Fact{} : Fact{held->second};
        const auto expired = into.expiredValues.find(*producer.result);
        into.expiredRoots[root] = expired == into.expiredValues.end()
                                      ? Fact{}
                                      : Fact{expired->second};
      }
    };
    // Returning a record moves the group it holds into the Return loan, then
    // ends the group. The Return loan protects the same owners until the
    // caller takes over, so that end does not expire the returned value.
    struct ReturnedGroup {
      MirLoanId group = 0;
      std::vector<MirValueId> values;
    };
    std::optional<ReturnedGroup> transferred;
    for (const auto &instruction : block->instructions) {
      if (wanted == FlowEffects::Complete && !result.effectsComplete)
        return {};
      if (instruction.tombstone)
        continue;
      const auto incompleteEffects = [&] {
        result.effectsComplete = false;
        if (std::find(result.incompleteEffectInstructions.begin(),
                      result.incompleteEffectInstructions.end(),
                      instruction.id) ==
            result.incompleteEffectInstructions.end())
          result.incompleteEffectInstructions.push_back(instruction.id);
      };
      // Unknown contents do not show what was stored among them.
      const auto hidden = [&](Root root, const Fact &stored,
                              const Fact &contents) {
        if (stored && !stored->empty() && !contents)
          record(result.hiddenStores[instruction.id], root, stored);
      };
      if (block->terminator.kind == MirTerminatorKind::Invoke &&
          block->terminator.invokeInstruction == instruction.id) {
        beforeInvoke = InvokeSnapshot{.roots = state.roots,
                                      .expiredRoots = state.expiredRoots,
                                      .unavailable = state.unavailable,
                                      .ended = state.ended};
        invoked = &instruction;
      }
      Fact callReturned;
      Fact expiredCallReturned;
      bool modeledCallReturn = false;
      Fact producedInputs = empty();
      Fact expiredInputs = empty();
      Fact expiredRead = empty();
      Fact read = empty();
      // A value read directly, not through a reference, whose type cannot
      // hold a borrow anywhere carries no loan: what it reads is known empty.
      // A read through a reference still needs the reference's loan.
      const auto cannotCarry = [&](const MirOperand &operand) {
        if (!program)
          return false;
        if (operand.kind == MirOperandKind::Value)
          return operand.type.kind != SemanticType::Unknown &&
                 !mayStoreBorrow(context, operand.type, true);
        const auto *place = body.findPlace(operand.place);
        if (!place || mayStoreBorrow(context, place->type, true))
          return false;
        const auto fieldsOnly = [&](std::size_t from) {
          return std::all_of(place->projections.begin() + from,
                             place->projections.end(), [](const auto &part) {
                               return part.kind == MirProjectionKind::Field ||
                                      part.kind == MirProjectionKind::Index;
                             });
        };
        // A lambda's capture is its caller's storage, as a parameter is: by
        // value, the closure's own copy; by reference, a referent the closure
        // keeps alive and never rebinds.
        if (place->capture)
          return body.kind == MirBodyKind::Lambda &&
                 (place->root == MirPlaceRootKind::Binding ||
                  place->root == MirPlaceRootKind::Symbol) &&
                 (fieldsOnly(0) ||
                  (place->projections.front().kind ==
                       MirProjectionKind::Dereference &&
                   fieldsOnly(1) &&
                   // Only a by-reference capture: the capture itself is a
                   // reference.
                   std::any_of(body.places.begin(), body.places.end(),
                               [&](const MirPlace &capture) {
                                 return capture.capture == place->capture &&
                                        capture.root == place->root &&
                                        capture.projections.empty() &&
                                        capture.type.kind ==
                                            SemanticType::Reference;
                               })));
        if (place->root == MirPlaceRootKind::Binding ||
            place->root == MirPlaceRootKind::Symbol ||
            place->root == MirPlaceRootKind::Temporary) {
          if (fieldsOnly(0))
            return true;
          // Through a reference parameter: its caller keeps the referent,
          // so the access needs no loan of this body. A parameter is never
          // rebound to anything else.
          return place->root == MirPlaceRootKind::Binding &&
                 place->projections.front().kind ==
                     MirProjectionKind::Dereference &&
                 fieldsOnly(1) &&
                 std::any_of(
                     body.places.begin(), body.places.end(),
                     [&](const MirPlace &formal) {
                       return formal.root == MirPlaceRootKind::Binding &&
                              formal.binding == place->binding &&
                              formal.projections.empty() && !formal.capture &&
                              formal.initiallyAvailable &&
                              formal.type.kind == SemanticType::Reference;
                     });
        }
        // Fields of the receiver, which its caller keeps.
        return place->root == MirPlaceRootKind::This && fieldsOnly(0);
      };
      // A borrow-free value read through a local reference or a loan carries
      // no loan of its own, but reaching it still uses the reference's loan.
      const auto accessOnly = [&](const MirOperand &operand,
                                  bool expired = false) -> Fact {
        if (!program || operand.kind == MirOperandKind::Value)
          return std::nullopt;
        const auto *place = body.findPlace(operand.place);
        if (!place || place->capture ||
            mayStoreBorrow(context, place->type, true))
          return std::nullopt;
        const auto later = [&](std::size_t from) {
          return std::all_of(place->projections.begin() + from,
                             place->projections.end(), [](const auto &part) {
                               return part.kind == MirProjectionKind::Field ||
                                      part.kind == MirProjectionKind::Index;
                             });
        };
        if (place->root == MirPlaceRootKind::Loan && later(0))
          return !body.findLoan(place->loan) ? Fact{}
                 : expired && !state.unavailable.contains(place->loan)
                     ? empty()
                     : Fact{std::vector<MirLoanId>{place->loan}};
        if (place->root == MirPlaceRootKind::Binding &&
            !place->projections.empty() &&
            place->projections.front().kind == MirProjectionKind::Dereference &&
            later(1)) {
          const auto &roots = expired ? state.expiredRoots : state.roots;
          const auto held = roots.find({place->root, place->binding});
          return held == roots.end() ? Fact{} : held->second;
        }
        // Through a reference stored in a field of a local carrier: the
        // carrier holds the loan of whatever that reference refers to.
        if (place->root == MirPlaceRootKind::Binding &&
            place->projections.size() >= 2 &&
            place->projections.front().kind == MirProjectionKind::Field) {
          std::size_t deref = 0;
          while (deref < place->projections.size() &&
                 place->projections[deref].kind == MirProjectionKind::Field)
            ++deref;
          // Every whole place of the binding is an owned value: a reference
          // binding's root holds what it points through instead.
          const auto whole = [&](const MirPlace &candidate) {
            return candidate.root == MirPlaceRootKind::Binding &&
                   candidate.binding == place->binding &&
                   candidate.projections.empty();
          };
          const bool owned =
              std::any_of(body.places.begin(), body.places.end(), whole) &&
              std::none_of(body.places.begin(), body.places.end(),
                           [&](const MirPlace &candidate) {
                             return whole(candidate) &&
                                    (candidate.capture ||
                                     candidate.type.kind ==
                                         SemanticType::Reference);
                           });
          if (owned && deref < place->projections.size() &&
              place->projections[deref].kind ==
                  MirProjectionKind::Dereference &&
              later(deref + 1)) {
            const auto &roots = expired ? state.expiredRoots : state.roots;
            const auto held = roots.find({place->root, place->binding});
            return held == roots.end() ? Fact{} : held->second;
          }
        }
        return std::nullopt;
      };
      const auto knownExpired = [&](const MirOperand &operand) {
        Fact ended = operandRead(body, state, operand, true);
        if (!ended && cannotCarry(operand))
          ended = empty();
        if (!ended)
          ended = accessOnly(operand, true);
        return ended;
      };
      const auto knownRead = [&](const MirOperand &operand) {
        Fact used = operandRead(body, state, operand);
        // What a formal held on entry is not read through a value that
        // cannot carry it either.
        if (!ownLoans(used) && cannotCarry(operand))
          used = empty();
        if (!used)
          used = accessOnly(operand);
        return used;
      };
      for (const auto &operand : instruction.operands) {
        const Fact held = operandFact(body, state, operand);
        join(producedInputs, held);
        join(expiredInputs, operandFact(body, state, operand, true));
        if (!mappedCopyStorageLoans.empty() &&
            operand.kind == MirOperandKind::Copy) {
          const auto *place = body.findPlace(operand.place);
          if (place && place->root == MirPlaceRootKind::Loan &&
              place->projections.empty()) {
            const auto storage = mappedCopyStorageLoans.find(place->loan);
            // The caller keeps alive what a formal's elements refer to.
            const bool callers = held && held->size() == 1 &&
                                 held->front() == callerContents &&
                                 place->type.kind == SemanticType::Class;
            if (storage != mappedCopyStorageLoans.end() && !callers &&
                (storage->second == place->loan ||
                 (held && !held->empty() &&
                  std::all_of(held->begin(), held->end(), [&](MirLoanId id) {
                    return mirPlainSharedDependency(body.findLoan(id));
                  })))) {
              const MirLoanId retained = storage->second;
              const Fact physical{std::vector<MirLoanId>{retained}};
              join(producedInputs, physical);
              if (state.unavailable.contains(retained))
                join(expiredInputs, physical);
            }
          }
        }
        if (observeLoanUses) {
          join(expiredRead, knownExpired(operand));
          join(read, knownRead(operand));
        }
      }
      if (observeLoanUses && instruction.receiver) {
        const auto receiverRead = knownRead(*instruction.receiver);
        const auto expiredReceiverRead = knownExpired(*instruction.receiver);
        record(result.receiverReads, instruction.id, receiverRead);
        record(result.unavailableReceiverReads, instruction.id,
               expiredReceiverRead);
        join(read, receiverRead);
        join(expiredRead, expiredReceiverRead);
      }
      // Explicit intrinsics with no storage writes or invoked code cannot
      // retain an argument in another slot. Reuse the canonical effect table,
      // not a spelling-based list of library operations. Result provenance is
      // still checked separately below, including borrowed result loans.
      const auto intrinsicEffects = effects(instruction);
      const bool nonRetainingIntrinsic =
          instruction.kind == MirInstructionKind::Call &&
          instruction.intrinsic != IntrinsicKind::None &&
          !intrinsicEffects.writesPlace &&
          !intrinsicEffects.writesUnknownMemory &&
          !intrinsicEffects.invokesUserCode &&
          !intrinsicEffects.invokesRuntime && !intrinsicEffects.allocates &&
          !intrinsicEffects.dropsValue && !intrinsicEffects.maySynchronize;
      // Unsafe address formation and pointer conversion can occur inside a
      // retaining helper. Their unsafe validity obligations do not imply a
      // hidden retaining write. Use canonical effects to distinguish these
      // computations from raw stores, calls and unknown operations; result
      // provenance and unsafe-operation validity remain independently checked.
      const bool nonRetainingUnsafeCompute =
          instruction.kind == MirInstructionKind::Compute &&
          instruction.operation != MirOperation::None &&
          instruction.operation != MirOperation::Count &&
          !intrinsicEffects.writesPlace &&
          !intrinsicEffects.writesUnknownMemory &&
          !intrinsicEffects.invokesUserCode &&
          !intrinsicEffects.invokesRuntime && !intrinsicEffects.allocates &&
          !intrinsicEffects.dropsValue && !intrinsicEffects.maySynchronize;
      // Preparing a shared-reference argument, reborrowing, and ending a
      // borrow only update checked reference bookkeeping. They can inherit
      // an unsafe marker from their producer, but do not repeat that
      // operation or write retained contents. Keep
      // value construction/movement and any effectful staging conservative.
      const bool nonRetainingReferenceBookkeeping =
          ((instruction.kind == MirInstructionKind::CallInput &&
            instruction.callInputKind == HirCallInputKind::ReadBorrow) ||
           instruction.kind == MirInstructionKind::Borrow ||
           instruction.kind == MirInstructionKind::EndBorrow) &&
          !instruction.destination && instruction.lifecycle.empty() &&
          !intrinsicEffects.writesPlace &&
          !intrinsicEffects.writesUnknownMemory &&
          !intrinsicEffects.invokesUserCode &&
          !intrinsicEffects.invokesRuntime && !intrinsicEffects.allocates &&
          !intrinsicEffects.dropsValue && !intrinsicEffects.maySynchronize;
      // Invocation-pointer signatures have no input-to-storage retention
      // relation. Program verification rejects targets that would erase one
      // at conversion (and checks lambda boundary stores independently).
      // The invocation can still mutate storage and return a checked borrow;
      // this is only its retaining-transfer contract, not a purity claim.
      const bool invocationRetentionContract =
          instruction.kind == MirInstructionKind::Call &&
          instruction.intrinsic == IntrinsicKind::FunctionPointerInvoke;
      const bool nonRetainingDestruction = [&] {
        if (!program || !mir_detail::objectDestroy(*program, instruction))
          return false;
        const auto &payload =
            instruction.parameterTypes.front().arguments.front();
        const auto &recipe = uniqueCleanupType(payload);
        if (instruction.elementCleanup != recipe)
          return false;
        return recipe ? privateCleanupEffects(*recipe, context)
                      : passiveObject(*program, payload);
      }();
      const bool scalarConstruction =
          program && mir_detail::objectConstruct(*program, instruction) &&
          !instruction.constructorTarget &&
          instruction.definedFailure.empty() &&
          isPassiveScalarValueType(
              instruction.parameterTypes.front().arguments.front());
      const bool nonRetainingFailure =
          program && mir_detail::explicitFailure(*program, instruction);
      // The constant byte provider allocates fresh storage or releases raw
      // storage. Neither operation publishes checked dependencies into a
      // caller-owned slot. This is a retention fact only: their allocation,
      // failure and memory effects remain in the canonical effect table.
      const auto rawVoid = SemanticType::rawPointerTo(SemanticType::Void);
      const bool constantStorage =
          instruction.kind == MirInstructionKind::Call &&
          !instruction.functionTarget && !instruction.constructorTarget &&
          !instruction.receiver && !instruction.loan &&
          instruction.operands.size() == instruction.parameterTypes.size() &&
          std::equal(instruction.operands.begin(), instruction.operands.end(),
                     instruction.parameterTypes.begin(),
                     [](const auto &operand, const auto &type) {
                       return operand.type == type;
                     }) &&
          ((instruction.intrinsic == IntrinsicKind::ConstantAllocate &&
            instruction.info.type == rawVoid &&
            instruction.parameterTypes ==
                std::vector<SemanticType>{SemanticType::UInt64,
                                          SemanticType::UInt64}) ||
           (instruction.intrinsic == IntrinsicKind::ConstantRelease &&
            instruction.info.type == SemanticType::Void &&
            instruction.parameterTypes == std::vector<SemanticType>{rawVoid}));
      bool checkedCallEffects =
          nonRetainingIntrinsic || invocationRetentionContract ||
          nonRetainingDestruction || scalarConstruction ||
          nonRetainingFailure || constantStorage ||
          // Only char values enter the destination.
          // The source view itself never escapes.
          (program &&
           mir_detail::constantCharacterStorage(*program, instruction));
      const bool ownedInitialization =
          program && mir_detail::objectInitializeOwned(*program, instruction);
      const bool ownedRelocation =
          program && mir_detail::objectRelocateOwned(*program, instruction);
      if (ownedInitialization || ownedRelocation) {
        // The raw address is not a lifetime root. The explicit owner borrow
        // identifies the storage that must retain the completed value's whole
        // dependency set. New elements widen storage; they do not replace the
        // dependencies of earlier elements.
        const auto destination =
            operandStorage(body, state, instruction.operands[1]);
        const auto sourceContents = [&](bool expired) -> Fact {
          // An owned initialization writes a completed value. A proof that
          // its exact type cannot hold a borrow also proves the write cannot
          // retain the access used to copy that value. Apply this to symbolic
          // summaries too, so a copy from a span does not become a false
          // parameter-to-receiver store effect.
          if (!ownedRelocation &&
              holdsNoBorrow(context, instruction.operands[2].type, false, true))
            return empty();
          if (!ownedRelocation)
            return operandFact(body, state, instruction.operands[2], expired);
          const auto source =
              operandStorage(body, state, instruction.operands[3]);
          if (!source)
            return std::nullopt;
          const auto &roots = expired ? state.expiredRoots : state.roots;
          Fact contents = empty();
          for (const auto root : source->roots) {
            const auto found = roots.find(root);
            join(contents, found == roots.end() ? Fact{} : found->second);
          }
          return contents;
        };
        const auto held = sourceContents(false);
        const auto expired = sourceContents(true);
        checkedCallEffects = destination.has_value() && held.has_value();
        if (destination) {
          record(result.storeInputs, instruction.id, held);
          auto &targets = result.storeTargets[instruction.id];
          for (const auto root : destination->roots) {
            record(result.storeInputsByTarget[instruction.id], root, held);
            auto [current, inserted] = state.roots.emplace(root, Fact{});
            (void)inserted;
            join(current->second, held);
            hidden(root, held, current->second);
            auto [invalid, unused] = state.expiredRoots.emplace(root, Fact{});
            (void)unused;
            join(invalid->second, expired);
            record(result.stores, instruction.id, current->second);
            targets.push_back(root);
          }
          std::sort(targets.begin(), targets.end());
          targets.erase(std::unique(targets.begin(), targets.end()),
                        targets.end());
        }
      }
      // A swap moves each place's contents into the other, and an exchange
      // moves a value in and the old contents out. Either place may still hold
      // what it held before through an alias, so both only widen.
      if (const bool swap =
              instruction.intrinsic == IntrinsicKind::RestoringSwap;
          (swap || instruction.intrinsic == IntrinsicKind::RestoringExchange) &&
          instruction.operands.size() == 2 &&
          instruction.parameterTypes.size() == 2 && program &&
          !mayStoreBorrow(
              context, withoutReference(instruction.parameterTypes[0]), true)) {
        checkedCallEffects = true;
        modeledCallReturn = true;
        callReturned = empty();
        expiredCallReturned = empty();
      } else if ((swap ||
                  instruction.intrinsic == IntrinsicKind::RestoringExchange) &&
                 instruction.operands.size() == 2) {
        const auto left = operandStorage(body, state, instruction.operands[0]);
        const auto right =
            swap ? operandStorage(body, state, instruction.operands[1])
                 : std::nullopt;
        const auto contents = [&](const std::optional<Storage> &place,
                                  bool expired) -> Fact {
          if (!place)
            return std::nullopt;
          const auto &roots = expired ? state.expiredRoots : state.roots;
          Fact held = empty();
          for (const auto root : place->roots) {
            const auto found = roots.find(root);
            join(held, found == roots.end() ? Fact{} : found->second);
          }
          return held;
        };
        const auto supplied = [&](bool expired) {
          return swap ? contents(right, expired)
                      : operandFact(body, state, instruction.operands[1],
                                    expired);
        };
        const Fact incoming = supplied(false);
        const Fact incomingExpired = supplied(true);
        const Fact outgoing = contents(left, false);
        const Fact outgoingExpired = contents(left, true);
        checkedCallEffects = incoming && outgoing;
        const auto widen = [&](const std::optional<Storage> &place,
                               const Fact &held, const Fact &expired) {
          if (!place)
            return;
          record(result.storeInputs, instruction.id, held);
          auto &targets = result.storeTargets[instruction.id];
          for (const auto root : place->roots) {
            record(result.storeInputsByTarget[instruction.id], root, held);
            auto &current = state.roots[root];
            join(current, held);
            hidden(root, held, current);
            join(state.expiredRoots[root], expired);
            record(result.stores, instruction.id, current);
            targets.push_back(root);
          }
          std::sort(targets.begin(), targets.end());
          targets.erase(std::unique(targets.begin(), targets.end()),
                        targets.end());
        };
        widen(left, incoming, incomingExpired);
        if (swap) {
          widen(right, outgoing, outgoingExpired);
        } else if (checkedCallEffects) {
          modeledCallReturn = true;
          callReturned = outgoing;
          expiredCallReturned = outgoingExpired;
        }
      }
      // A reference to a temporary lasts for the call. What a callee
      // stores from it is what the temporary itself holds, which reaches
      // the contents of the local it borrows.
      const auto inputFact = [&](const MirOperand &input, bool expired) {
        const Fact direct = operandFact(body, state, input, expired);
        const Fact held = expired ? operandFact(body, state, input) : direct;
        if (!direct || !held)
          return Fact{};
        Fact fact = empty();
        // Whether `hold` guards storage the caller lends this body.
        const auto guardsCallerStorage = [&](const MirLoan &hold) {
          const auto *source = body.findPlace(hold.source);
          return source && mirCallerStorage(
                               body, {source->root,
                                      source->root == MirPlaceRootKind::Binding
                                          ? source->binding
                                          : 0});
        };
        for (const auto id : *direct) {
          const auto *loan = body.findLoan(id);
          // A guard's hold behind a borrow of its guarded storage stays
          // with the guard: the borrow passes on its own loan instead.
          // A borrow of what the caller lends passes on the caller's.
          if (loan && loan->lifecycleBound &&
              std::any_of(direct->begin(), direct->end(), [&](auto other) {
                if (other == callerContents)
                  return guardsCallerStorage(*loan);
                const auto *borrow = body.findLoan(other);
                return borrow && ((borrow->kind != MirLoanKind::CallArgument &&
                                   borrow->storedDependency == id) ||
                                  (borrow->entry && !borrow->lifecycleBound &&
                                   borrow->source == loan->source &&
                                   guardsCallerStorage(*loan)));
              }))
            continue;
          if (!loan || loan->kind != MirLoanKind::CallArgument ||
              !loan->storedDependency)
            join(fact, Fact{std::vector<MirLoanId>{id}});
        }
        for (const auto id : *held) {
          const auto *shell = body.findLoan(id);
          if (!shell || shell->kind != MirLoanKind::CallArgument ||
              !shell->storedDependency)
            continue;
          const auto *group = body.findLoan(shell->storedDependency);
          if (!group)
            return Fact{};
          if (!expired || state.unavailable.contains(group->id))
            join(fact, Fact{std::vector<MirLoanId>{group->id}});
          const auto *owner = body.findPlace(group->source);
          if (!owner || owner->root != MirPlaceRootKind::Binding ||
              owner->type.kind == SemanticType::Reference)
            continue;
          const auto &contents = expired ? state.expiredRoots : state.roots;
          if (const auto found = contents.find({owner->root, owner->binding});
              found != contents.end())
            join(fact, found->second);
        }
        return fact;
      };
      // Callee storage only ever widens: it may keep what it held before.
      const auto applyWrites =
          [&](const std::vector<std::tuple<Storage, Fact, Fact>> &writes) {
            for (const auto &[destination, held, expired] : writes) {
              record(result.storeInputs, instruction.id, held);
              auto &targets = result.storeTargets[instruction.id];
              for (const auto root : destination.roots) {
                record(result.storeInputsByTarget[instruction.id], root, held);
                auto &current = state.roots.emplace(root, Fact{}).first->second;
                join(current, held);
                hidden(root, held, current);
                join(state.expiredRoots.emplace(root, Fact{}).first->second,
                     expired);
                record(result.stores, instruction.id, current);
                targets.push_back(root);
              }
              std::sort(targets.begin(), targets.end());
              targets.erase(std::unique(targets.begin(), targets.end()),
                            targets.end());
            }
          };
      const auto applyAssumed = [&](const std::vector<AssumedWrite> &writes) {
        auto &changed = result.storeTargets[instruction.id];
        for (const auto &write : writes) {
          record(result.storeInputs, instruction.id, write.held);
          record(result.storeInputsByTarget[instruction.id], write.root,
                 write.held);
          auto &current = state.roots.emplace(write.root, Fact{}).first->second;
          join(current, write.held);
          join(state.expiredRoots.emplace(write.root, Fact{}).first->second,
               write.expired);
          record(result.stores, instruction.id, current);
          changed.push_back(write.root);
        }
        std::sort(changed.begin(), changed.end());
        changed.erase(std::unique(changed.begin(), changed.end()),
                      changed.end());
      };
      // A constructor's body runs as a callee does: what it stores in one of
      // its arguments, or in a global, that storage then holds. `object` is
      // the subobject a base initializer runs on; a construction's new object
      // is its result instead. True if every store is known.
      const auto modelConstructor = [&](const MirConstructorInstance &target,
                                        const Storage *object) {
        if (instruction.operands.size() != target.parameterTypes.size())
          return false;
        constexpr Root self{MirPlaceRootKind::This, 0};
        const auto construction = deriveConstructorEffects(target, context);
        const std::function<const MirOperand *(Root)> actual =
            [&](Root root) -> const MirOperand * {
          const auto index =
              mirRetainingParameterIndex(target.body, target.parameterTypes,
                                         target.parameterBindings, root);
          return index && *index < instruction.operands.size()
                     ? &instruction.operands[*index]
                     : nullptr;
        };
        const auto supplied = [&](Root source, bool expired) {
          const auto *input = actual(source);
          return input ? inputFact(*input, expired) : Fact{};
        };
        // What the constructor reads back from the new object is what it put
        // there.
        const auto stored = [&](Root source, bool expired) {
          if (source != self)
            return supplied(source, expired);
          Fact held = construction.complete ? empty() : Fact{};
          for (const auto &effect : construction.effects)
            if (effect.destination == self && effect.source != self)
              join(held, supplied(effect.source, expired));
          return held;
        };
        std::vector<std::tuple<Storage, Fact, Fact>> writes;
        bool modeled = construction.complete;
        for (const auto &effect : construction.effects) {
          if (effect.destination == self && (!object || effect.source == self))
            continue;
          const auto *input = actual(effect.destination);
          const auto destination =
              effect.destination == self ? std::optional<Storage>{*object}
              : effect.destination.kind == MirPlaceRootKind::Symbol
                  ? std::optional<Storage>{Storage{{effect.destination}, false}}
              : input ? operandStorage(body, state, *input)
                      : std::nullopt;
          const Fact held = stored(effect.source, false);
          if (!destination || !held) {
            modeled = false;
            continue;
          }
          writes.emplace_back(*destination, held, stored(effect.source, true));
        }
        applyWrites(writes);
        if (modeled || symbolicSummary)
          return modeled;
        auto targets =
            cachedTargets(&target, target.id, context.activeConstructorStores,
                          context.constructorTargets, context);
        // A base subobject's own stores need a complete summary.
        if (!targets || (object && std::find(targets->begin(), targets->end(),
                                             self) != targets->end()))
          return false;
        std::erase(*targets, self);
        const auto assumed =
            assumedWrites(context, body, state, *callerTargets(targets),
                          instruction.operands, actual);
        if (assumed)
          applyAssumed(*assumed);
        return assumed.has_value();
      };
      const bool ownedConstruction =
          program &&
          instruction.intrinsic == IntrinsicKind::ObjectConstructOwned &&
          mir_detail::objectConstruct(*program, instruction);
      if (ownedConstruction) {
        std::vector<std::tuple<Storage, Fact, Fact>> writes;
        const auto appendWrite = [&](const MirOperand &destinationInput,
                                     const MirOperand *sourceInput) {
          const auto destination =
              operandStorage(body, state, destinationInput);
          if (!destination)
            return false;
          const auto held =
              sourceInput ? operandFact(body, state, *sourceInput) : empty();
          const auto expired =
              sourceInput ? operandFact(body, state, *sourceInput, true)
                          : empty();
          if (!held || !expired)
            return false;
          writes.emplace_back(*destination, held, expired);
          return true;
        };
        if (!instruction.constructorTarget) {
          // Exact generated default/copy/move shapes are checked by the
          // structural query. A completed input contributes its contents.
          checkedCallEffects = appendWrite(instruction.operands[1],
                                           instruction.operands.size() == 3
                                               ? &instruction.operands[2]
                                               : nullptr);
        } else if (const auto *constructor = program->findConstructorInstance(
                       *instruction.constructorTarget)) {
          const auto effects = deriveConstructorEffects(*constructor, context);
          checkedCallEffects =
              effects.complete && instruction.operands.size() ==
                                      constructor->parameterTypes.size() + 2;
          const auto actual = [&](Root root) -> const MirOperand * {
            if (root.kind == MirPlaceRootKind::This)
              return &instruction.operands[1];
            const auto index = mirRetainingParameterIndex(
                constructor->body, constructor->parameterTypes,
                constructor->parameterBindings, root);
            return index && *index + 2 < instruction.operands.size()
                       ? &instruction.operands[*index + 2]
                       : nullptr;
          };
          for (const auto &effect : effects.effects) {
            const auto *destination = actual(effect.destination);
            const auto *input = actual(effect.source);
            // A fresh object's self-reference is not an external supplier.
            if (!destination || !input ||
                effect.source.kind == MirPlaceRootKind::This ||
                !appendWrite(*destination, input)) {
              checkedCallEffects = false;
              break;
            }
          }
        }
        if (checkedCallEffects)
          applyWrites(writes);
      }
      const auto *declared =
          instruction.kind == MirInstructionKind::Call && program &&
                  instruction.dispatch == CallDispatch::Virtual &&
                  instruction.functionTarget
              ? program->findFunctionInstance(*instruction.functionTarget)
              : nullptr;
      // Any override may run, so only the stores its signature declares are
      // known. They are obligations and never prove there are no others.
      const bool declaredOnly = declared && !declared->declaredStores.empty();
      bool unmappedWrites = false;
      // RFC 0003 M6: what a call's result that stores a reference and keeps
      // other borrows beside it holds from its inputs, as lowering records.
      Fact mixedCallKept;
      Fact expiredMixedCallKept;
      if (instruction.kind == MirInstructionKind::Call && program &&
          (instruction.dispatch == CallDispatch::Static || declaredOnly) &&
          instruction.functionTarget) {
        const auto *callee =
            program->findFunctionInstance(*instruction.functionTarget);
        context.read(*instruction.functionTarget);
        auto [cached, inserted] =
            callEffects.try_emplace(*instruction.functionTarget);
        if (inserted && callee) {
          // A callee no solve has reached yet, such as one only a lambda's
          // body calls. Solve its graph, so the answer is the one a single
          // job reaches whatever this context has already cached: a worker
          // lane takes it from its parent. Inside a solve in progress, a
          // nested one would read that solve's provisional facts as closed.
          if (context.shared) {
            cached->second = parentCallEffects(*callee, *context.shared);
          } else if (context.activeSolves == 0) {
            callEffects.erase(cached);
            solveCallEffects(callee->body, context, callee);
            cached = callEffects.find(*instruction.functionTarget);
          } else {
            cached->second = deriveEffects(*callee, context);
          }
          context.changed(*instruction.functionTarget);
        }
        const auto &effects = cached->second;
        const bool completeEffects = effects.complete && !declaredOnly;
        if (callee && (completeEffects || !effects.effects.empty()) &&
            instruction.operands.size() == callee->parameterTypes.size()) {
          checkedCallEffects = completeEffects;
          const auto actual = [&](Root root) -> const MirOperand * {
            if (root.kind == MirPlaceRootKind::This)
              return instruction.receiver ? &*instruction.receiver : nullptr;
            const auto index =
                mirRetainingParameterIndex(callee->body, callee->parameterTypes,
                                           callee->parameterBindings, root);
            return index && *index < instruction.operands.size()
                       ? &instruction.operands[*index]
                       : nullptr;
          };
          if (instruction.loan &&
              instruction.dispatch == CallDispatch::Static &&
              instruction.borrowOrigin != BorrowOriginKind::None &&
              instruction.info.category == ValueCategory::Value &&
              callee->returnType.kind != SemanticType::Reference &&
              mir_detail::storedAndOpaqueBorrows(*program,
                                                 instruction.info.type)) {
            mixedCallKept = empty();
            expiredMixedCallKept = empty();
            // The inputs the result is built from, or every input where the
            // summary does not name them, as lowering takes them.
            std::vector<std::size_t> inputs;
            if (effects.complete && effects.returnedOrigins) {
              for (const auto origin : *effects.returnedOrigins)
                if (origin.kind == MirPlaceRootKind::Binding)
                  if (const auto index = mirRetainingParameterIndex(
                          callee->body, callee->parameterTypes,
                          callee->parameterBindings, origin))
                    inputs.push_back(*index);
            } else {
              for (std::size_t index = 0; index < instruction.operands.size();
                   ++index)
                inputs.push_back(index);
            }
            for (const auto index : inputs) {
              if (index >= instruction.operands.size() ||
                  index >= callee->parameterTypes.size())
                continue;
              const auto *input = &instruction.operands[index];
              const SemanticType &formal = callee->parameterTypes[index];
              if (formal.kind != SemanticType::Reference) {
                join(mixedCallKept, operandFact(body, state, *input));
                join(expiredMixedCallKept,
                     operandFact(body, state, *input, true));
                continue;
              }
              if (formal.arguments.size() != 1 ||
                  !mirTypeMayHoldDependencies(formal.arguments.front(),
                                              SemanticTypeTraits{}))
                continue;
              const auto referent = operandStorage(body, state, *input);
              if (!referent)
                continue;
              for (const auto &root : referent->roots) {
                const auto found = state.roots.find(root);
                const auto invalid = state.expiredRoots.find(root);
                join(mixedCallKept,
                     found == state.roots.end() ? Fact{} : found->second);
                join(expiredMixedCallKept, invalid == state.expiredRoots.end()
                                               ? Fact{}
                                               : invalid->second);
              }
            }
          }
          // RFC 0003 M6: a method's result that holds borrows only in its
          // elements and names no input relays what the receiver holds. With
          // no other input, nothing else can supply it, so a body that does
          // not show which part it returned still returned from the receiver.
          const std::vector<Root> receiverOnly{{MirPlaceRootKind::This, 0}};
          const bool receiverRelay =
              completeEffects && !effects.returnedOrigins && program &&
              instruction.result && instruction.receiver &&
              instruction.operands.empty() && !instruction.loan &&
              instruction.borrowOrigin == BorrowOriginKind::None &&
              instruction.info.category == ValueCategory::Value &&
              mir_detail::opaqueBorrowResult(*program, instruction.info.type) &&
              [&] {
                // Contents a destructor uses keep their own carrier.
                const auto receiver =
                    operandStorage(body, state, *instruction.receiver);
                if (!receiver || receiver->roots.empty())
                  return false;
                for (const auto &root : receiver->roots) {
                  const auto found = state.roots.find(root);
                  if (found == state.roots.end() || !found->second ||
                      std::any_of(found->second->begin(), found->second->end(),
                                  [&](MirLoanId id) {
                                    const auto *loan = body.findLoan(id);
                                    return !loan || loan->lifecycleBound;
                                  }))
                    return false;
                }
                return true;
              }();
          const auto *returnedOrigins = effects.returnedOrigins
                                            ? &*effects.returnedOrigins
                                        : receiverRelay ? &receiverOnly
                                                        : nullptr;
          if (completeEffects && returnedOrigins) {
            modeledCallReturn = true;
            callReturned = empty();
            expiredCallReturned = empty();
            for (const auto origin : *returnedOrigins) {
              const auto *input = actual(origin);
              Fact held = input ? operandFact(body, state, *input) : Fact{};
              // RFC 0003 M6: a reference formal lends only what its referent
              // holds when the result cannot reach the referent's storage,
              // as `exchange(object, value)` returns what `object` held.
              // The result keeps none of the reference's own access.
              if (const auto index =
                      origin.kind == MirPlaceRootKind::Binding
                          ? mirRetainingParameterIndex(
                                callee->body, callee->parameterTypes,
                                callee->parameterBindings, origin)
                          : std::nullopt;
                  !symbolicSummary && input && held && index &&
                  *index < callee->parameterTypes.size() &&
                  mir_detail::opaqueResultLendsReferentContents(
                      *program, instruction.info.type,
                      callee->parameterTypes[*index]))
                if (const auto referent = operandStorage(body, state, *input);
                    referent && !referent->roots.empty()) {
                  Fact contents = empty();
                  Fact expired = empty();
                  for (const auto &root : referent->roots) {
                    const auto found = state.roots.find(root);
                    const auto invalid = state.expiredRoots.find(root);
                    join(contents,
                         found == state.roots.end() ? Fact{} : found->second);
                    join(expired, invalid == state.expiredRoots.end()
                                      ? Fact{}
                                      : invalid->second);
                  }
                  // A group a destructor uses at its carrier's drop keeps
                  // its own carrier; such contents take the general path.
                  if (contents && expired &&
                      std::none_of(contents->begin(), contents->end(),
                                   [&](MirLoanId id) {
                                     const auto *loan = body.findLoan(id);
                                     return !loan || loan->lifecycleBound;
                                   })) {
                    join(callReturned, contents);
                    join(expiredCallReturned, expired);
                    continue;
                  }
                }
              // The result's own loan protects the receiver it was read from.
              // Where that has no room for a borrow, nothing else is relayed.
              if (!held && !symbolicSummary && input && instruction.loan &&
                  mirPlainSharedDependency(body.findLoan(*instruction.loan)) &&
                  origin.kind == MirPlaceRootKind::This) {
                const auto aliased = operandStorage(body, state, *input);
                const SemanticType *type = &input->type;
                if (type->kind == SemanticType::Reference &&
                    type->arguments.size() == 1)
                  type = &type->arguments.front();
                if (aliased && !aliased->roots.empty() &&
                    std::all_of(aliased->roots.begin(), aliased->roots.end(),
                                [](const auto &root) {
                                  return root.kind == MirPlaceRootKind::This ||
                                         root.kind == MirPlaceRootKind::Binding;
                                }) &&
                    holdsNoBorrow(context, *type))
                  continue;
              }
              join(callReturned, held);
              join(expiredCallReturned,
                   input ? operandFact(body, state, *input, true) : Fact{});
            }
            // A value with no room for a borrow takes none of them with it.
            if (!symbolicSummary && !instruction.loan && callReturned &&
                !callReturned->empty() &&
                instruction.info.category == ValueCategory::Value &&
                holdsNoBorrow(context, instruction.info.type, false, true)) {
              callReturned = empty();
              expiredCallReturned = empty();
            }
            // A returned task holds everything its call's inputs hold, as a
            // Rust future captures every input lifetime: its frame may keep
            // any of them until it finishes, whatever its body shows.
            if (const auto *returned =
                    instruction.info.type.kind == SemanticType::Class
                        ? findMirClassByType(*program, instruction.info.type,
                                             MirClassTypeMatch::First)
                        : nullptr;
                returned && returned->compilerCapability ==
                                CompilerCapabilityTypeKind::AsyncTask) {
              for (const auto &input : instruction.operands) {
                join(callReturned, operandFact(body, state, input));
                join(expiredCallReturned,
                     operandFact(body, state, input, true));
              }
              if (instruction.receiver) {
                join(callReturned,
                     operandFact(body, state, *instruction.receiver));
                join(expiredCallReturned,
                     operandFact(body, state, *instruction.receiver, true));
              }
            }
          }
          if (const auto parameter =
                  mir_detail::MirFunctionSummary::copiedParameter(*callee);
              completeEffects && parameter &&
              *parameter < instruction.operands.size()) {
            const auto &input = instruction.operands[*parameter];
            const MirOperand *copyInput = &input;
            if (input.kind == MirOperandKind::Value) {
              const auto *stage = mir_detail::definitionFor(body, input.value);
              if (stage && stage->kind == MirInstructionKind::CallInput &&
                  stage->callSite == instruction.callSite &&
                  stage->callInputRole == MirCallInputRole::Argument &&
                  stage->callInputIndex == *parameter &&
                  stage->callInputKind == HirCallInputKind::ReadBorrow &&
                  stage->operands.size() == 1 &&
                  stage->operands.front().kind != MirOperandKind::Value)
                copyInput = &stage->operands.front();
            }
            // A staged reference also tracks its storage alias for mutable
            // writes. Opaque receiver storage may have unknown alias contents,
            // while the exact physical loan still carries a checked abstract
            // stored dependency. Recover that loan from its input stage rather
            // than letting the unrelated unknown alias erase its authority.
            // Owner-root contents below are still read from current state.
            const Fact held = operandFact(body, state, *copyInput);
            Fact contents = held ? empty() : Fact{};
            Fact expired = operandFact(body, state, *copyInput, true);
            const auto retain = [&](MirLoanId id) {
              const auto *loan = body.findLoan(id);
              if (!loan || loan->kind != MirLoanKind::Stored ||
                  loan->access != AccessMode::ReadOnly ||
                  loan->lifecycleBound) {
                contents.reset();
                return;
              }
              join(contents, Fact{std::vector<MirLoanId>{id}});
              if (state.unavailable.contains(id))
                join(expired, Fact{std::vector<MirLoanId>{id}});
            };
            if (held)
              for (const auto id : *held) {
                const auto *loan = body.findLoan(id);
                if (!loan) {
                  contents.reset();
                  break;
                }
                if (loan->kind == MirLoanKind::Stored) {
                  retain(id);
                } else if (loan->storedDependency) {
                  retain(loan->storedDependency);
                } else {
                  const auto *source = body.findPlace(loan->source);
                  const auto owner =
                      source && source->root == MirPlaceRootKind::Binding &&
                              source->projections.empty() &&
                              source->type.kind != SemanticType::Reference
                          ? std::as_const(state.roots)
                                .find({source->root, source->binding})
                          : std::as_const(state.roots).end();
                  if (loan->kind != MirLoanKind::CallResult ||
                      owner == state.roots.end() || !owner->second) {
                    contents.reset();
                    break;
                  }
                  for (const auto group : *owner->second)
                    retain(group);
                  const auto unavailable =
                      state.expiredRoots.find(owner->first);
                  if (unavailable != state.expiredRoots.end())
                    join(expired, unavailable->second);
                }
              }
            record(result.copiedCallResults, instruction.id, contents);
            record(result.unavailableCopiedCallResults, instruction.id,
                   expired);
            modeledCallReturn = true;
            callReturned = contents;
            expiredCallReturned = expired;
          }
          // Evaluate all actual sources before any retaining write. Aliasing
          // between actuals must not make one modeled write feed another.
          std::vector<std::tuple<Storage, Fact, Fact>> writes;
          bool mappedWrites = true;
          std::size_t keptEffects = 0;
          for (const auto &effect : effects.effects) {
            // A receiver keeping what it already holds stores nothing new.
            // Its input would be the receiver operand, whose own access
            // loan is not part of the object's contents.
            if (effect.source.kind == MirPlaceRootKind::This &&
                effect.source == effect.destination) {
              ++keptEffects;
              continue;
            }
            const auto *target = actual(effect.destination);
            const auto *input = actual(effect.source);
            record(result.retainingInputs[instruction.id], effect.source,
                   input ? inputFact(*input, false) : Fact{});
            auto destination =
                effect.destination.kind == MirPlaceRootKind::Symbol
                    ? std::optional<Storage>{Storage{{effect.destination},
                                                     false}}
                : target ? operandStorage(body, state, *target)
                         : std::nullopt;
            if (declaredOnly) {
              auto &stores = result.mappedVirtualStores[instruction.id];
              const auto key = std::pair{effect.source, effect.destination};
              const bool mapped =
                  input && destination && !destination->roots.empty();
              if (!stores.try_emplace(key, mapped).second && !mapped)
                stores.at(key) = false;
            }
            // A consuming method that returns its receiver keeps what it
            // stores there in its result: a moved receiver has no storage of
            // its own here, so the store reaches the returned object.
            if (!destination && input && target &&
                effect.destination.kind == MirPlaceRootKind::This &&
                target->kind == MirOperandKind::Value &&
                callee->receiverMutability == ReceiverMutability::Consuming &&
                modeledCallReturn && effects.returnedOrigins &&
                std::find(effects.returnedOrigins->begin(),
                          effects.returnedOrigins->end(),
                          Root{MirPlaceRootKind::This, 0}) !=
                    effects.returnedOrigins->end()) {
              const Fact held = inputFact(*input, false);
              if (!held) {
                checkedCallEffects = false;
                mappedWrites = false;
                continue;
              }
              join(callReturned, held);
              join(expiredCallReturned, inputFact(*input, true));
              continue;
            }
            if (!destination || !input) {
              checkedCallEffects = false;
              mappedWrites = false;
              continue;
            }
            const Fact held = inputFact(*input, false);
            if (!held) {
              checkedCallEffects = false;
              mappedWrites = false;
              continue;
            }
            writes.emplace_back(*destination, held, inputFact(*input, true));
          }
          // Known writes remain retention obligations even when another
          // effect is unknown. They cannot certify the call or its result.
          unmappedWrites =
              !mappedWrites && !hasNoStoreDestination(context, instruction);
          // Forward the interface's retention obligations through a helper
          // without using an override body to infer its result or other
          // effects.
          if (symbolicSummary && declaredOnly && mappedWrites &&
              instruction.receiver &&
              writes.size() + keptEffects == effects.effects.size() &&
              declaresViewSink(*callee, effects)) {
            const auto receiver =
                operandStorage(body, state, *instruction.receiver);
            if (receiver && !receiver->roots.empty() &&
                std::ranges::all_of(receiver->roots, [&](Root root) {
                  return root.kind == MirPlaceRootKind::Binding &&
                         mirCallerStorage(body, root);
                }))
              checkedCallEffects = true;
          }
          applyWrites(writes);
        }
      }
      // A call of a lambda whose results hold at most what its closure and
      // arguments hold returns at most what they hold here. Its body writes
      // nothing outside itself, so the call has no other effect.
      if (instruction.kind == MirInstructionKind::Call && program &&
          !modeledCallReturn && instruction.lambdaTarget &&
          instruction.intrinsic == IntrinsicKind::None &&
          !instruction.rawMemoryAccess)
        if (const auto *callee = program->findLambda(*instruction.lambdaTarget);
            callee &&
            instruction.operands.size() == callee->parameterTypes.size())
          if (const auto relays =
                  closureResult(*callee, *instruction.lambdaTarget, context)) {
            checkedCallEffects = true;
            modeledCallReturn = true;
            callReturned = empty();
            expiredCallReturned = empty();
            if (*relays) {
              // Without the closure operand, what its captures hold is unknown.
              std::vector<const MirOperand *> inputs;
              if (instruction.receiver)
                inputs.push_back(&*instruction.receiver);
              else if (!callee->captureTypes.empty())
                inputs.push_back(nullptr);
              for (const auto &operand : instruction.operands)
                inputs.push_back(&operand);
              // A closure borrowed for the call relays what it holds, not the
              // borrow that reaches it.
              const auto held = [&](const MirOperand *input,
                                    bool expired) -> Fact {
                if (!input)
                  return Fact{};
                if (input == (instruction.receiver ? &*instruction.receiver
                                                   : nullptr) &&
                    input->kind == MirOperandKind::Value)
                  if (const auto *borrow =
                          mir_detail::definitionFor(body, input->value);
                      borrow && borrow->kind == MirInstructionKind::CallInput &&
                      (borrow->callInputKind == HirCallInputKind::ReadBorrow ||
                       borrow->callInputKind ==
                           HirCallInputKind::ReadTemporaryBorrow) &&
                      borrow->operands.size() == 1 &&
                      borrow->operands.front().place)
                    return placeFact(body, state,
                                     borrow->operands.front().place, expired);
                return operandFact(body, state, *input, expired);
              };
              for (const auto *input : inputs) {
                join(callReturned, held(input, false));
                join(expiredCallReturned, held(input, true));
              }
            }
          }
      // Its result stays unknown unless a summary above models it.
      const bool noStoreDestination =
          program && ((!checkedCallEffects &&
                       // A lambda can also write static storage directly or
                       // through a constructor, even with no writable input.
                       !instruction.lambdaTarget &&
                       hasNoStoreDestination(context, instruction)) ||
                      dropsNoStoreDestination(context, body, instruction));
      if (noStoreDestination && instruction.kind == MirInstructionKind::Call)
        checkedCallEffects = true;
      bool assumedEffects = false;
      // RFC 0003 M6: any override may run, as `sink.poll()` selects one.
      const MirFunctionInstance *overridden =
          overrideCall(context, body, instruction);
      // A symbolic summary models a closure call's stores too: they are
      // the enclosing function's own (L-OWN-02 phase 4).
      if (program &&
          (!symbolicSummary || (instruction.kind == MirInstructionKind::Call &&
                                instruction.lambdaTarget)) &&
          ((instruction.kind == MirInstructionKind::Call &&
            (!checkedCallEffects || unmappedWrites)) ||
           instruction.kind == MirInstructionKind::Drop) &&
          !noStoreDestination && instruction.intrinsic == IntrinsicKind::None &&
          !instruction.rawMemoryAccess) {
        OuterTargets targets;
        // Writes already resolved input by input.
        std::optional<std::vector<AssumedWrite>> objectWrites;
        std::vector<MirOperand> inputs;
        std::function<const MirOperand *(Root)> actual;
        std::set<std::size_t> closureCaptures;
        const auto call = [&](const auto *callee) {
          if (!callee ||
              instruction.operands.size() != callee->parameterTypes.size())
            return false;
          inputs = instruction.operands;
          if (instruction.receiver)
            inputs.push_back(*instruction.receiver);
          actual = [&instruction, callee](Root root) -> const MirOperand * {
            if (root.kind == MirPlaceRootKind::This)
              return instruction.receiver ? &*instruction.receiver : nullptr;
            const auto index =
                mirRetainingParameterIndex(callee->body, callee->parameterTypes,
                                           callee->parameterBindings, root);
            return index && *index < instruction.operands.size()
                       ? &instruction.operands[*index]
                       : nullptr;
          };
          return true;
        };
        // RFC 0003 M6: a source callee whose stores stay unknown here, as a
        // recursive one whose summary is still being derived, a constructor's
        // or a lambda's whose own stores are unknown, stores nothing known.
        // That is not "no stores": given `mut` access to an input, it may keep
        // what any input holds wherever any input reaches.
        const auto unknownStores = [&](const auto &callee,
                                       bool receiverMutable) -> OuterTargets {
          const bool lent =
              (receiverMutable && instruction.receiver) ||
              std::any_of(callee.parameterTypes.begin(),
                          callee.parameterTypes.end(),
                          [](const SemanticType &type) {
                            return type.kind == SemanticType::Reference &&
                                   type.referenceAccess == AccessMode::Mutable;
                          });
          if (!lent)
            return std::nullopt;
          return std::vector<Root>{callerReach};
        };
        // RFC 0003 M6: each input keeps its own contents within its own
        // reach, as a virtual call given objects by `mut` reference does.
        // Nullopt when some input's writes cannot be placed. `ownReach`
        // tells whether every input that writes names one of this body's
        // formals or its receiver, so that a caller can map each such write
        // onto the matching argument.
        const auto operandType = [&](const MirOperand &operand) {
          const auto *place = body.findPlace(operand.place);
          return operand.type.kind == SemanticType::Unknown && place
                     ? place->type
                     : operand.type;
        };
        const auto sharedOperand = [](const SemanticType &type) {
          return type.kind == SemanticType::Reference &&
                 type.referenceAccess != AccessMode::Mutable;
        };
        // Whether an input is one of this body's formals, its receiver, or
        // storage reached from exactly one of them (`*this.target`,
        // `c.commands_`): what it holds and reaches then lies within what
        // that formal holds and reaches.
        const auto formalInput = [&](const MirOperand &input) {
          const MirOperand *operand = &input;
          const MirPlace *place = nullptr;
          for (int depth = 0; depth < 12; ++depth) {
            if (operand != nullptr) {
              if (operand->place) {
                place = body.findPlace(operand->place);
                operand = nullptr;
                continue;
              }
              // A reference argument passed on (`args...`) names the loan
              // that borrows it.
              if (operand->kind == MirOperandKind::Loan && operand->loan) {
                const auto *loan = body.findLoan(operand->loan);
                if (loan == nullptr || !loan->additionalDependencies.empty())
                  return false;
                place = body.findPlace(loan->source);
                operand = nullptr;
                continue;
              }
              if (operand->kind != MirOperandKind::Value)
                return false;
              const auto *producer =
                  mir_detail::definitionFor(body, operand->value);
              if (producer == nullptr)
                return false;
              // A method given nothing but its receiver (`this.target->`)
              // returns a reference within that receiver's reach.
              if (producer->kind == MirInstructionKind::Call &&
                  producer->receiver && producer->operands.empty())
                operand = &*producer->receiver;
              else if (producer->operands.size() == 1 &&
                       (producer->kind == MirInstructionKind::Load ||
                        producer->kind == MirInstructionKind::CallInput))
                operand = &producer->operands.front();
              else
                return false;
              continue;
            }
            if (place == nullptr)
              return false;
            switch (place->root) {
            case MirPlaceRootKind::This:
              return true;
            case MirPlaceRootKind::Binding:
              return std::any_of(body.places.begin(), body.places.end(),
                                 [&](const MirPlace &other) {
                                   return other.root ==
                                              MirPlaceRootKind::Binding &&
                                          other.binding == place->binding &&
                                          other.projections.empty() &&
                                          other.initiallyAvailable;
                                 });
            case MirPlaceRootKind::Loan: {
              const auto *loan = body.findLoan(place->loan);
              if (loan == nullptr || !loan->additionalDependencies.empty())
                return false;
              place = body.findPlace(loan->source);
              continue;
            }
            case MirPlaceRootKind::Value: {
              const auto *producer =
                  mir_detail::definitionFor(body, place->value);
              if (producer == nullptr)
                return false;
              if (producer->kind == MirInstructionKind::Call &&
                  producer->receiver && producer->operands.empty())
                operand = &*producer->receiver;
              else if (producer->operands.size() == 1 &&
                       (producer->kind == MirInstructionKind::Load ||
                        producer->kind == MirInstructionKind::CallInput))
                operand = &producer->operands.front();
              else
                return false;
              continue;
            }
            default:
              return false;
            }
          }
          return false;
        };
        bool ownReach = true;
        const auto perInputWrites = [&](bool receiverMutable)
            -> std::optional<std::vector<AssumedWrite>> {
          std::vector<AssumedWrite> each;
          ownReach = true;
          for (const auto &input : inputs) {
            const bool receiver =
                instruction.receiver && &input == &inputs.back();
            const bool writable =
                receiver ? receiverMutable : !sharedOperand(operandType(input));
            const auto found =
                assumedWrites(context, body, state, {callerReach}, {input},
                              actual, nullptr, {}, false, true, writable);
            if (!found)
              return std::nullopt;
            if (!found->empty() && !formalInput(input))
              ownReach = false;
            each.insert(each.end(), found->begin(), found->end());
          }
          return each;
        };
        // RFC 0003 M6: a callee that stores in its caller through calls
        // modelled input by input keeps each argument's contents within that
        // argument's reach.
        const auto takeInputReach = [&](bool receiverMutable) {
          if (!targets)
            return;
          const auto found =
              std::find(targets->begin(), targets->end(), inputReach);
          if (found == targets->end())
            return;
          objectWrites = perInputWrites(receiverMutable);
          if (objectWrites)
            targets->erase(found);
          else
            *found = callerReach;
        };
        if (instruction.kind == MirInstructionKind::Call &&
            instruction.dispatch == CallDispatch::Static &&
            instruction.functionTarget) {
          const auto id = *instruction.functionTarget;
          const auto *callee = program->findFunctionInstance(id);
          if (!program->checkedPackageDefinition(id) && call(callee) &&
              callee->definitionKind == MirDefinitionKind::Source) {
            targets = functionCallTargets(callee, id, context);
            // A recursive call, while its group's targets are still being
            // derived, has not settled: it is unknown, not empty. Other
            // functions' targets that stay unknown keep their earlier
            // treatment (see the PR's remaining issues).
            if (!targets && context.activeStores.contains(id))
              targets = unknownStores(
                  *callee, receiverAllowsMutation(callee->receiverMutability));
          }
          if (targets)
            takeInputReach(receiverAllowsMutation(callee->receiverMutability));
        } else if (overridden && call(overridden)) {
          // Storage a reference in the receiver names. What the receiver
          // keeps in itself it already held. A summary leaves the call
          // unresolved: it cannot name what the receiver reaches.
          objectWrites = perInputWrites(
              receiverAllowsMutation(overridden->receiverMutability));
          unmappedWrites = unmappedWrites || !objectWrites;
        } else if (const auto *declared =
                       instruction.kind == MirInstructionKind::Call &&
                               instruction.dispatch == CallDispatch::Virtual &&
                               instruction.functionTarget &&
                               !instruction.lambdaTarget
                           ? program->findFunctionInstance(
                                 *instruction.functionTarget)
                           : nullptr;
                   declared && declared->declaredStores.empty() &&
                   call(declared)) {
          // RFC 0003 M6: any override may run, and one given an object by
          // `mut` reference (`int poll(mut Bin& b)`) can call that object's
          // own methods. Those keep what the object holds where it reaches,
          // as an override call on it would. The override's own checks
          // reject any other store, since its base declares none, so each
          // input keeps its own contents within its own reach.
          // The model covers a result that can hold no borrow, whatever it
          // owns (`std::string`, `std::vector<int>`, a plain struct). One
          // that can hold a borrow, which could relay what an input holds,
          // leaves the call's writes unknown, as does an input whose writes
          // this model cannot place.
          const bool plainResult =
              !instruction.result ||
              instruction.info.type.kind == SemanticType::Void ||
              holdsNoBorrow(context, instruction.info.type);
          if (std::any_of(
                  instruction.operands.begin(), instruction.operands.end(),
                  [&](const MirOperand &operand) {
                    const auto type = operandType(operand);
                    return type.kind == SemanticType::Reference &&
                           !sharedOperand(type) && type.arguments.size() == 1 &&
                           type.arguments.front().kind == SemanticType::Class;
                  })) {
            auto each = perInputWrites(
                receiverAllowsMutation(declared->receiverMutability));
            if (each && plainResult) {
              objectWrites = std::move(each);
            } else {
              unmappedWrites = true;
            }
          }
        } else if (instruction.kind == MirInstructionKind::Call &&
                   instruction.lambdaTarget) {
          const auto id = *instruction.lambdaTarget;
          const auto *callee = program->findLambda(id);
          if (call(callee)) {
            targets = cachedTargets(callee, id, context.activeLambdaStores,
                                    context.lambdaTargets, context);
            // A recursive closure call, while its targets are still being
            // derived, is unknown. Its receiver holds its captures: it lends
            // `mut` access through one that is a `mut` reference or holds
            // one.
            if (!targets && context.activeLambdaStores.contains(id))
              targets = unknownStores(
                  *callee,
                  std::any_of(
                      callee->body.places.begin(), callee->body.places.end(),
                      [&](const MirPlace &place) {
                        return place.capture &&
                               ((place.type.kind == SemanticType::Reference &&
                                 place.type.referenceAccess ==
                                     AccessMode::Mutable) ||
                                holdsMutableBorrowReach(
                                    context, withoutReference(place.type)));
                      }));
            takeInputReach(true);
            // What a virtual call may keep is no known store of this body: a
            // summary leaves it unresolved, as it does its own virtual calls.
            if (symbolicSummary && targets &&
                std::find(targets->begin(), targets->end(), overrideReach) !=
                    targets->end())
              targets.reset();
            for (const auto &place : callee->body.places)
              if (place.capture && place.root == MirPlaceRootKind::Symbol &&
                  place.symbol != 0)
                closureCaptures.insert(place.symbol);
          }
        } else if (instruction.kind == MirInstructionKind::Drop &&
                   instruction.destination && !instruction.lifecycle.empty()) {
          inputs.push_back({.kind = MirOperandKind::Copy,
                            .place = *instruction.destination});
          actual = [&inputs](Root root) {
            return root.kind == MirPlaceRootKind::This ? &inputs.front()
                                                       : nullptr;
          };
          targets.emplace();
          for (const auto &event : instruction.lifecycle) {
            const auto *obligation = body.findDropObligation(event.source);
            const auto found =
                event.kind == MirLifecycleEventKind::Drop && obligation &&
                        instruction.destination == obligation->place
                    ? cleanupTargets(obligation->dropType, context)
                    : std::nullopt;
            if (!found) {
              targets.reset();
              break;
            }
            targets->insert(targets->end(), found->begin(), found->end());
          }
        }
        const bool virtualStores =
            targets && std::find(targets->begin(), targets->end(),
                                 overrideReach) != targets->end();
        targets = callerTargets(std::move(targets));
        std::vector<std::size_t> unkept;
        if (targets && instruction.functionTarget &&
            instruction.kind == MirInstructionKind::Call &&
            std::find(targets->begin(), targets->end(), callerReach) !=
                targets->end())
          unkept = unkeptParameters(
              *program->findFunctionInstance(*instruction.functionTarget),
              context);
        // RFC 0003 M6: an override's result that names no input, as
        // `std::vector<View<a>> take() mut` in `Take<lifetime a>` does,
        // holds what the receiver holds there, as a static callee's result
        // relays its receiver (`receiverRelay`).
        const bool overrideRelay =
            overridden && !modeledCallReturn && instruction.result &&
            instruction.receiver && instruction.operands.empty() &&
            instruction.borrowOrigin == BorrowOriginKind::None &&
            instruction.info.category == ValueCategory::Value &&
            instruction.info.type.kind != SemanticType::Reference &&
            mir_detail::opaqueBorrowResult(*program, instruction.info.type) &&
            [&] {
              const auto receiver =
                  operandStorage(body, state, *instruction.receiver);
              if (!receiver || receiver->roots.empty())
                return false;
              // Lowering relays only independent shared stored groups of
              // owners that hold no borrow: the receiver then reaches no
              // storage whose contents the result could hold as well.
              const auto reachesNothing = [&](const MirLoan &loan) {
                std::vector<MirPlaceId> sources{loan.source};
                for (const auto &dependency : loan.additionalDependencies)
                  sources.push_back(dependency.source);
                return std::all_of(
                    sources.begin(), sources.end(), [&](MirPlaceId id) {
                      const auto *place = body.findPlace(id);
                      return place && !mirTypeMayHoldDependencies(
                                          withoutReference(place->type), {});
                    });
              };
              for (const auto &root : receiver->roots) {
                const auto found = state.roots.find(root);
                if (found == state.roots.end() || !found->second ||
                    found->second->empty() ||
                    std::any_of(found->second->begin(), found->second->end(),
                                [&](MirLoanId id) {
                                  const auto *loan = body.findLoan(id);
                                  return !loan || loan->lifecycleBound ||
                                         loan->kind != MirLoanKind::Stored ||
                                         loan->access != AccessMode::ReadOnly ||
                                         loan->parent != 0 ||
                                         loan->storedDependency != 0 ||
                                         !reachesNothing(*loan);
                                }))
                  return false;
              }
              return true;
            }();
        const Fact relayed =
            overrideRelay ? operandFact(body, state, *instruction.receiver)
                          : Fact{};
        const Fact expiredRelayed =
            overrideRelay
                ? operandFact(body, state, *instruction.receiver, true)
                : Fact{};
        auto writes =
            targets ? assumedWrites(context, body, state, *targets, inputs,
                                    actual, &closureCaptures, unkept,
                                    instruction.functionTarget.has_value())
                    : std::nullopt;
        if (objectWrites && (writes || !targets)) {
          if (!writes)
            writes.emplace();
          ownReach =
              ownReach && std::none_of(writes->begin(), writes->end(),
                                       [](const AssumedWrite &write) {
                                         return write.root == callerReach;
                                       });
          writes->insert(writes->end(), objectWrites->begin(),
                         objectWrites->end());
        }
        if (objectWrites && ownReach)
          result.ownReachSites.push_back(instruction.id);
        else if (objectWrites || virtualStores)
          result.overrideReachSites.push_back(instruction.id);
        if (writes) {
          assumedEffects = true;
          if (instruction.kind == MirInstructionKind::Call)
            checkedCallEffects = true;
          if (overrideRelay && relayed && expiredRelayed) {
            modeledCallReturn = true;
            callReturned = relayed;
            expiredCallReturned = expiredRelayed;
          }
          applyAssumed(*writes);
        } else if (targets && !targets->empty()) {
          // The callee writes outside itself, but what it writes there is
          // not known here: its effects are incomplete, for the checks that
          // answer for unresolved stores.
          unmappedWrites = true;
        }
      }
      if (unmappedWrites && !assumedEffects)
        incompleteEffects();
      if (observeLoanUses) {
        if (instruction.destination &&
            (instruction.kind == MirInstructionKind::Assign ||
             instruction.kind == MirInstructionKind::Initialize)) {
          const auto *destination = body.findPlace(*instruction.destination);
          if (destination &&
              (destination->root == MirPlaceRootKind::Loan ||
               std::any_of(destination->projections.begin(),
                           destination->projections.end(),
                           [](const auto &part) {
                             return part.kind == MirProjectionKind::Dereference;
                           })))
          // A write through an alias must keep the access loan alive too.
          // Exact replacement of a direct local does not read its old value.
          {
            const MirOperand access{.kind = MirOperandKind::Copy,
                                    .place = *instruction.destination};
            join(read, knownRead(access));
            join(expiredRead, operandRead(body, state, access, true));
          }
        }
        if (instruction.destination &&
            (instruction.kind == MirInstructionKind::Drop ||
             instruction.kind == MirInstructionKind::CleanupBeforeAssign)) {
          const MirOperand access{.kind = MirOperandKind::Copy,
                                  .place = *instruction.destination};
          join(read, knownRead(access));
          join(expiredRead, operandRead(body, state, access, true));
        }
        if (instruction.loan &&
            (instruction.kind == MirInstructionKind::ActivateBorrow ||
             instruction.kind == MirInstructionKind::ParkRangeCursor ||
             instruction.kind == MirInstructionKind::RestoreRangeCursor))
          join(read, operandFact(body, state,
                                 {.kind = MirOperandKind::Loan,
                                  .loan = *instruction.loan}));
        record(result.reads, instruction.id, read);
      }
      if (!read && !symbolicSummary &&
          std::any_of(body.loans.begin(), body.loans.end(),
                      [&](const MirLoan &loan) {
                        return !loan.entry && state.ended.contains(loan.id);
                      })) {
        // Data reached through a raw dereference is the unsafe code's
        // obligation, as in Rust: the borrow check does not track it.
        const auto rawReached = [&](const auto &self, const MirOperand &operand,
                                    std::size_t depth) -> bool {
          if (depth == 0)
            return false;
          const auto placeRaw = [&](MirPlaceId id, std::size_t limit) {
            for (std::size_t step = 0; step < limit; ++step) {
              const auto *place = body.findPlace(id);
              if (!place)
                return false;
              if (std::any_of(place->projections.begin(),
                              place->projections.end(), [](const auto &part) {
                                return part.kind ==
                                       MirProjectionKind::RawDereference;
                              }))
                return true;
              if (place->root != MirPlaceRootKind::Loan)
                return false;
              const auto *loan = body.findLoan(place->loan);
              if (!loan)
                return false;
              id = loan->source;
            }
            return false;
          };
          if (operand.place && placeRaw(operand.place, depth))
            return true;
          // Storage the caller supplied through a parameter reference holds
          // what the caller answers for; this body's borrows stored there
          // are rejected where they are stored.
          if (operand.place)
            if (const auto *place = body.findPlace(operand.place);
                place && place->root == MirPlaceRootKind::Binding &&
                !place->projections.empty() &&
                place->projections.front().kind ==
                    MirProjectionKind::Dereference &&
                mirCallerStorage(body, {place->root, place->binding}))
              return true;
          // A reference binding a raw dereference initialized.
          if (operand.place)
            if (const auto *place = body.findPlace(operand.place);
                place && place->root == MirPlaceRootKind::Binding)
              for (const auto &block : body.blocks)
                for (const auto &init : block.instructions) {
                  if (init.kind != MirInstructionKind::Initialize ||
                      !init.destination || init.operands.size() != 1)
                    continue;
                  const auto *target = body.findPlace(*init.destination);
                  if (target && target->root == MirPlaceRootKind::Binding &&
                      target->binding == place->binding &&
                      target->projections.empty() &&
                      target->type.kind == SemanticType::Reference &&
                      self(self, init.operands.front(), depth - 1))
                    return true;
                }
          if (operand.kind == MirOperandKind::Loan)
            if (const auto *loan = body.findLoan(operand.loan))
              return placeRaw(loan->source, depth);
          if (operand.kind == MirOperandKind::Value)
            if (const auto *producer =
                    mir_detail::definitionFor(body, operand.value);
                producer && producer->operands.size() == 1 &&
                (producer->kind == MirInstructionKind::Load ||
                 producer->kind == MirInstructionKind::CallInput))
              return self(self, producer->operands.front(), depth - 1);
          return false;
        };
        // A value that can hold a borrow, read while its loans are unknown
        // after a borrow of this body ended, is rejected: the borrow check
        // cannot prove it outlives that end. A reference is judged by its
        // referent, as its own loan is checked where it is used.
        // A task's borrows are its Stored loans, which lowering gives it
        // from what it was started with and which liveness checks: its
        // carried contents add nothing to check here.
        const auto task = [&](const SemanticType &type) {
          const auto *record =
              type.kind == SemanticType::Class
                  ? findMirClassByType(*context.program, type,
                                       MirClassTypeMatch::First)
                  : nullptr;
          return record && (record->compilerCapability ==
                                CompilerCapabilityTypeKind::AsyncTask ||
                            record->compilerCapability ==
                                CompilerCapabilityTypeKind::AsyncTaskGroup);
        };
        const auto unknown = [&](const MirOperand &operand) {
          if (rawReached(rawReached, operand, 8) ||
              (context.program && task(withoutReference(operand.type))))
            return false;
          if (!context.program || operandFact(body, state, operand))
            return false;
          bool usesClassInventory = false;
          if (!holdsNoBorrow(context, withoutReference(operand.type), false,
                             operand.type.kind != SemanticType::Reference,
                             &usesClassInventory))
            return true;
          result.requiresClassInventory |= usesClassInventory;
          return false;
        };
        const bool readsUnknown =
            std::any_of(instruction.operands.begin(),
                        instruction.operands.end(), unknown) ||
            (instruction.receiver && unknown(*instruction.receiver)) ||
            (instruction.destination &&
             mirCleanupObservesContents(program, body, instruction) && [&] {
               const auto *place = body.findPlace(*instruction.destination);
               return place && unknown({.kind = MirOperandKind::Copy,
                                        .place = place->id,
                                        .type = place->type});
             }());
        if (readsUnknown &&
            (result.unknownReadsAfterEnd.empty() ||
             result.unknownReadsAfterEnd.back() != instruction.id)) {
          result.unknownReadsAfterEnd.push_back(instruction.id);
        }
      }
      if (observeLoanUses) {
        if (instruction.kind == MirInstructionKind::CallInput &&
            instruction.operands.size() == 1 &&
            (instruction.operands.front().kind == MirOperandKind::BorrowRead ||
             instruction.operands.front().kind == MirOperandKind::Loan)) {
          const auto path = instruction.operands.front().place;
          std::map<Root, Fact> passed;
          if (referenceFieldContents(body, state, path, false, &passed) &&
              referenceFieldContents(body, state, path, true) == empty())
            result.referencePaths.insert_or_assign(instruction.id,
                                                   std::move(passed));
          else
            result.referencePaths.erase(instruction.id);
        }
        record(result.unavailableReads, instruction.id, expiredRead);
        result.complete = result.complete && ownLoans(read).has_value();
      }
      Fact produced = producedInputs;
      Fact expiredProduced = expiredInputs;
      // Numerical bookkeeping can read/write memory without publishing a
      // checked reference or view. Preserve its raw-memory and liveness
      // effects; only the independent retention summary can be precise.
      const auto *scalarDestination =
          instruction.destination ? body.findPlace(*instruction.destination)
                                  : nullptr;
      const bool scalarStore =
          scalarDestination &&
          isPassiveScalarValueType(scalarDestination->type) &&
          (instruction.kind == MirInstructionKind::Initialize ||
           instruction.kind == MirInstructionKind::Assign ||
           instruction.kind == MirInstructionKind::Modify) &&
          instruction.operands.size() == 1 &&
          instruction.operands.front().type == scalarDestination->type &&
          !instruction.functionTarget && !instruction.constructorTarget &&
          !instruction.receiver && instruction.lifecycle.empty() &&
          !instruction.elementCleanup && !instruction.replacementCleanup &&
          !intrinsicEffects.invokesUserCode && !intrinsicEffects.invokesRuntime;
      const bool scalarRead = instruction.kind == MirInstructionKind::Load &&
                              isPassiveScalarValueType(instruction.info.type) &&
                              !intrinsicEffects.writesPlace &&
                              !intrinsicEffects.writesUnknownMemory &&
                              !intrinsicEffects.invokesUserCode &&
                              !intrinsicEffects.invokesRuntime;
      // Copying a checked referent can inherit its producer's unsafe-call
      // marker without calling it again. The copy reads contents but cannot
      // publish them into another storage root. Its dependency provenance and
      // permission remain separate checks; raw/foreign loads stay conservative.
      const auto *copiedPlace =
          instruction.operands.size() == 1 &&
                  instruction.operands.front().kind == MirOperandKind::Copy
              ? body.findPlace(instruction.operands.front().place)
              : nullptr;
      const bool nonRetainingCheckedLoad =
          instruction.kind == MirInstructionKind::Load && copiedPlace &&
          !copiedPlace->foreignStorage && !instruction.rawMemoryAccess &&
          !instruction.destination && !instruction.receiver &&
          instruction.lifecycle.empty() &&
          std::none_of(
              copiedPlace->projections.begin(), copiedPlace->projections.end(),
              [](const auto &projection) {
                return projection.kind == MirProjectionKind::RawIndex ||
                       projection.kind == MirProjectionKind::RawDereference;
              }) &&
          !intrinsicEffects.writesPlace &&
          !intrinsicEffects.writesUnknownMemory &&
          !intrinsicEffects.invokesUserCode &&
          !intrinsicEffects.invokesRuntime && !intrinsicEffects.allocates &&
          !intrinsicEffects.dropsValue && !intrinsicEffects.maySynchronize;
      const bool scalarMemoryAccess = scalarStore || scalarRead;
      // A base initializer runs the base constructor on the base subobject:
      // what that constructor keeps of its parameters reaches the subobject
      // (this object) or a global, as at a construction (L-OWN-02 phase 4).
      const bool modeledBase = [&] {
        if (instruction.kind != MirInstructionKind::InitializeBase ||
            !program || !instruction.destination)
          return false;
        // A generated default base constructor with no initializer schedule
        // has no body and no inputs: it stores nothing anywhere. Its exact
        // nominal policy proves no schedule was omitted, as for a generated
        // default construction. A scheduled one has a constructor target.
        if (!instruction.constructorTarget) {
          const auto *place = body.findPlace(*instruction.destination);
          const auto *base = place
                                 ? findMirClassByType(*program, place->type,
                                                      MirClassTypeMatch::Unique)
                                 : nullptr;
          return base && instruction.operands.empty() &&
                 instruction.parameterTypes.empty() &&
                 base->defaultConstructor == SpecialMemberStatus::Generated &&
                 !base->generatedDefaultRequiresSchedule;
        }
        const auto *base =
            program->findConstructorInstance(*instruction.constructorTarget);
        const auto destination = storage(body, state, *instruction.destination);
        return base && destination && modelConstructor(*base, &*destination);
      }();
      if (instruction.rawMemoryAccess ||
          instruction.kind == MirInstructionKind::CallBody ||
          (instruction.kind == MirInstructionKind::InitializeBase &&
           !modeledBase) ||
          instruction.kind == MirInstructionKind::AllocateObject ||
          instruction.kind == MirInstructionKind::Modify ||
          instruction.kind == MirInstructionKind::EnsureThreadLocal ||
          instruction.kind == MirInstructionKind::DrainThreadLocals ||
          instruction.kind == MirInstructionKind::BeginThreadLocals ||
          instruction.kind == MirInstructionKind::RetireProgramStorage) {
        result.complete = false;
        if (!scalarMemoryAccess)
          incompleteEffects();
      }
      // Reconstruct each exact cleanup recipe. Source destructors must prove
      // that their executable writes stay in the dying receiver or private
      // locals. Polymorphic owner cleanup must prove the same of every
      // complete object it may select; unknown cleanup remains conservative.
      // This is a retention fact, not permission to remove cleanup or loans.
      const bool nonRetainingCleanup = [&] {
        if (!program || instruction.kind != MirInstructionKind::Drop)
          return false;
        if (instruction.lifecycle.empty())
          return false;
        for (const auto &event : instruction.lifecycle) {
          const auto *obligation = body.findDropObligation(event.source);
          if (event.kind != MirLifecycleEventKind::Drop || !obligation ||
              instruction.destination != obligation->place)
            return false;
          const auto &recipe = uniqueCleanupType(obligation->dropType.type);
          const MirDropType *exact = recipe ? &*recipe : nullptr;
          // The active-cleanup query intentionally has no recipe for a
          // passive ordinary class. Its complete recipe is just its exact
          // nominal identity, with no destructor or active subobjects.
          if (!exact && obligation->dropType.classInstance) {
            const auto *owner =
                program->findClassInstance(*obligation->dropType.classInstance);
            if (owner && owner->type == obligation->dropType.type &&
                owner->compilerCapability == CompilerCapabilityTypeKind::None &&
                !owner->requiresActiveCleanup && !owner->destructor &&
                owner->destructorStatus == SpecialMemberStatus::Generated &&
                obligation->dropType == MirDropType{.type = owner->type,
                                                    .classInstance = owner->id})
              exact = &obligation->dropType;
          }
          if (!exact || *exact != obligation->dropType)
            return false;
          if (!privateCleanupEffects(*exact, context))
            return false;
        }
        return true;
      }();
      const bool nonRetainingReplacement = [&] {
        if (!program ||
            instruction.kind != MirInstructionKind::CleanupBeforeAssign ||
            !instruction.destination || !instruction.replacementPair ||
            instruction.result || instruction.receiver ||
            !instruction.operands.empty() || instruction.functionTarget ||
            instruction.constructorTarget ||
            instruction.intrinsic != IntrinsicKind::None ||
            instruction.rawMemoryAccess)
          return false;
        const auto *place = body.findPlace(*instruction.destination);
        if (!place)
          return false;
        const auto &exact = uniqueCleanupType(place->type);
        if (!exact || instruction.replacementCleanup != exact ||
            !privateCleanupEffects(*exact, context))
          return false;
        // Retention precision never supplies the success-only execution
        // contract: program verification still checks pairing and CFG order.
        for (const auto &candidateBlock : body.blocks)
          for (const auto &commit : candidateBlock.instructions)
            if (commit.id == instruction.replacementPair)
              return commit.kind == MirInstructionKind::Assign &&
                     commit.replacementPair == instruction.id &&
                     commit.destination == instruction.destination &&
                     commit.hirValue == instruction.hirValue;
        return false;
      }();
      // Construction publishes its input dependencies through the result's
      // independently checked loan. It need not invalidate the surrounding
      // retaining summary when its executable body only writes the fresh
      // receiver or private local storage. Reference-formal/global/raw writes
      // and unknown nested invocations remain unsupported here.
      const bool localConstruction = [&] {
        if (!program || instruction.kind != MirInstructionKind::Construct)
          return false;
        // Generated default construction has no input contents to publish and
        // no source body. Require both its exact producer shape and the
        // nominal policy proving that no initializer schedule was omitted.
        if (mir_detail::generatedDefaultConstruction(instruction)) {
          for (const auto &owner : program->classInstances())
            if (owner.type == instruction.info.type)
              return owner.defaultConstructor ==
                         SpecialMemberStatus::Generated &&
                     !owner.generatedDefaultRequiresSchedule;
          return false;
        }
        if (!instruction.constructorTarget)
          return false;
        const auto *constructor =
            program->findConstructorInstance(*instruction.constructorTarget);
        if (!constructor)
          return false;
        return localConstructor(*constructor, context);
      }();
      const auto *sourceConstructor =
          program && instruction.kind == MirInstructionKind::Construct &&
                  instruction.constructorTarget && !localConstruction
              ? program->findConstructorInstance(*instruction.constructorTarget)
              : nullptr;
      const bool modeledConstruction =
          sourceConstructor && modelConstructor(*sourceConstructor, nullptr);
      // Reading a constructor input does not make the fresh object's fields
      // retain it. Reconstruct the actual receiver publications, just as a
      // source call's result uses its checked return relation. Represented
      // borrowed constructions keep their independently verified loan below.
      if (instruction.kind == MirInstructionKind::Construct &&
          !instruction.loan) {
        // An incomplete construction summary is unknown, not evidence that
        // every input is retained. Preserve that distinction just as for a
        // call without a represented result loan.
        produced = Fact{};
        expiredProduced = Fact{};
        if (mir_detail::generatedDefaultConstruction(instruction)) {
          if (localConstruction) {
            produced = empty();
            expiredProduced = empty();
          }
        } else if (const auto *constructor =
                       program && instruction.constructorTarget
                           ? program->findConstructorInstance(
                                 *instruction.constructorTarget)
                           : nullptr) {
          // A constructor can also write elsewhere, which its completeness
          // below still answers for.
          const auto construction =
              deriveConstructorEffects(*constructor, context);
          if (construction.complete && instruction.operands.size() ==
                                           constructor->parameterTypes.size()) {
            produced = empty();
            expiredProduced = empty();
            for (const auto &effect : construction.effects) {
              // A fresh object's self-reference is not an external supplier.
              if (effect.destination.kind != MirPlaceRootKind::This ||
                  effect.source.kind == MirPlaceRootKind::This)
                continue;
              const auto index = mirRetainingParameterIndex(
                  constructor->body, constructor->parameterTypes,
                  constructor->parameterBindings, effect.source);
              if (!index || *index >= instruction.operands.size()) {
                produced.reset();
                expiredProduced.reset();
                break;
              }
              join(produced,
                   operandFact(body, state, instruction.operands[*index]));
              join(
                  expiredProduced,
                  operandFact(body, state, instruction.operands[*index], true));
            }
          }
        }
      }
      // Unknown calls can mutate a receiver, reference argument or global.
      // An unsafe-call marker is a validity obligation, not an additional
      // unmodeled write when the source call has a complete retaining summary.
      // Lifecycle markers inherit that source marker but only schedule typed
      // ownership bookkeeping; actual destructor calls remain Drop/Call.
      if ((instruction.kind == MirInstructionKind::Call &&
           !checkedCallEffects) ||
          (instruction.kind == MirInstructionKind::Construct &&
           !localConstruction && !modeledConstruction && !noStoreDestination) ||
          (instruction.kind == MirInstructionKind::Drop &&
           !nonRetainingCleanup && !noStoreDestination && !assumedEffects) ||
          (instruction.kind == MirInstructionKind::CleanupBeforeAssign &&
           !nonRetainingReplacement) ||
          instruction.kind == MirInstructionKind::Count ||
          (instruction.unsafeOperation != UnsafeOperationKind::None &&
           !nonRetainingIntrinsic && !nonRetainingUnsafeCompute &&
           !nonRetainingReferenceBookkeeping && !nonRetainingCheckedLoad &&
           !(instruction.kind == MirInstructionKind::Call &&
             checkedCallEffects) &&
           !localConstruction && !modeledConstruction && !nonRetainingCleanup &&
           !noStoreDestination &&
           !(assumedEffects && instruction.kind == MirInstructionKind::Drop) &&
           !nonRetainingReplacement && !scalarMemoryAccess &&
           instruction.kind != MirInstructionKind::Lifecycle &&
           !ownedInitialization && !ownedRelocation))
        incompleteEffects();
      if (observeLoanUses &&
          std::find(result.incompleteEffectInstructions.begin(),
                    result.incompleteEffectInstructions.end(),
                    instruction.id) !=
              result.incompleteEffectInstructions.end()) {
        auto &inputs = result.unresolvedInputs[instruction.id];
        std::size_t index = 0;
        const auto supply = [&](const MirOperand &operand) {
          Fact held = empty();
          Fact access = empty();
          std::optional<std::vector<Root>> roots;
          const auto from = operand.kind == MirOperandKind::Copy ||
                                    operand.kind == MirOperandKind::Move
                                ? std::nullopt
                                : operandStorage(body, state, operand);
          const bool reference = from ||
                                 operand.type.kind == SemanticType::Reference ||
                                 operand.kind == MirOperandKind::Loan ||
                                 operand.kind == MirOperandKind::BorrowRead ||
                                 operand.kind == MirOperandKind::BorrowWrite;
          if (from)
            roots = from->roots;
          // Even storage that holds no borrow lends one of itself.
          if (reference || !cannotCarry(operand))
            access = operandRead(body, state, operand);
          if (!cannotCarry(operand)) {
            if (!reference) {
              held = operandFact(body, state, operand);
            } else if (roots) {
              for (const auto &root : *roots) {
                const auto found = std::as_const(state.roots).find(root);
                join(held, found == state.roots.end() ? Fact{} : found->second);
              }
            } else {
              held = Fact{};
            }
          }
          if (index == inputs.size())
            inputs.push_back({held, access, roots, reference});
          else if (roots && inputs[index].storage)
            inputs[index].storage->insert(inputs[index].storage->end(),
                                          roots->begin(), roots->end());
          else
            inputs[index].storage.reset();
          join(inputs[index].held, held);
          join(inputs[index].access, access);
          ++index;
        };
        for (const auto &operand : instruction.operands)
          supply(operand);
        if (instruction.receiver)
          supply(*instruction.receiver);
      }
      if (instruction.kind == MirInstructionKind::Call && instruction.loan) {
        const auto *resultLoan = body.findLoan(*instruction.loan);
        const auto source =
            resultLoan && resultLoan->kind == MirLoanKind::CallResult
                ? storage(body, state, resultLoan->source)
                : std::nullopt;
        Fact contents;
        Fact expiredContents;
        if (checkedCallEffects && source) {
          contents = empty();
          expiredContents = empty();
          for (const auto &root : source->roots) {
            const auto held = state.roots.find(root);
            const auto expired = state.expiredRoots.find(root);
            join(contents, held == state.roots.end() ? Fact{} : held->second);
            join(expiredContents, expired == state.expiredRoots.end()
                                      ? Fact{}
                                      : expired->second);
          }
        }
        record(result.resultSourceContents, instruction.id, contents);
        if (contents)
          std::erase(*contents, callerContents);
        record(result.resultOwnContents, instruction.id, contents);
        record(result.unavailableResultSourceContents, instruction.id,
               expiredContents);
      }
      if (instruction.loan &&
          (instruction.kind == MirInstructionKind::Borrow ||
           instruction.kind == MirInstructionKind::Call ||
           instruction.kind == MirInstructionKind::Construct ||
           instruction.kind == MirInstructionKind::CallInput ||
           (instruction.kind == MirInstructionKind::Compute &&
            (instruction.operation == MirOperation::Closure ||
             instruction.operation == MirOperation::PayloadConstruct)))) {
        produced = body.findLoan(*instruction.loan)
                       ? Fact{std::vector<MirLoanId>{*instruction.loan}}
                       : Fact{};
        expiredProduced = produced ? empty() : Fact{};
        // RFC 0003 M6: an object that stores a reference and also keeps an
        // input where no stored reference path describes it, as a vector of
        // views beside a reference field, holds that input's contents beside
        // the loan its reference field names.
        if (instruction.kind == MirInstructionKind::Construct && produced &&
            body.findLoan(*instruction.loan)->kind == MirLoanKind::Stored &&
            program && instruction.constructorTarget &&
            mir_detail::storedAndOpaqueBorrows(*program, instruction.info.type))
          if (const auto *constructor = program->findConstructorInstance(
                  *instruction.constructorTarget);
              constructor && instruction.operands.size() ==
                                 constructor->parameterTypes.size()) {
            const auto construction =
                deriveConstructorEffects(*constructor, context);
            Fact kept = empty();
            Fact expiredKept = empty();
            for (const auto &effect : construction.effects) {
              if (effect.destination.kind != MirPlaceRootKind::This ||
                  effect.source.kind == MirPlaceRootKind::This)
                continue;
              const auto index = mirRetainingParameterIndex(
                  constructor->body, constructor->parameterTypes,
                  constructor->parameterBindings, effect.source);
              if (!index || *index >= instruction.operands.size())
                continue;
              // A reference input's referent may have its contents copied
              // into the object (`held(src.clone())`): the object holds what
              // that referent holds, as lowering records.
              if (const SemanticType &formal =
                      constructor->parameterTypes[*index];
                  formal.kind == SemanticType::Reference) {
                if (formal.arguments.size() != 1 ||
                    !mirTypeMayHoldDependencies(formal.arguments.front(),
                                                SemanticTypeTraits{}))
                  continue;
                const auto referent =
                    operandStorage(body, state, instruction.operands[*index]);
                if (!referent)
                  continue;
                for (const auto &root : referent->roots) {
                  const auto found = state.roots.find(root);
                  const auto invalid = state.expiredRoots.find(root);
                  join(kept,
                       found == state.roots.end() ? Fact{} : found->second);
                  join(expiredKept, invalid == state.expiredRoots.end()
                                        ? Fact{}
                                        : invalid->second);
                }
                continue;
              }
              join(kept,
                   operandFact(body, state, instruction.operands[*index]));
              join(
                  expiredKept,
                  operandFact(body, state, instruction.operands[*index], true));
            }
            // Lowering keeps only plain stored groups there, all or none.
            if (kept && expiredKept &&
                std::all_of(kept->begin(), kept->end(), [&](MirLoanId id) {
                  const auto *held = body.findLoan(id);
                  return held && held->kind == MirLoanKind::Stored &&
                         !held->lifecycleBound;
                })) {
              join(produced, kept);
              join(expiredProduced, expiredKept);
            }
          }
        if (instruction.kind == MirInstructionKind::Call && produced &&
            body.findLoan(*instruction.loan)->kind == MirLoanKind::Stored &&
            mixedCallKept && expiredMixedCallKept &&
            std::all_of(mixedCallKept->begin(), mixedCallKept->end(),
                        [&](MirLoanId id) {
                          const auto *held = body.findLoan(id);
                          return held && held->kind == MirLoanKind::Stored &&
                                 !held->lifecycleBound;
                        })) {
          join(produced, mixedCallKept);
          join(expiredProduced, expiredMixedCallKept);
        }
        // A closure's own loan names what it borrows and the carriers it
        // captured, but not the owners of text it captured by value, alone or
        // in an object.
        if (instruction.operation == MirOperation::Closure)
          for (std::size_t index = 0; index < instruction.operands.size();
               ++index)
            if (const auto &operand = instruction.operands[index];
                index < instruction.closureCaptureModes.size() &&
                !isBorrowingCapture(instruction.closureCaptureModes[index]) &&
                operand.type.kind != SemanticType::Reference &&
                (!program || mayStoreBorrow(context, operand.type, true))) {
              // The closure's loan borrows what a captured carrier borrows, for
              // as long as the closure lives. The carrier's own loan then ends
              // with the carrier.
              auto captured = operandFact(body, state, operand);
              const auto *own = body.findLoan(*instruction.loan);
              if (captured && own)
                std::erase_if(*captured, [&](MirLoanId id) {
                  const auto *moved = body.findLoan(id);
                  const auto borrows = [&](MirPlaceId source,
                                           AccessMode access) {
                    const auto covers = [&](const auto &held) {
                      return held.source == source &&
                             (held.access == access ||
                              held.access == AccessMode::Mutable);
                    };
                    return covers(*own) ||
                           std::any_of(own->additionalDependencies.begin(),
                                       own->additionalDependencies.end(),
                                       covers);
                  };
                  return moved && moved->kind == MirLoanKind::Stored &&
                         !moved->entry && !moved->parent &&
                         !moved->storedDependency &&
                         borrows(moved->source, moved->access) &&
                         std::all_of(moved->additionalDependencies.begin(),
                                     moved->additionalDependencies.end(),
                                     [&](const auto &dependency) {
                                       return !dependency.parent &&
                                              borrows(dependency.source,
                                                      dependency.access);
                                     });
                });
              join(produced, captured);
              join(expiredProduced, operandFact(body, state, operand, true));
            }
        // A constructor taking a shared carrier by value can relay that
        // argument's stored reference. Its fresh loan names the parameter
        // slot, but the referent belongs to the caller. Preserve the exact
        // entry group in both concrete flow and the retaining-store summary.
        // A reference argument could instead borrow the slot itself.
        if (instruction.kind == MirInstructionKind::Construct &&
            instruction.borrowOrigin == BorrowOriginKind::Argument &&
            (instruction.borrowArguments.empty() ||
             (instruction.borrowArguments.size() == 1 &&
              instruction.borrowArguments.front() ==
                  instruction.borrowArgument)) &&
            instruction.borrowArgument < instruction.operands.size()) {
          const auto &input = instruction.operands[instruction.borrowArgument];
          const auto *fresh = body.findLoan(*instruction.loan);
          const auto *source = fresh ? body.findPlace(fresh->source) : nullptr;
          if (source && source->root == MirPlaceRootKind::Binding &&
              source->initiallyAvailable && source->projections.empty() &&
              !source->capture && source->type == input.type &&
              input.type.kind == SemanticType::Class &&
              mirPlainSharedDependency(fresh) && fresh->carriers.empty() &&
              fresh->additionalDependencies.empty() &&
              fresh->conditions.empty() && !fresh->storedField &&
              !fresh->referenceSelection) {
            const auto held = operandFact(body, state, input);
            const auto *entry = held && held->size() == 1
                                    ? body.findLoan(held->front())
                                    : nullptr;
            if (entry && entry->entry && entry->kind == MirLoanKind::Stored &&
                entry->source == fresh->source && entry->conditions.empty() &&
                !entry->parent && !entry->storedDependency &&
                !entry->referenceSelection &&
                entry->access == AccessMode::ReadOnly &&
                entry->additionalDependencies.empty() &&
                !state.unavailable.contains(entry->id) &&
                operandFact(body, state, input, true) == empty())
              produced = held;
          }
        }
        // Copy construction of a shared carrier (`Carrier copy{source};`)
        // stages a transient Stored loan for the same owners, while the copy
        // joins the source's own group. The copy holds what the source holds;
        // the transient loan ends with the initialization. Accept the source's
        // groups only when each states exactly the transient loan's owners.
        if (!symbolicSummary &&
            instruction.kind == MirInstructionKind::Construct &&
            instruction.operands.size() == 1 &&
            instruction.operands.front().kind == MirOperandKind::BorrowRead &&
            instruction.operands.front().type.kind == SemanticType::Reference &&
            instruction.operands.front().type.referenceAccess ==
                AccessMode::ReadOnly &&
            instruction.operands.front().type.arguments.size() == 1 &&
            instruction.operands.front().type.arguments.front() ==
                instruction.info.type) {
          const auto *fresh = body.findLoan(*instruction.loan);
          const Fact copiedContents =
              operandFact(body, state, instruction.operands.front());
          const Fact expiredCopied =
              operandFact(body, state, instruction.operands.front(), true);
          // A compact group names no field; it is the carrier's sole
          // stored-reference path, which the copy's loan may spell out.
          const auto solePath =
              program ? soleReferencePath(*program, instruction.info.type)
                      : std::nullopt;
          const auto sameFields = [&](const std::vector<SymbolId> &fields) {
            if (fields == fresh->designatedFields)
              return true;
            return solePath &&
                   ((fields.empty() && fresh->designatedFields == *solePath) ||
                    (fresh->designatedFields.empty() && fields == *solePath));
          };
          const auto sameOwners = [&](MirLoanId id) {
            const auto *held = body.findLoan(id);
            return held && held != fresh && held->kind == MirLoanKind::Stored &&
                   !held->escapes && !held->lifecycleBound && !held->twoPhase &&
                   held->access == fresh->access &&
                   !state.unavailable.contains(id) &&
                   held->source == fresh->source &&
                   // A group reborrowed through a reference binding protects
                   // the same owner as a direct copy loan, and its parent too.
                   (held->parent == fresh->parent || fresh->parent == 0) &&
                   held->storedDependency == fresh->storedDependency &&
                   sameFields(held->designatedFields) &&
                   held->conditions == fresh->conditions &&
                   held->additionalDependencies ==
                       fresh->additionalDependencies;
          };
          if (fresh && fresh->kind == MirLoanKind::Stored &&
              fresh->carriers.empty() && !fresh->escapes &&
              !fresh->lifecycleBound && copiedContents &&
              !copiedContents->empty() && expiredCopied &&
              expiredCopied->empty() &&
              std::all_of(copiedContents->begin(), copiedContents->end(),
                          sameOwners)) {
            produced = copiedContents;
            expiredProduced = empty();
          }
        }
        // A source-call result loan can name a direct caller binding without
        // a parent-loan edge. In the private symbolic summary, reconstruct
        // by-value contents through the proved callee return relation instead
        // of mistaking that fresh loan ID for a new external origin. Concrete
        // flow keeps the actual result loan and its lifetime checks intact.
        if (symbolicSummary && instruction.kind == MirInstructionKind::Call &&
            instruction.result &&
            instruction.info.type.kind != SemanticType::Reference &&
            checkedCallEffects && modeledCallReturn) {
          produced = callReturned;
          expiredProduced = expiredCallReturned;
        } else if (!symbolicSummary &&
                   instruction.kind == MirInstructionKind::Call &&
                   instruction.result &&
                   instruction.info.category == ValueCategory::Value &&
                   instruction.info.type.kind != SemanticType::Reference &&
                   checkedCallEffects && modeledCallReturn) {
          // A returned carrier's physical loan does not replace the contents
          // that its checked return summary relays. Keep both: adapters may
          // borrow container storage while copied elements still depend on
          // owners stored inside that container.
          auto retained = callReturned;
          const auto *represented = body.findLoan(*instruction.loan);
          // A cleanup-bound result may replace an equally cleanup-bound
          // input: the moved argument's carrier no longer runs cleanup, and
          // the result's own loan protects the same owners until its drop.
          const bool cleanupBoundResult =
              represented != nullptr && represented->lifecycleBound;
          const auto independent = [&](const MirLoan *loan) {
            return loan && loan->kind == MirLoanKind::Stored && !loan->parent &&
                   !loan->storedDependency &&
                   (!loan->lifecycleBound || cleanupBoundResult) &&
                   !loan->twoPhase && !loan->escapes && loan->source &&
                   !loan->storedField && !loan->referenceSelection &&
                   std::all_of(loan->additionalDependencies.begin(),
                               loan->additionalDependencies.end(),
                               [](const auto &part) {
                                 return part.source && !part.parent;
                               });
          };
          // Moving a guard by value transfers its cleanup to the callee.
          // On success its returned guard protects the very same owner. A
          // borrowed input or a result with different provenance cannot
          // retire that input's exclusive capability.
          if (cleanupBoundResult &&
              represented->access == AccessMode::Mutable && retained &&
              expiredCallReturned &&
              (instruction.successResultDrop ||
               std::any_of(instruction.lifecycle.begin(),
                           instruction.lifecycle.end(), [&](const auto &event) {
                             const auto *drop =
                                 body.findDropObligation(event.target);
                             return event.kind ==
                                        MirLifecycleEventKind::Initialize &&
                                    drop && drop->value == instruction.hirValue;
                           }))) {
            for (const auto &input : instruction.operands) {
              const auto *stage =
                  input.kind == MirOperandKind::Value
                      ? mir_detail::definitionFor(body, input.value)
                      : nullptr;
              if (!stage || stage->kind != MirInstructionKind::CallInput ||
                  stage->callSite != instruction.hirValue ||
                  stage->callInputKind != HirCallInputKind::MoveValue ||
                  !stage->preparedParameterDrop ||
                  !std::any_of(
                      instruction.lifecycle.begin(),
                      instruction.lifecycle.end(), [&](const auto &event) {
                        return event.kind ==
                                   MirLifecycleEventKind::TransferOut &&
                               event.source == *stage->preparedParameterDrop;
                      }))
                continue;
              const auto moved = operandFact(body, state, input);
              if (!moved)
                continue;
              for (const auto id : *moved) {
                const auto *old = body.findLoan(id);
                if (old && old->kind == MirLoanKind::Stored &&
                    represented->kind == MirLoanKind::Stored &&
                    old->id != represented->id && old->lifecycleBound &&
                    !old->twoPhase && !represented->twoPhase && !old->escapes &&
                    !represented->escapes &&
                    old->access == represented->access &&
                    old->source == represented->source &&
                    old->parent == represented->parent &&
                    old->storedDependency == represented->storedDependency &&
                    old->storedField == represented->storedField &&
                    old->referenceSelection ==
                        represented->referenceSelection &&
                    old->designatedFields == represented->designatedFields &&
                    old->conditions == represented->conditions &&
                    old->additionalDependencies ==
                        represented->additionalDependencies &&
                    !state.unavailable.contains(id) &&
                    std::find(expiredCallReturned->begin(),
                              expiredCallReturned->end(),
                              id) == expiredCallReturned->end())
                  std::erase(*retained, id);
              }
            }
          }
          if (retained && independent(represented)) {
            // A fresh, independently checked result can replace an input's
            // capability for the same external owners. Field provenance may
            // change only along the exact call's verified field relay, never
            // merely because two physical source places happen to match.
            std::erase_if(*retained, [&](MirLoanId id) {
              const auto *prior = body.findLoan(id);
              if (!expiredCallReturned ||
                  std::find(expiredCallReturned->begin(),
                            expiredCallReturned->end(),
                            id) != expiredCallReturned->end())
                return false;
              if (prior && prior->kind == MirLoanKind::CallArgument &&
                  prior->access == AccessMode::ReadOnly && !prior->parent &&
                  !prior->twoPhase && !prior->lifecycleBound &&
                  prior->storedDependency &&
                  !state.unavailable.contains(prior->storedDependency))
                prior = body.findLoan(prior->storedDependency);
              // RFC 0003 M6: a result holding borrows only in its elements
              // also covers a shared reborrow of an owner it names.
              if (!independent(prior) &&
                  !(program && prior &&
                    mir_detail::opaqueBorrowResult(*program,
                                                   instruction.info.type) &&
                    mirReborrowedOwnerDependency(body, prior)))
                return false;
              const auto fieldsMatch = [&](const auto &from, const auto &to,
                                           AccessMode access) {
                if (from == to)
                  return true;
                // A group naming no field names the result's sole reference
                // of its access.
                if (program && from.empty() != to.empty())
                  if (const auto sole = soleReferencePath(
                          *program, instruction.info.type, access);
                      sole && *sole == (from.empty() ? to : from))
                    return true;
                return std::any_of(
                    instruction.borrowFields.begin(),
                    instruction.borrowFields.end(), [&](const auto &field) {
                      if (field.resultFields != to || field.access != access ||
                          !field.sourceConditions.empty() ||
                          !field.resultConditions.empty())
                        return false;
                      const MirOperand *input = nullptr;
                      if (field.origin == BorrowOriginKind::Receiver &&
                          instruction.receiver)
                        input = &*instruction.receiver;
                      else if (field.origin == BorrowOriginKind::Argument &&
                               field.parameter < instruction.operands.size())
                        input = &instruction.operands[field.parameter];
                      if (!input)
                        return false;
                      if (field.sourceFields != from) {
                        if (!from.empty())
                          return false;
                        const auto path =
                            soleReferencePath(*program, input->type);
                        if (!path || *path != field.sourceFields)
                          return false;
                      }
                      const auto actual = operandFact(body, state, *input);
                      return actual && std::find(actual->begin(), actual->end(),
                                                 id) != actual->end();
                    });
              };
              // A conditional dependency (an enum payload's owner, held only
              // under one variant) is covered only under the same condition.
              // An exclusive one is covered only by another.
              const auto covers = [&](const auto &held) {
                const auto by = [&](const auto &part) {
                  return part.source == held.source &&
                         part.access == held.access &&
                         part.conditions == held.conditions &&
                         fieldsMatch(held.designatedFields,
                                     part.designatedFields, held.access);
                };
                return by(*represented) ||
                       std::any_of(represented->additionalDependencies.begin(),
                                   represented->additionalDependencies.end(),
                                   by);
              };
              return covers(*prior) &&
                     std::all_of(prior->additionalDependencies.begin(),
                                 prior->additionalDependencies.end(), covers);
            });
          }
          // A closure's text result loan names the owners of the text its
          // captures hold (#961); the closure's own groups end with it.
          const bool capturedOwnerResult =
              instruction.lambdaTarget && represented &&
              (represented->kind == MirLoanKind::CallResult ||
               represented->kind == MirLoanKind::Stored) &&
              (instruction.info.type.kind == SemanticType::StringView ||
               instruction.info.type.kind == SemanticType::CString);
          if (!capturedOwnerResult) {
            join(produced, retained);
            join(expiredProduced, expiredCallReturned);
          }
        }
        // RFC 0003 M6: a result holding borrows only in its elements, whose
        // callee does not name what it returns, may hold anything a supplier
        // holds: elements moved or copied out of a referent keep what the
        // referent held. Its own loan borrows each supplier; it also carries
        // their contents, as a result with stored references does. Unknown is
        // never taken for empty.
        const bool unmodeledOpaqueResult =
            !symbolicSummary && program &&
            instruction.kind == MirInstructionKind::Call &&
            instruction.result && instruction.loan &&
            instruction.info.category == ValueCategory::Value &&
            !instruction.info.traits.containsBorrowedState &&
            !(checkedCallEffects && modeledCallReturn) &&
            mir_detail::opaqueBorrowResult(*program, instruction.info.type);
        if (!symbolicSummary && instruction.result &&
            instruction.info.category == ValueCategory::Value &&
            (instruction.info.traits.containsBorrowedState ||
             unmodeledOpaqueResult)) {
          const auto *carrier = body.findLoan(*instruction.loan);
          if (carrier && carrier->kind == MirLoanKind::Stored) {
            // A stored reference to an owner can expose that owner's retained
            // values through later accessors. Its physical lifetime alone is
            // insufficient: preserve the contents present at publication.
            // This uses the checked loan source, never arbitrary call inputs.
            const auto retainSource = [&](MirPlaceId place) {
              const auto *origin = body.findPlace(place);
              // A carrier that no input supplies is its own origin.
              if (origin && origin->root == MirPlaceRootKind::Value &&
                  origin->value == *instruction.result &&
                  origin->projections.empty() && program &&
                  asyncTaskType(*program, instruction.info.type))
                return;
              const SemanticType *contents = origin ? &origin->type : nullptr;
              if (contents && contents->kind == SemanticType::Reference &&
                  contents->arguments.size() == 1)
                contents = &contents->arguments.front();
              // A reference to a scalar supplies its referent, not another
              // borrowed value stored inside it. The result's own Stored loan
              // already represents that referent; copying the parameter's
              // physical access capability would tie the result to the callee.
              if (contents && !mirTypeMayHoldDependencies(*contents, {}))
                return;
              // A byte view into a shared reference formal is protected by
              // its result loan. If the formal has no local carrier state,
              // its referent and the values it retains belong to the caller.
              // There are no additional local groups to propagate from it.
              // Preserve tracked input contents and all interior projections.
              if (instruction.kind == MirInstructionKind::Call &&
                  instruction.info.type.kind == SemanticType::StringView &&
                  mirPlainSharedDependency(carrier, false) &&
                  carrier->additionalDependencies.empty() && origin &&
                  origin->root == MirPlaceRootKind::Binding &&
                  origin->projections.size() == 1 &&
                  origin->projections.front().kind ==
                      MirProjectionKind::Dereference &&
                  state.roots.find({origin->root, origin->binding}) ==
                      state.roots.end() &&
                  std::any_of(body.places.begin(), body.places.end(),
                              [&](const MirPlace &formal) {
                                return formal.root == origin->root &&
                                       formal.binding == origin->binding &&
                                       formal.initiallyAvailable &&
                                       formal.projections.empty() &&
                                       formal.type.kind ==
                                           SemanticType::Reference &&
                                       formal.type.referenceAccess ==
                                           AccessMode::ReadOnly;
                              }))
                return;
              // Storage whose type cannot hold a borrow holds no loan,
              // wherever it lives, a lambda's capture included.
              if (const auto *contents = body.findPlace(place);
                  contents && program &&
                  contents->type.kind != SemanticType::Unknown &&
                  !mayStoreBorrow(context, contents->type, true))
                return;
              // An owner held as a value, not in storage, holds what its
              // value holds; this call's own result is no such owner.
              if (const auto *owner = body.findPlace(place);
                  owner && owner->root == MirPlaceRootKind::Value &&
                  owner->projections.empty() &&
                  !(instruction.result &&
                    owner->value == *instruction.result)) {
                const auto held = state.values.find(owner->value);
                const auto expired = state.expiredValues.find(owner->value);
                join(produced,
                     held == state.values.end() ? Fact{} : held->second);
                join(expiredProduced, expired == state.expiredValues.end()
                                          ? Fact{}
                                          : expired->second);
                return;
              }
              // A verified static result can take scalar selectors. Its
              // own value is not pre-existing storage to read. Still join
              // any dependencies relayed by the call summary above.
              if (const auto *self = body.findPlace(place);
                  self && self->root == MirPlaceRootKind::Value &&
                  self->projections.empty() && instruction.result &&
                  self->value == *instruction.result &&
                  instruction.kind == MirInstructionKind::Call &&
                  !instruction.receiver &&
                  (instruction.operands.empty() ||
                   (mirSelfOriginLoan(body, *carrier) &&
                    std::all_of(instruction.operands.begin(),
                                instruction.operands.end(),
                                [](const MirOperand &operand) {
                                  return isPassiveScalarValueType(operand.type);
                                }))))
                return;
              const auto source = storage(body, state, place);
              if (!source) {
                produced.reset();
                expiredProduced.reset();
                return;
              }
              for (const auto &root : source->roots) {
                const auto held = state.roots.find(root);
                const auto expired = state.expiredRoots.find(root);
                // Nothing is known of what the owner holds, but the part
                // read has no room for a borrow.
                const bool owned =
                    (held == state.roots.end() || !held->second) &&
                    (root.kind == MirPlaceRootKind::This ||
                     root.kind == MirPlaceRootKind::Binding) &&
                    program && contents && holdsNoBorrow(context, *contents);
                join(produced, owned                       ? empty()
                               : held == state.roots.end() ? Fact{}
                                                           : held->second);
                join(expiredProduced, owned ? empty()
                                      : expired == state.expiredRoots.end()
                                          ? Fact{}
                                          : expired->second);
              }
            };
            retainSource(carrier->source);
            for (const auto &dependency : carrier->additionalDependencies)
              retainSource(dependency.source);
          }
        }
        // Publishing a moved cleanup carrier renames its local capability.
        // The prepared return value must use that escaping capability during
        // fallible scope cleanup too. Update only the exact moved SSA value;
        // older copies, other dependencies and expired versions stay intact.
        // The body verifier independently checks publication authority and
        // the adjacent retirement of the source loan.
        const auto *published = body.findLoan(*instruction.loan);
        if (!symbolicSummary &&
            instruction.kind == MirInstructionKind::Borrow && published &&
            published->kind == MirLoanKind::Return && published->escapes &&
            !published->entry && !published->parent &&
            published->lifecycleBound && instruction.hirValue &&
            published->producedBy == instruction.hirValue &&
            instruction.operands.size() == 1 &&
            instruction.operands.front().kind == MirOperandKind::Loan &&
            instruction.operands.front().place == 0 &&
            instruction.operands.front().value == 0) {
          const auto *previous =
              body.findLoan(instruction.operands.front().loan);
          if (previous && previous->kind == MirLoanKind::Stored &&
              !previous->entry && !previous->escapes &&
              previous->lifecycleBound &&
              previous->source == published->source &&
              previous->access == published->access &&
              previous->storedDependency == published->storedDependency &&
              previous->designatedFields == published->designatedFields &&
              previous->conditions == published->conditions &&
              previous->additionalDependencies ==
                  published->additionalDependencies &&
              !state.unavailable.contains(previous->id)) {
            const auto rename = [&](MirValueId id) {
              const auto held = state.values.find(id);
              const auto expired = state.expiredValues.find(id);
              if (held != state.values.end() && held->second &&
                  expired != state.expiredValues.end() && expired->second &&
                  std::find(expired->second->begin(), expired->second->end(),
                            previous->id) == expired->second->end() &&
                  std::find(held->second->begin(), held->second->end(),
                            previous->id) != held->second->end()) {
                // Only a value that names the old group is rewritten.
                Fact &renamed = state.values.edit(id)->second;
                renamed->erase(
                    std::find(renamed->begin(), renamed->end(), previous->id));
                join(renamed, Fact{std::vector<MirLoanId>{published->id}});
              }
            };
            bool renamed = false;
            for (const auto &move : block->instructions) {
              if (move.id == instruction.id)
                break;
              if (move.kind != MirInstructionKind::Move || !move.result ||
                  move.hirValue != instruction.hirValue ||
                  move.info.type != instruction.info.type)
                continue;
              rename(*move.result);
              renamed = true;
            }
            // A carrier constructed directly in the return expression has no
            // moved copy: its producing value is the one the publication
            // renames (the same HIR value, possibly defined in an earlier
            // block before a fallible constructor's success edge).
            if (!renamed)
              for (const auto &value : body.values)
                if (value.sourceValue == instruction.hirValue &&
                    value.info.type == instruction.info.type &&
                    value.definition != 0)
                  if (const auto *producer = body.findLoan(previous->id);
                      producer && producer->producedBy == instruction.hirValue)
                    rename(value.id);
          }
        }
        // A task holds the text it is given for a result that may hold it.
        if (!symbolicSummary && program && produced &&
            instruction.kind == MirInstructionKind::Call &&
            instruction.info.category == ValueCategory::Value &&
            instruction.info.type.arguments.size() == 1 &&
            asyncTaskType(*program, instruction.info.type) &&
            textHolding(*program, instruction.info.type.arguments.front()))
          for (std::size_t index = 0;
               index < std::min(instruction.operands.size(),
                                instruction.parameterTypes.size());
               ++index) {
            const SemanticType &type = instruction.parameterTypes[index];
            if (type.kind == SemanticType::Reference ||
                mir_detail::textReach(*program, type) ==
                    mir_detail::TextReach::None)
              continue;
            join(produced,
                 operandFact(body, state, instruction.operands[index]));
            join(expiredProduced,
                 operandFact(body, state, instruction.operands[index], true));
          }
        state.unavailable.erase(*instruction.loan);
        state.ended.erase(*instruction.loan);
      }
      // Reading an argument does not prove that the result carries its
      // dependencies. A call without a represented result loan may return
      // an independent value, a relay, or a value from another origin. Use
      // only the converged source-return relation, captured before call writes;
      // otherwise provenance stays unknown. Scalar results are cleared below.
      if (instruction.kind == MirInstructionKind::Call && !instruction.loan &&
          instruction.result &&
          mirTypeMayHoldDependencies(instruction.info.type,
                                     instruction.info.traits)) {
        produced =
            checkedCallEffects && modeledCallReturn ? callReturned : Fact{};
        expiredProduced = checkedCallEffects && modeledCallReturn
                              ? expiredCallReturned
                              : Fact{};
        if (!produced && !symbolicSummary &&
            ownerlessTextPublication(context, body, state, instruction)) {
          produced = empty();
          expiredProduced = empty();
        }
        // Invocation pointer formation checks that the target has no
        // result dependency. Preserve that contract through source wrappers.
        if (!produced && invocationRetentionContract &&
            instruction.borrowOrigin == BorrowOriginKind::None &&
            instruction.borrowFields.empty() &&
            (instruction.info.type.kind == SemanticType::StringView ||
             instruction.info.type.kind == SemanticType::CString)) {
          produced = empty();
          expiredProduced = empty();
        }
        // Without a precise return summary, bound a checked source result
        // by all inputs, including the receiver for any possible override.
        if (!produced && program && instruction.functionTarget &&
            (instruction.dispatch == CallDispatch::Static ||
             (instruction.dispatch == CallDispatch::Virtual &&
              instruction.receiver)) &&
            instruction.borrowOrigin == BorrowOriginKind::None &&
            instruction.borrowFields.empty() &&
            (instruction.info.type.kind == SemanticType::StringView ||
             instruction.info.type.kind == SemanticType::CString))
          if (const auto *declared =
                  program->findFunctionInstance(*instruction.functionTarget);
              declared && declared->returnType == instruction.info.type &&
              (instruction.dispatch == CallDispatch::Virtual ||
               declared->definitionKind == MirDefinitionKind::Source) &&
              declared->returnBorrowOrigin == BorrowOriginKind::None &&
              declared->returnBorrowFields.empty() &&
              !declared->completeReturnBorrow) {
            Fact held = empty();
            Fact expired = empty();
            if (instruction.receiver) {
              held = operandFact(body, state, *instruction.receiver);
              expired = operandFact(body, state, *instruction.receiver, true);
            }
            for (const auto &operand : instruction.operands) {
              join(held, operandFact(body, state, operand));
              join(expired, operandFact(body, state, operand, true));
            }
            if (held && expired) {
              produced = held;
              expiredProduced = expired;
            }
          }
        // A text view whose declared borrow origin is by-value text arguments
        // refers into their referents. When every such argument is known to
        // hold no owner, as a slice of a literal or of ownerless text does,
        // the result holds none either. The program verifier checks the
        // callee's body against that origin; unknown arguments stay unknown.
        if (!produced &&
            instruction.borrowOrigin == BorrowOriginKind::Argument &&
            instruction.borrowFields.empty() &&
            instruction.info.category == ValueCategory::Value &&
            (instruction.info.type.kind == SemanticType::StringView ||
             instruction.info.type.kind == SemanticType::CString)) {
          const auto suppliers =
              instruction.borrowArguments.empty()
                  ? std::vector<std::size_t>{instruction.borrowArgument}
                  : instruction.borrowArguments;
          const bool ownerless = std::all_of(
              suppliers.begin(), suppliers.end(), [&](std::size_t index) {
                if (index >= instruction.operands.size() ||
                    index >= instruction.parameterTypes.size())
                  return false;
                const auto kind = instruction.parameterTypes[index].kind;
                if (kind != SemanticType::StringView &&
                    kind != SemanticType::CString)
                  return false;
                const Fact held =
                    operandFact(body, state, instruction.operands[index]);
                const Fact expired =
                    operandFact(body, state, instruction.operands[index], true);
                return held && held->empty() && expired && expired->empty();
              });
          if (ownerless) {
            produced = empty();
            expiredProduced = empty();
          }
        }
        // Only a frame that borrows nothing is released and adopted again.
        // Taking a result yields what its task holds: a taken result that
        // holds anything has a loan of its own.
        if (!produced &&
            instruction.intrinsic == IntrinsicKind::AsyncTaskAdopt) {
          produced = empty();
          expiredProduced = empty();
        }
        if (instruction.intrinsic == IntrinsicKind::AsyncTaskTake && program &&
            instruction.operands.size() == 1) {
          const auto reach =
              mir_detail::textReach(*program, instruction.info.type);
          const MirOperand &task = instruction.operands.front();
          produced = operandFact(body, state, task);
          expiredProduced = operandFact(body, state, task, true);
          if (reach == mir_detail::TextReach::None &&
              !instruction.info.traits.containsBorrowedState) {
            produced = empty();
            expiredProduced = empty();
          }
          // A result holds no more of what its task borrows than it can: its
          // own fields take text from text alone.
          for (Fact *held : {&produced, &expiredProduced})
            if (*held)
              std::erase_if(**held, [&](MirLoanId id) {
                const auto *loan = body.findLoan(id);
                return loan &&
                       (mirSelfOriginLoan(body, *loan) ||
                        taskTextLoan(*program, body, *loan,
                                     reach == mir_detail::TextReach::Inline));
              });
        }
        // Syntax inspection copies its text into an owning constant in the
        // verified-MIR executor and lends no view into the input arena (see
        // the matching text-contract rule). The view it returns holds no
        // dependency, as a string literal does not.
        if ((instruction.intrinsic == IntrinsicKind::SyntaxText ||
             instruction.intrinsic == IntrinsicKind::SyntaxRawText ||
             instruction.intrinsic == IntrinsicKind::SyntaxKind ||
             instruction.intrinsic == IntrinsicKind::MacroPackageName ||
             instruction.intrinsic == IntrinsicKind::MacroFileContents ||
             instruction.intrinsic == IntrinsicKind::MacroFilePath) &&
            instruction.info.type == SemanticType::StringView) {
          produced = empty();
          expiredProduced = empty();
        }
      }
      // A result cannot hold a dependency that no input had.
      if (!produced && instruction.result && !instruction.loan &&
          instruction.dispatch == CallDispatch::Static &&
          ((instruction.kind == MirInstructionKind::Call &&
            instruction.functionTarget) ||
           (instruction.kind == MirInstructionKind::Construct &&
            instruction.constructorTarget))) {
        const auto holdsNothing = [&](const MirOperand &input) {
          const auto held = operandFact(body, state, input);
          return held && held->empty();
        };
        if ((!instruction.receiver || holdsNothing(*instruction.receiver)) &&
            std::all_of(instruction.operands.begin(),
                        instruction.operands.end(), holdsNothing)) {
          produced = empty();
          expiredProduced = empty();
        }
      }
      if (!produced) {
        result.complete = false;
        if (instruction.result &&
            (instruction.kind == MirInstructionKind::Call ||
             instruction.kind == MirInstructionKind::Construct) &&
            std::find(result.unknownResults.begin(),
                      result.unknownResults.end(),
                      instruction.id) == result.unknownResults.end())
          result.unknownResults.push_back(instruction.id);
      }
      // A call can relay or retain dependencies through receiver/arguments.
      // Until its checked store-effect summary participates in this flow,
      // do not use a caller's partial facts to shorten any loan.
      if (observeLoanUses && instruction.kind == MirInstructionKind::Call &&
          !checkedCallEffects && (!read || !read->empty()))
        result.complete = false;
      // Reading a borrow to compute an integer/bool uses the loan but does
      // not make the independent scalar result carry that loan.
      if (instruction.result && !instruction.loan &&
          !mirTypeMayHoldDependencies(instruction.info.type,
                                      instruction.info.traits))
        produced = empty();
      // Nor does a value of a type that cannot hold a borrow anywhere: its
      // contents carry no loan, whatever it was computed from.
      // A reference passed to a call that reaches a borrow-free value holds
      // only the loans needed to reach it.
      if (!symbolicSummary && !produced &&
          instruction.kind == MirInstructionKind::CallInput &&
          instruction.operands.size() == 1 &&
          instruction.operands.front().kind != MirOperandKind::Value &&
          (instruction.callInputKind == HirCallInputKind::ReadBorrow ||
           instruction.callInputKind == HirCallInputKind::MutableBorrow)) {
        if (cannotCarry(instruction.operands.front())) {
          produced = empty();
          expiredProduced = empty();
        } else {
          produced = accessOnly(instruction.operands.front());
          expiredProduced = accessOnly(instruction.operands.front(), true);
        }
      }
      // A payload place selected directly from storage, with no reference on
      // the way, needs no loan to reach either.
      const bool directPayload =
          instruction.kind == MirInstructionKind::Compute &&
          instruction.operation == MirOperation::PayloadExtract &&
          !instruction.operands.empty() &&
          std::all_of(
              instruction.operands.begin(), instruction.operands.end(),
              [&](const MirOperand &operand) {
                const auto *place = operand.kind == MirOperandKind::Value
                                        ? nullptr
                                        : body.findPlace(operand.place);
                return place && !place->capture &&
                       place->root != MirPlaceRootKind::Loan &&
                       place->root != MirPlaceRootKind::Value &&
                       std::none_of(
                           place->projections.begin(), place->projections.end(),
                           [](const auto &part) {
                             return part.kind ==
                                        MirProjectionKind::Dereference ||
                                    part.kind ==
                                        MirProjectionKind::RawDereference ||
                                    part.kind == MirProjectionKind::RawIndex;
                           });
              });
      if (!symbolicSummary && instruction.result && !instruction.loan &&
          program &&
          (instruction.info.category == ValueCategory::Value ||
           directPayload) &&
          instruction.info.type.kind != SemanticType::Unknown &&
          !mayStoreBorrow(context, instruction.info.type, true,
                          instruction.info.category == ValueCategory::Value))
        produced = empty();
      // Symbolic summaries track which input values flow into results and
      // stores, including plain records. Only concrete loan flow discards
      // the temporary access used to read an independent scalar layout.
      if (!symbolicSummary && program && produced && !produced->empty() &&
          instruction.result && !instruction.loan &&
          instruction.info.category == ValueCategory::Value &&
          (instruction.kind == MirInstructionKind::Load ||
           instruction.kind == MirInstructionKind::Move ||
           instruction.kind == MirInstructionKind::Compute ||
           instruction.kind == MirInstructionKind::Call ||
           instruction.kind == MirInstructionKind::Construct) &&
          (hasScalarLayout(context, instruction.info.type) ||
           !mayStoreBorrow(context, instruction.info.type, true, true)))
        produced = empty();
      // A value of a type that cannot hold a borrow holds none, however it
      // was made: a Rust value of a 'static type outlives every input borrow
      // it was made from, so its fact is known even when its inputs' are not.
      if (!symbolicSummary && program && instruction.result &&
          !instruction.loan &&
          instruction.info.category == ValueCategory::Value &&
          (instruction.kind == MirInstructionKind::Load ||
           instruction.kind == MirInstructionKind::Move ||
           instruction.kind == MirInstructionKind::Compute ||
           instruction.kind == MirInstructionKind::Call ||
           instruction.kind == MirInstructionKind::Construct) &&
          holdsNoBorrow(context, instruction.info.type, false, true)) {
        produced = empty();
        expiredProduced = empty();
      }
      // A task started with inputs that can hold no borrow holds none of
      // its caller's, as a Rust future whose inputs carry no lifetime is
      // 'static.
      if (!symbolicSummary && program &&
          instruction.kind == MirInstructionKind::Call && instruction.result &&
          instruction.info.category == ValueCategory::Value &&
          instruction.info.type.kind == SemanticType::Class && [&] {
            const auto *record = findMirClassByType(
                *program, instruction.info.type, MirClassTypeMatch::First);
            return record && record->compilerCapability ==
                                 CompilerCapabilityTypeKind::AsyncTask;
          }()) {
        const auto borrowFree = [&](const MirOperand &operand) {
          return (operand.kind == MirOperandKind::Value ||
                  operand.kind == MirOperandKind::Constant ||
                  operand.kind == MirOperandKind::Copy ||
                  operand.kind == MirOperandKind::Move) &&
                 operand.type.kind != SemanticType::Reference &&
                 operand.type.kind != SemanticType::Unknown &&
                 holdsNoBorrow(context, operand.type, false, true);
        };
        if (!instruction.receiver &&
            std::all_of(instruction.operands.begin(),
                        instruction.operands.end(), borrowFree)) {
          produced = empty();
          expiredProduced = empty();
        }
      }
      // A procedural request's syntax text (token spelling, kind, decoded
      // literal value) lives for the whole request, as a literal's bytes do:
      // it holds no owner of the body. A caller's source file and function
      // names are static program text.
      if (!produced && instruction.kind == MirInstructionKind::Call &&
          (instruction.intrinsic == IntrinsicKind::SyntaxText ||
           instruction.intrinsic == IntrinsicKind::SyntaxRawText ||
           instruction.intrinsic == IntrinsicKind::SyntaxKind ||
           instruction.intrinsic == IntrinsicKind::SyntaxStringValue ||
           instruction.intrinsic == IntrinsicKind::MacroPackageName ||
           instruction.intrinsic == IntrinsicKind::MacroFileContents ||
           instruction.intrinsic == IntrinsicKind::MacroFilePath ||
           instruction.intrinsic == IntrinsicKind::SourceFileName ||
           instruction.intrinsic == IntrinsicKind::SourceFunctionName)) {
        produced = empty();
        expiredProduced = empty();
      }
      if (produced && produced->empty())
        expiredProduced = empty();
      if (!produced)
        expiredProduced.reset();
      // An argument checkpoint initializes, or reparents its source into, its
      // caller-owned prepared-parameter place, which holds the argument until
      // the invocation takes it.
      if (instruction.kind == MirInstructionKind::CallInput &&
          instruction.preparedParameterDrop)
        if (const auto *obligation =
                body.findDropObligation(*instruction.preparedParameterDrop))
          if (const auto target = storage(body, state, obligation->place);
              target && target->exact)
            for (const auto &root : target->roots) {
              state.roots[root] = produced;
              state.expiredRoots[root] = expiredProduced;
            }
      // A call whose result its success lifecycle materializes into a cleanup
      // obligation's place (a temporary of a full expression) writes that
      // place, as an Initialize would. On failure the place is never dropped,
      // so recording it on every path only adds what it may hold.
      if (instruction.successResultDrop)
        if (const auto *obligation =
                body.findDropObligation(*instruction.successResultDrop))
          if (const auto target = storage(body, state, obligation->place);
              target && target->exact)
            for (const auto &root : target->roots) {
              state.roots[root] = produced;
              state.expiredRoots[root] = expiredProduced;
            }
      // A temporary of a conditional arm or a short-circuit operand lives in
      // a hidden slot; the producer that materializes it there writes what
      // its result holds to that slot, as an Initialize would.
      if (instruction.result && instruction.destination)
        if (const auto *slot = body.findPlace(*instruction.destination);
            slot && slot->root == MirPlaceRootKind::Temporary && [&] {
              const auto found = findMirTemporaryMaterialization(
                  body, *slot, slot->sourceValue);
              return found && found.producer->id == instruction.id;
            }())
          if (const auto target = storage(body, state, slot->id);
              target && target->exact)
            for (const auto &root : target->roots) {
              state.roots[root] = produced;
              state.expiredRoots[root] = expiredProduced;
            }
      if (instruction.result) {
        state.values[*instruction.result] = produced;
        state.expiredValues[*instruction.result] = expiredProduced;
        Aliases aliases;
        if (instruction.kind == MirInstructionKind::CallInput &&
            instruction.operands.size() == 1 &&
            (instruction.callInputKind == HirCallInputKind::ReadBorrow ||
             instruction.callInputKind == HirCallInputKind::MutableBorrow ||
             instruction.callInputKind ==
                 HirCallInputKind::ReadTemporaryBorrow ||
             instruction.callInputKind ==
                 HirCallInputKind::MutableTemporaryBorrow))
          if (const auto source =
                  operandStorage(body, state, instruction.operands.front()))
            aliases = source->roots;
        state.aliases[*instruction.result] = std::move(aliases);
      }
      // A std::string_view<static> payload is static storage named by its
      // symbol, as a static text field is (L-OWN-02).
      if (program && instruction.kind == MirInstructionKind::Compute &&
          instruction.enumVariant && !instruction.payloadIndex)
        if (const auto *enumeration =
                program->findPayloadEnum(instruction.info.type);
            enumeration &&
            *instruction.enumVariant < enumeration->variants.size()) {
          const auto &variant = enumeration->variants[*instruction.enumVariant];
          for (std::size_t index = 0; index < instruction.operands.size() &&
                                      index < variant.payloadSymbols.size();
               ++index)
            if (variant.staticTextPayload(index)) {
              const Root payload{MirPlaceRootKind::Symbol,
                                 variant.payloadSymbols[index]};
              record(result.storeInputsByTarget[instruction.id], payload,
                     operandFact(body, state, instruction.operands[index]));
              result.storeTargets[instruction.id].push_back(payload);
            }
        }
      if (instruction.kind == MirInstructionKind::Initialize ||
          instruction.kind == MirInstructionKind::Assign) {
        const auto destination =
            instruction.destination
                ? storage(body, state, *instruction.destination)
                : std::nullopt;
        if (!destination) {
          result.complete = false;
          if (!scalarStore)
            incompleteEffects();
        } else {
          // Storage whose type holds no checked borrow anywhere receives
          // plain bytes: none of what the value was read through, whatever
          // reference or receiver reached it. The read itself still uses
          // those loans (see `read`), and a reference, text or capture slot
          // keeps its contents.
          const auto *written = body.findPlace(*instruction.destination);
          bool usesClassInventory = false;
          const bool borrowFree = program && written && !written->capture &&
                                  !written->foreignStorage &&
                                  written->type.kind != SemanticType::Unknown &&
                                  holdsNoBorrow(context, written->type, false,
                                                false, &usesClassInventory);
          result.requiresClassInventory |= borrowFree && usesClassInventory;
          const Fact stored = borrowFree ? empty() : producedInputs;
          const Fact storedExpired = borrowFree ? empty() : expiredInputs;
          record(result.storeInputs, instruction.id, stored);
          auto &targets = result.storeTargets[instruction.id];
          targets.insert(targets.end(), destination->roots.begin(),
                         destination->roots.end());
          std::sort(targets.begin(), targets.end());
          targets.erase(std::unique(targets.begin(), targets.end()),
                        targets.end());
          // A std::string_view<static> field or payload is static storage
          // named by its symbol: what it is given is checked, and summarized
          // for callers, as a store into a global is (L-OWN-02).
          if (program && written && !written->projections.empty() &&
              written->projections.back().kind == MirProjectionKind::Field &&
              mirStaticTextStorage(*program,
                                   written->projections.back().field)) {
            const Root field{MirPlaceRootKind::Symbol,
                             written->projections.back().field};
            record(result.storeInputsByTarget[instruction.id], field,
                   producedInputs);
            targets.push_back(field);
          }
          Fact retained = empty();
          for (const auto &root : destination->roots) {
            record(result.storeInputsByTarget[instruction.id], root, stored);
            auto [found, inserted] = state.roots.emplace(
                root, destination->exact ? empty() : Fact{});
            (void)inserted;
            auto [invalid, _] = state.expiredRoots.emplace(
                root, destination->exact ? empty() : Fact{});
            if (destination->exact) {
              found->second = stored;
              invalid->second = storedExpired;
            } else {
              join(found->second, stored);
              hidden(root, stored, found->second);
              join(invalid->second, storedExpired);
            }
            join(retained, found->second);
          }
          result.complete = result.complete && ownLoans(retained).has_value();
          record(result.stores, instruction.id, retained);
        }
      }
      materialize(state, instruction, instruction.lifecycle);
      // A constructor publishes a field's staged dependency as the escaping
      // field loan the caller keeps, which never retires on a successful
      // construction. The receiver now holds that loan in place of the staged
      // one, which protects the same source with the same access. The
      // published loan names its target by storedField, so the fields the
      // staged loan designates inside the carried value are not compared.
      if (!symbolicSummary && body.kind == MirBodyKind::Constructor &&
          instruction.kind == MirInstructionKind::Borrow && instruction.loan &&
          instruction.operands.size() == 1 &&
          instruction.operands.front().kind == MirOperandKind::Loan)
        if (const auto *published = body.findLoan(*instruction.loan);
            published && published->kind == MirLoanKind::Stored &&
            published->escapes && published->storedField != 0 &&
            !published->entry)
          if (const auto *staged =
                  body.findLoan(instruction.operands.front().loan);
              staged && staged->id != published->id &&
              staged->source == published->source &&
              staged->access == published->access &&
              staged->kind == MirLoanKind::Stored && !staged->escapes &&
              instruction.hirValue &&
              published->producedBy == instruction.hirValue &&
              staged->storedDependency == published->storedDependency &&
              staged->conditions == published->conditions &&
              staged->additionalDependencies ==
                  published->additionalDependencies &&
              !state.unavailable.contains(staged->id)) {
            const Root receiver{MirPlaceRootKind::This, 0};
            if (const auto held = state.roots.find(receiver);
                held != state.roots.end() && held->second &&
                std::find(held->second->begin(), held->second->end(),
                          staged->id) != held->second->end()) {
              Fact &renamed = state.roots.edit(receiver)->second;
              renamed->erase(
                  std::find(renamed->begin(), renamed->end(), staged->id));
              join(renamed, Fact{std::vector<MirLoanId>{published->id}});
            }
          }
      // Ownership transfer empties the source storage after its operands and
      // SSA result have captured the carried value. Leaving those contents in
      // a moved-from local invents an observing read at its dormant cleanup.
      // Only an unconditional, whole-storage transfer permits this narrowing;
      // projected/aliased moves retain the containing owner's obligations.
      for (const auto &event : instruction.lifecycle) {
        if (event.conditional ||
            (event.kind != MirLifecycleEventKind::Move &&
             event.kind != MirLifecycleEventKind::Reparent &&
             event.kind != MirLifecycleEventKind::TransferOut))
          continue;
        const auto *source = body.findDropObligation(event.source);
        const auto from =
            source ? storage(body, state, source->place) : std::nullopt;
        if (!from || !from->exact)
          continue;
        const auto *target = body.findDropObligation(event.target);
        const auto to =
            target ? storage(body, state, target->place) : std::nullopt;
        for (const auto &root : from->roots) {
          if (to && std::find(to->roots.begin(), to->roots.end(), root) !=
                        to->roots.end())
            continue;
          state.roots[root] = empty();
          state.expiredRoots[root] = empty();
        }
      }
      if (instruction.kind == MirInstructionKind::Drop &&
          instruction.destination)
        if (const auto destination =
                storage(body, state, *instruction.destination);
            destination && destination->exact)
          for (const auto &root : destination->roots) {
            state.roots[root] = empty();
            state.expiredRoots[root] = empty();
          }
      if (!symbolicSummary && !instruction.tombstone &&
          body.returnType.kind == SemanticType::Class &&
          instruction.kind == MirInstructionKind::Borrow && instruction.loan &&
          instruction.hirValue && instruction.operands.size() == 1 &&
          instruction.operands.front().kind == MirOperandKind::Loan) {
        const auto *published = body.findLoan(*instruction.loan);
        const auto *group = body.findLoan(instruction.operands.front().loan);
        if (published && group &&
            published->producedBy == instruction.hirValue &&
            mir_detail::publishesWholeGroup(*published, *group) &&
            !state.unavailable.contains(group->id)) {
          transferred = ReturnedGroup{.group = group->id};
          for (const auto &value : body.values) {
            if (value.sourceValue != instruction.hirValue)
              continue;
            const auto held = state.values.find(value.id);
            const auto expired = state.expiredValues.find(value.id);
            if (held != state.values.end() && held->second &&
                std::find(held->second->begin(), held->second->end(),
                          group->id) != held->second->end() &&
                expired != state.expiredValues.end() && expired->second &&
                std::find(expired->second->begin(), expired->second->end(),
                          group->id) == expired->second->end())
              transferred->values.push_back(value.id);
          }
        }
      }
      if (instruction.kind == MirInstructionKind::EndBorrow &&
          instruction.loan) {
        const auto ended = *instruction.loan;
        state.unavailable.insert(ended);
        state.ended.insert(ended);
        const auto expire = [&](const auto &held, auto &invalid) {
          // Most entries already record what this end implies. Both maps
          // are ordered by the same key, so one pass finds the entries that
          // change, and only those are written: a write copies the part of
          // the map it touches.
          using Key = std::decay_t<decltype(held.begin()->first)>;
          std::vector<Key> unknown;
          std::vector<Key> ending;
          // A chunk can matter only if it holds an unknown fact or one that
          // may name this group; its digest says so without reading it.
          constexpr std::uint64_t unknownFact = std::uint64_t{1} << 63;
          const std::uint64_t endedGroup = std::uint64_t{1} << (ended % 63);
          auto known = std::as_const(invalid).begin();
          const auto last = std::as_const(invalid).end();
          held.scan(
              [&](const auto &entries) {
                std::uint64_t digest = 0;
                for (const auto &[key, fact] : entries) {
                  (void)key;
                  if (!fact)
                    digest |= unknownFact;
                  else
                    for (const auto group : *fact)
                      digest |= std::uint64_t{1} << (group % 63);
                }
                return digest;
              },
              [&](std::uint64_t digest) {
                return (digest & (unknownFact | endedGroup)) != 0;
              },
              [&](const auto &entry) {
                const auto &[key, fact] = entry;
                // Skipped chunks leave a gap; step over a short one and
                // search past a long one.
                for (int steps = 0; known != last && known->first < key;
                     ++steps) {
                  if (steps == 8) {
                    known = std::as_const(invalid).lowerBound(key);
                    break;
                  }
                  ++known;
                }
                const bool present = known != last && !(key < known->first);
                if (!fact) {
                  if (!present || known->second)
                    unknown.push_back(key);
                } else if (std::find(fact->begin(), fact->end(), ended) !=
                           fact->end()) {
                  if (!present ||
                      (known->second &&
                       std::find(known->second->begin(), known->second->end(),
                                 ended) == known->second->end()))
                    ending.push_back(key);
                }
              });
          for (const auto &key : unknown)
            invalid[key].reset();
          for (const auto &key : ending) {
            auto [entry, _] = invalid.emplace(key, empty());
            join(entry->second, Fact{std::vector<MirLoanId>{ended}});
          }
        };
        expire(state.roots, state.expiredRoots);
        expire(state.values, state.expiredValues);
        if (transferred && transferred->group == ended)
          for (const auto value : transferred->values)
            std::erase(*state.expiredValues[value], ended);
      }
    }
    if (block->terminator.kind == MirTerminatorKind::Invoke && !beforeInvoke) {
      result.complete = false;
      result.effectsComplete = false;
    }
    if (block->terminator.kind == MirTerminatorKind::Return)
      result.returned[id] =
          block->terminator.value
              ? operandFact(body, state, *block->terminator.value)
              : empty();
    if (observeLoanUses) {
      Fact exitRead = empty();
      Fact expiredExit = empty();
      if (block->terminator.value) {
        join(exitRead, operandRead(body, state, *block->terminator.value));
        join(expiredExit,
             operandRead(body, state, *block->terminator.value, true));
      }
      if (block->terminator.returnLoan) {
        if (!body.findLoan(*block->terminator.returnLoan))
          exitRead.reset();
        else
          join(exitRead,
               Fact{std::vector<MirLoanId>{*block->terminator.returnLoan}});
      }
      result.exits[id] = exitRead;
      result.unavailableExits[id] = expiredExit;
      result.complete = result.complete && ownLoans(exitRead).has_value();
    }
    std::vector<MirForwardDataflowEdge<State>> edges;
    const auto edge = [&](MirBlockId target, std::size_t ordinal,
                          const std::vector<MirOperand> &arguments) {
      if (!target)
        return;
      const auto *next = body.findBlock(target);
      if (!next || next->parameters.size() != arguments.size()) {
        result.complete = false;
        result.effectsComplete = false;
        return;
      }
      State incoming = state;
      if (block->terminator.kind == MirTerminatorKind::Invoke && ordinal == 1 &&
          beforeInvoke && invoked) {
        // A passive indexed text store has not committed when its bounds
        // guard fails. Other failed operations may have retained inputs:
        // preserve both old contents and those inputs through cleanup.
        // Unmodelled call/raw effects still mark the entire query incomplete.
        if (boundsFailureBeforeTextStore(body, *invoked)) {
          incoming.roots = beforeInvoke->roots;
          incoming.expiredRoots = beforeInvoke->expiredRoots;
        } else {
          mergeMap(incoming.roots, beforeInvoke->roots);
          mergeMap(incoming.expiredRoots, beforeInvoke->expiredRoots);
        }
        // A failed producer cannot authorize direct uses of the new group.
        // Existing carried versions keep the validity of their own path.
        incoming.unavailable.unionWith(beforeInvoke->unavailable);
        incoming.ended.unionWith(beforeInvoke->ended);
        if (invoked->result) {
          incoming.values[*invoked->result].reset();
          incoming.expiredValues[*invoked->result].reset();
          incoming.aliases[*invoked->result].reset();
        }
      } else if (invoked && ordinal == 0) {
        materialize(incoming, *invoked, block->terminator.successLifecycle);
      }
      // Edge parameters bind simultaneously, including loop-carried swaps.
      // Their facts are read from the full state before pruning below.
      std::vector<Fact> argumentFacts;
      std::vector<Fact> expiredArguments;
      std::vector<Aliases> argumentAliases;
      argumentFacts.reserve(arguments.size());
      for (const auto &argument : arguments) {
        argumentFacts.push_back(operandFact(body, incoming, argument));
        expiredArguments.push_back(operandFact(body, incoming, argument, true));
        Aliases aliases;
        if (argument.kind == MirOperandKind::Value ||
            argument.kind == MirOperandKind::Loan ||
            argument.kind == MirOperandKind::BorrowRead ||
            argument.kind == MirOperandKind::BorrowWrite)
          if (const auto source = operandStorage(body, incoming, argument))
            aliases = source->roots;
        argumentAliases.push_back(std::move(aliases));
        if (observeLoanUses) {
          join(result.exits[id], operandRead(body, incoming, argument));
          join(result.unavailableExits[id],
               operandRead(body, incoming, argument, true));
        }
      }
      if (observeLoanUses)
        result.complete =
            result.complete && ownLoans(result.exits[id]).has_value();
      pruneDeadValues(incoming, id, target);
      for (std::size_t index = 0; index < arguments.size(); ++index) {
        incoming.values[next->parameters[index].value] =
            std::move(argumentFacts[index]);
        incoming.expiredValues[next->parameters[index].value] =
            std::move(expiredArguments[index]);
        incoming.aliases[next->parameters[index].value] =
            std::move(argumentAliases[index]);
      }
      edges.push_back(
          {.target = target, .ordinal = ordinal, .state = std::move(incoming)});
    };
    const auto &end = block->terminator;
    switch (end.kind) {
    case MirTerminatorKind::Goto:
    case MirTerminatorKind::ContinueFailure:
    case MirTerminatorKind::Suspend:
    case MirTerminatorKind::ResumeDispatch:
    case MirTerminatorKind::SuspendReturn:
      edge(end.target, 0, end.targetArguments);
      break;
    case MirTerminatorKind::Branch:
    case MirTerminatorKind::Invoke:
      edge(end.target, 0, end.targetArguments);
      edge(end.elseTarget, 1, end.elseArguments);
      break;
    case MirTerminatorKind::Switch:
      edge(end.target, 0, end.targetArguments);
      for (std::size_t index = 0; index < end.switchTargets.size(); ++index)
        edge(end.switchTargets[index].target, index + 1,
             end.switchTargets[index].arguments);
      break;
    default:
      break;
    }
    return edges;
  };
  const auto solved = runMirForwardDataflow(
      body, std::move(initial), transfer,
      [](State &into, const State &from, const MirDataflowMergeContext &) {
        return join(into, from);
      },
      {.widenAfterUpdates = 0, .reversePostorder = true});
  if (solved.converged()) {
    const auto recordEntry = [&](MirBlockId block) {
      const auto &state = solved.incoming[block - 1];
      if (!state)
        return;
      result.entryRoots.emplace(
          block,
          std::map<Root, Fact>(state->roots.begin(), state->roots.end()));
    };
    if (entries.all) {
      for (std::size_t index = 0; index < solved.incoming.size(); ++index)
        recordEntry(index + 1);
    } else if (entries.block && entries.block <= solved.incoming.size()) {
      recordEntry(entries.block);
    }
  }
  result.complete = result.complete && solved.converged();
  result.effectsComplete = result.effectsComplete && solved.converged();
  for (auto *facts :
       {&result.reads, &result.receiverReads, &result.resultSourceContents,
        &result.stores, &result.storeInputs, &result.copiedCallResults})
    for (auto &[id, fact] : *facts)
      fact = ownLoans(fact);
  for (auto *facts : {&result.storeInputsByTarget, &result.retainingInputs})
    for (auto &[id, roots] : *facts)
      for (auto &[root, fact] : roots)
        fact = ownLoans(fact);
  for (auto &[id, inputs] : result.unresolvedInputs)
    for (auto &input : inputs) {
      input.held = ownLoans(input.held);
      input.access = ownLoans(input.access);
    }
  // A closure-result query reads which returns hold only caller contents.
  if (!closureContents)
    for (auto &[block, fact] : result.returned)
      fact = ownLoans(fact);
  for (auto &[block, fact] : result.exits)
    fact = ownLoans(fact);
  for (auto &[block, roots] : result.entryRoots)
    for (auto &[root, fact] : roots)
      fact = ownLoans(fact);
  return result;
}

} // namespace

std::vector<mir_detail::NoBorrowAnswer>
mir_detail::noBorrowAnswers(const MirProgram &program,
                            const std::vector<NoBorrowQuery> &queries) {
  AnalysisContext context{.program = &program};
  std::vector<NoBorrowAnswer> answers;
  for (const auto &query : queries) {
    NoBorrowAnswer answer;
    answer.holdsNone =
        holdsNoBorrow(context, query.type, false, false,
                      query.tracked ? &answer.usesClassInventory : nullptr);
    answers.push_back(answer);
  }
  return answers;
}

std::vector<std::optional<MirDropType>>
mir_detail::contextCleanupTypes(const MirProgram &program,
                                const std::vector<SemanticType> &types) {
  AnalysisContext context{.program = &program};
  std::vector<std::optional<MirDropType>> recipes;
  for (const auto &type : types)
    recipes.push_back(context.cleanupType(type));
  return recipes;
}

namespace {
template <class Callable>
std::optional<std::string>
retentionRecord(const Callable &function,
                const MirRetainingStoreEffects &effects) {
  bool named = true;
  const auto name = [&](Root root) {
    if (root.kind == MirPlaceRootKind::This && !root.packElement)
      return std::string("0");
    const auto index =
        root.packElement || function.parameterBindings.size() !=
                                function.parameterTypes.size()
            ? std::nullopt
            : mirRetainingParameterIndex(function.body, function.parameterTypes,
                                         function.parameterBindings, root);
    named = named && index;
    return std::to_string(index.value_or(0) + 1);
  };
  std::string record = effects.complete ? "complete" : "partial";
  if (!effects.returnedOrigins)
    record += " ?";
  else
    for (const auto root : *effects.returnedOrigins)
      record += " " + name(root);
  for (const auto &effect : effects.effects)
    record += " " + name(effect.destination) + "<" + name(effect.source);
  if (!named)
    return std::nullopt;
  return record == "complete" ? std::string() : record;
}
} // namespace

std::optional<std::string>
packageRetention(const MirProgram &program, const MirFunctionInstance &function,
                 const MirRetainingStoreEffects &effects) {
  // A partial relation cannot encode the separate proof that no store reaches
  // external storage, and a caller must then assume that text or a reference
  // it passes, also inside an object, is kept. Keep the body available for
  // the client's analysis.
  const auto carries = [&](const SemanticType &type) {
    return mir_detail::mirTypeMayCarryTextOrReference(program, type);
  };
  const auto *owner = function.owner && !function.staticMember
                          ? program.findClassInstance(*function.owner)
                          : nullptr;
  if (!effects.complete &&
      (std::ranges::any_of(function.parameterTypes, carries) ||
       (owner && carries(owner->type))))
    return std::nullopt;
  return retentionRecord(function, effects);
}

std::map<MirLoanId, MirConservativeRetention>
conservativeMirRetentions(const MirCarrierFlow &flow) {
  std::map<MirLoanId, MirConservativeRetention> result;
  for (const auto &[instruction, writes] : flow.storeInputsByTarget) {
    (void)instruction;
    for (const auto &[root, inputs] : writes) {
      if (!inputs)
        continue;
      for (const auto loan : *inputs) {
        auto &retained = result[loan];
        if (root.kind == MirPlaceRootKind::Binding && root.identity)
          retained.carriers.push_back(root.identity);
        else
          retained.unmappedStorage = true;
      }
    }
  }
  for (auto &[loan, retained] : result) {
    (void)loan;
    std::sort(retained.carriers.begin(), retained.carriers.end());
    retained.carriers.erase(
        std::unique(retained.carriers.begin(), retained.carriers.end()),
        retained.carriers.end());
  }
  return result;
}

namespace {
MirRetainingStoreEffects
deriveSourceEffects(const MirBody &input,
                    const std::vector<SemanticType> &parameterTypes,
                    const std::vector<HirBindingId> &parameterBindings,
                    std::optional<HirClassInstanceId> ownerId,
                    AnalysisContext &context, MirOuterStores *outer = nullptr) {
  MirRetainingStoreEffects result;
  // Derive a symbolic relation between formals, independently of whether a
  // particular source type exposes borrowed fields. Opaque storage owners
  // and ordinary by-value aggregates can carry caller-supplied contents.
  // These tokens live only in this private analysis copy. They are never
  // emitted, verified as capabilities, or returned in concrete carrier flow.
  // Most formals already have authoritative carrier relations. Keep the
  // source immutable and copy its CFG only if a token is actually missing.
  std::optional<MirBody> symbolic;
  const auto seed = [&](MirPlaceRootKind kind, HirBindingId binding,
                        const SemanticType &type) {
    const auto &current = symbolic ? *symbolic : input;
    const bool represented = std::any_of(
        current.loans.begin(), current.loans.end(), [&](const auto &loan) {
          // An existing carrier relation is authoritative even when its loan
          // is not an entry. Synthesizing a new entry would conceal an
          // unavailable/local origin and certify a false formal dependency.
          if (kind == MirPlaceRootKind::Binding)
            return std::find(loan.carriers.begin(), loan.carriers.end(),
                             binding) != loan.carriers.end();
          if (!loan.entry)
            return false;
          const auto *place = current.findPlace(loan.source);
          return place && place->root == kind && place->projections.empty();
        });
    if (represented)
      return;
    if (!symbolic)
      symbolic.emplace(input);
    auto &body = *symbolic;
    MirPlaceId source = 0;
    for (const auto &place : body.places)
      if (place.root == kind && place.projections.empty() &&
          (kind != MirPlaceRootKind::Binding || place.binding == binding)) {
        source = place.id;
        break;
      }
    if (!source) {
      source = body.places.size() + 1;
      body.places.push_back({.id = source,
                             .root = kind,
                             .binding = binding,
                             .type = type,
                             .traits = semanticTraits(type),
                             .initiallyAvailable = true});
    }
    MirLoan token;
    token.id = body.loans.size() + 1;
    token.kind = MirLoanKind::Stored;
    token.source = source;
    token.access = AccessMode::ReadOnly;
    token.entry = true;
    if (kind == MirPlaceRootKind::Binding)
      token.carriers.push_back(binding);
    body.loans.push_back(std::move(token));
  };
  if (parameterBindings.size() == parameterTypes.size())
    for (std::size_t index = 0; index < parameterTypes.size(); ++index) {
      const auto &type = parameterTypes[index];
      if (mirTypeMayHoldDependencies(type, semanticTraits(type)))
        seed(MirPlaceRootKind::Binding, parameterBindings[index], type);
    }
  if (context.program && ownerId)
    if (const auto *owner = context.program->findClassInstance(*ownerId))
      seed(MirPlaceRootKind::This, 0, owner->type);
  const auto &body = symbolic ? *symbolic : input;
  const auto flow = deriveFlow(body, context, true);
  bool completeEffects = flow.effectsComplete;
  // Clear when a store's own source or destination stays unknown.
  bool storesKnown = true;
  if (parameterBindings.size() != parameterTypes.size() &&
      !flow.storeInputsByTarget.empty()) {
    bool mapped = false;
    for (const auto binding : parameterBindings) {
      mapped = mapped || mirRetainingParameterIndex(
                             body, parameterTypes, parameterBindings,
                             {MirPlaceRootKind::Binding, binding})
                             .has_value();
      mapped = mapped || mirRetainingParameterIndex(
                             body, parameterTypes, parameterBindings,
                             {MirPlaceRootKind::Binding, binding, 0})
                             .has_value();
    }
    if (!mapped)
      return result;
  }
  const auto boundary = [&](Root root) {
    return root.kind == MirPlaceRootKind::This
               ? ownerId.has_value()
               : root.kind == MirPlaceRootKind::Binding &&
                     std::find(parameterBindings.begin(),
                               parameterBindings.end(),
                               root.identity) != parameterBindings.end();
  };
  // Reconstruct owners through explicit Loan-rooted reborrows. Following a
  // parent alone is insufficient: a loan of local carrier storage must not
  // become exportable merely because that carrier contains an input borrow.
  std::vector<MirLoanId> visiting;
  // Only a store asks whose text part of a view is. A call's result keeps the
  // loan it was made with.
  bool viewParts = false;
  const auto origins = [&](const auto &self, MirLoanId id,
                           std::vector<Root> &result) -> bool {
    const auto *loan = body.findLoan(id);
    // A borrow of a formal's referent counts as the formal only where the
    // signature tells callers to keep that referent borrowed.
    if (loan && !loan->entry && !body.referentStores.empty())
      if (const auto formal = mirReferentFormal(body, id);
          formal &&
          std::any_of(body.referentStores.begin(), body.referentStores.end(),
                      [&](const MirReferentStore &store) {
                        return store.source == *formal;
                      })) {
        result.push_back({MirPlaceRootKind::Binding, *formal});
        return true;
      }
    // Part of a view is text of whatever the view holds.
    if (viewParts && loan && !loan->entry &&
        loan->kind == MirLoanKind::Stored &&
        loan->access == AccessMode::ReadOnly && !loan->storedDependency &&
        loan->additionalDependencies.empty() &&
        body.kind == MirBodyKind::Function)
      if (const auto *view = body.findPlace(loan->source);
          view && view->root == MirPlaceRootKind::Binding && !view->capture &&
          view->projections.empty() &&
          (view->type.kind == SemanticType::StringView ||
           view->type.kind == SemanticType::CString)) {
        if (std::find(visiting.begin(), visiting.end(), id) != visiting.end())
          return false;
        visiting.push_back(id);
        bool held = false;
        bool known = true;
        for (const auto &carried : body.loans)
          if (std::find(carried.carriers.begin(), carried.carriers.end(),
                        view->binding) != carried.carriers.end()) {
            held = true;
            known = self(self, carried.id, result) && known;
          }
        visiting.pop_back();
        return held && known;
      }
    // A retained group from a by-value text formal protects the caller's
    // text, even when this body's physical view binding ends at the return.
    // Only the exact checked entry and named formal can establish that
    // relation; a local view or unknown result cannot supply it.
    if (!viewParts && body.returnType.kind == SemanticType::Class && loan &&
        mir_detail::callerOwnedTextContents(body, *loan)) {
      const auto *source = body.findPlace(loan->source);
      Root formal{MirPlaceRootKind::Binding, source->binding};
      if (boundary(formal) &&
          mirRetainingParameterIndex(body, parameterTypes, parameterBindings,
                                     formal)) {
        result.push_back(formal);
        return true;
      }
    }
    // An entry's stored dependency is what its formal refers to holds.
    if (!loan || (loan->storedDependency && !loan->entry) ||
        std::find(visiting.begin(), visiting.end(), id) != visiting.end())
      return false;
    visiting.push_back(id);
    const auto sourceOrigin = [&](MirPlaceId sourceId, MirLoanId parent) {
      const auto *source = body.findPlace(sourceId);
      if (!source || source->capture)
        return false;
      if (loan->entry) {
        if (parent)
          return false;
        Root root{source->root, source->root == MirPlaceRootKind::Binding
                                    ? source->binding
                                    : 0};
        if (!source->projections.empty()) {
          if (source->projections.size() != 1 ||
              source->projections.front().kind !=
                  MirProjectionKind::PackElement ||
              !mirConcretePackElementType(body, *source))
            return false;
          root.packElement = *source->projections.front().constantIndex;
        }
        if (!boundary(root) ||
            (root.kind == MirPlaceRootKind::Binding &&
             !mirRetainingParameterIndex(body, parameterTypes,
                                         parameterBindings, root)))
          return false;
        result.push_back(root);
        return true;
      }
      if (!parent || source->root != MirPlaceRootKind::Loan ||
          source->loan != parent ||
          std::any_of(source->projections.begin(), source->projections.end(),
                      [](const auto &part) {
                        return part.kind == MirProjectionKind::Dereference ||
                               part.kind == MirProjectionKind::RawDereference ||
                               part.kind == MirProjectionKind::RawIndex;
                      }))
        return false;
      return self(self, parent, result);
    };
    bool valid = sourceOrigin(loan->source, loan->parent);
    for (const auto &dependency : loan->additionalDependencies) {
      // A formal's other stored references name no storage of their own.
      if (loan->entry && !dependency.source && !dependency.parent)
        continue;
      valid = sourceOrigin(dependency.source, dependency.parent) && valid;
    }
    visiting.pop_back();
    return valid;
  };
  if (outer)
    for (const auto &block : input.blocks) {
      for (const auto &instruction : block.instructions) {
        if (const auto inputs = flow.retainingInputs.find(instruction.id);
            !instruction.tombstone &&
            instruction.kind == MirInstructionKind::Call &&
            inputs != flow.retainingInputs.end() &&
            std::find(flow.incompleteEffectInstructions.begin(),
                      flow.incompleteEffectInstructions.end(),
                      instruction.id) !=
                flow.incompleteEffectInstructions.end()) {
          Fact held = empty();
          for (const auto &[source, fact] : inputs->second)
            join(held, fact);
          outer->unknownCalls.push_back({block.id, instruction.id, held});
        }
        const auto writes = flow.storeInputsByTarget.find(instruction.id);
        if (instruction.tombstone || writes == flow.storeInputsByTarget.end())
          continue;
        for (const auto &[target, held] : writes->second) {
          if (!held || (!mirCallerStorage(input, target) &&
                        !mirMovedFormal(input, target)))
            continue;
          for (const auto id : *held) {
            MirOuterStore store{.block = block.id,
                                .instruction = instruction.id,
                                .target = target,
                                .loan = id};
            std::vector<Root> owners;
            if (origins(origins, id, owners) && owners.size() == 1)
              store.formal = mirRetainingParameterIndex(
                  body, parameterTypes, parameterBindings, owners.front());
            outer->stores.push_back(std::move(store));
          }
        }
      }
      const auto returned = flow.returned.find(block.id);
      if (block.terminator.kind != MirTerminatorKind::Return ||
          block.terminator.returnLoan || returned == flow.returned.end() ||
          !returned->second || input.returnType.kind != SemanticType::Class)
        continue;
      for (const auto id : *returned->second) {
        std::vector<Root> owners;
        if (!origins(origins, id, owners))
          outer->returns.emplace_back(block.id, id);
      }
    }
  result.returnedOrigins = std::vector<Root>{};
  for (const auto &[block, returned] : flow.returned) {
    (void)block;
    if (!returned) {
      result.returnedOrigins.reset();
      break;
    }
    for (const auto loan : *returned)
      if (!origins(origins, loan, *result.returnedOrigins)) {
        result.returnedOrigins.reset();
        break;
      }
    if (!result.returnedOrigins)
      break;
  }
  if (result.returnedOrigins) {
    auto &returned = *result.returnedOrigins;
    std::sort(returned.begin(), returned.end());
    returned.erase(std::unique(returned.begin(), returned.end()),
                   returned.end());
  }
  viewParts = true;
  // Static storage is the same root in every body: a store there is an
  // effect its callers see, as a store into an input is.
  const auto global = [&](Root root) {
    return root.kind == MirPlaceRootKind::Symbol &&
           std::none_of(body.places.begin(), body.places.end(),
                        [&](const MirPlace &place) {
                          return place.capture && place.symbol == root.identity;
                        });
  };
  for (const auto &[instruction, writes] : flow.storeInputsByTarget) {
    for (const auto &[target, input] : writes) {
      // Storage behind a reference that an input holds is no input of its
      // own. Callers map it to what that reference reaches (assumedWrites).
      if (target == callerReach) {
        if (!input || !input->empty())
          completeEffects = storesKnown = false;
        continue;
      }
      if (!boundary(target) && !global(target))
        continue;
      if (target.kind == MirPlaceRootKind::Binding) {
        const auto index = mirRetainingParameterIndex(
            body, parameterTypes, parameterBindings, target);
        if (!index)
          return result;
        // Replacing the callee's by-value parameter does not mutate caller
        // storage. Writes through its nested references require projected
        // provenance and deliberately remain unsupported here.
        if (parameterTypes[*index].kind != SemanticType::Reference)
          continue;
      }
      if (!input) {
        completeEffects = storesKnown = false;
        continue;
      }
      for (const auto id : *input) {
        std::vector<Root> owners;
        if (!origins(origins, id, owners)) {
          completeEffects = storesKnown = false;
          continue;
        }
        for (const auto origin : owners) {
          const MirRetainingStoreEffect effect{target, origin};
          result.effects.push_back(effect);
          result.writeEffects[instruction].push_back(effect);
        }
      }
    }
  }
  std::sort(result.effects.begin(), result.effects.end());
  result.effects.erase(
      std::unique(result.effects.begin(), result.effects.end()),
      result.effects.end());
  for (auto &[instruction, effects] : result.writeEffects) {
    (void)instruction;
    std::sort(effects.begin(), effects.end());
    effects.erase(std::unique(effects.begin(), effects.end()), effects.end());
  }
  result.complete = completeEffects;
  // RFC 0003 M6: an override called on caller storage, the receiver or a
  // reference formal's referent, with no argument that may hold a borrow.
  const auto callerStorageOverride = [&](MirInstructionId id) {
    const MirInstruction *call = nullptr;
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions)
        if (instruction.id == id)
          call = &instruction;
    const auto *declared =
        call != nullptr && context.program &&
                call->kind == MirInstructionKind::Call &&
                call->dispatch == CallDispatch::Virtual &&
                call->functionTarget && call->receiver
            ? context.program->findFunctionInstance(*call->functionTarget)
            : nullptr;
    if (declared == nullptr || !declared->declaredStores.empty() ||
        std::ranges::any_of(call->operands, [&](const MirOperand &operand) {
          const auto *place = body.findPlace(operand.place);
          return mayStoreBorrow(
              context,
              withoutReference(operand.type.kind == SemanticType::Unknown &&
                                       place
                                   ? place->type
                                   : operand.type),
              true);
        }))
      return false;
    const MirOperand *operand = &*call->receiver;
    for (std::size_t depth = 0; depth < 8; ++depth) {
      if (operand->kind == MirOperandKind::Value) {
        const auto *producer = mir_detail::definitionFor(body, operand->value);
        if (producer == nullptr || producer->operands.size() != 1)
          return false;
        operand = &producer->operands.front();
        continue;
      }
      const auto *place = body.findPlace(operand->place);
      if (place == nullptr)
        return false;
      if (place->root == MirPlaceRootKind::This)
        return true;
      const auto index = place->root == MirPlaceRootKind::Binding
                             ? mirRetainingParameterIndex(
                                   body, parameterTypes, parameterBindings,
                                   {MirPlaceRootKind::Binding, place->binding})
                             : std::nullopt;
      return index && *index < parameterTypes.size() &&
             parameterTypes[*index].kind == SemanticType::Reference;
    }
    return false;
  };
  if (!result.complete && storesKnown && result.returnedOrigins &&
      !flow.incompleteEffectInstructions.empty() &&
      std::ranges::all_of(flow.incompleteEffectInstructions,
                          callerStorageOverride) &&
      std::ranges::all_of(*result.returnedOrigins, [&](Root root) {
        const auto index =
            root.kind == MirPlaceRootKind::Binding
                ? mirRetainingParameterIndex(body, parameterTypes,
                                             parameterBindings, root)
                : std::nullopt;
        return index && *index < parameterTypes.size() &&
               parameterTypes[*index].kind != SemanticType::Reference;
      }))
    result.returnedOriginsBesideOverrides = result.returnedOrigins;
  if (!result.complete)
    result.returnedOrigins.reset();
  result.unresolved = flow.incompleteEffectInstructions;
  result.otherwiseComplete =
      storesKnown && (flow.effectsComplete || !result.unresolved.empty());
  return result;
}

bool hasReceiver(const MirFunctionInstance &function) {
  return function.owner.has_value();
}
bool hasReceiver(const MirConstructorInstance &) { return true; }
template <class Callable>
MirRetainingStoreEffects importedEffects(const Callable &function,
                                         const std::string &record) {
  MirRetainingStoreEffects result{.returnedOrigins = std::vector<Root>{},
                                  .complete = true};
  bool valid = true;
  const auto root = [&](std::istream &input) -> Root {
    std::size_t index = 0;
    if (!(input >> index) || index > function.parameterBindings.size() ||
        (index == 0 && !hasReceiver(function))) {
      valid = false;
      return {};
    }
    return index == 0 ? Root{MirPlaceRootKind::This, 0}
                      : Root{MirPlaceRootKind::Binding,
                             function.parameterBindings[index - 1]};
  };
  std::istringstream fields(record);
  std::string field;
  if (fields >> field)
    result.complete = field == "complete";
  while (fields >> field) {
    if (field == "?") {
      result.returnedOrigins.reset();
      continue;
    }
    // What a text result holds, the receiver field a method returns and
    // what each input may keep are the text contracts' records.
    if (field.starts_with("t:") || field.starts_with("r:") ||
        field.starts_with("k:") || field.starts_with("h:"))
      continue;
    std::istringstream input(field);
    const auto first = root(input);
    if (input.get() == '<')
      result.effects.push_back({first, root(input)});
    else if (result.returnedOrigins)
      result.returnedOrigins->push_back(first);
  }
  if (!valid)
    return {};
  if (result.returnedOrigins)
    std::ranges::sort(*result.returnedOrigins);
  std::ranges::sort(result.effects);
  return result;
}

MirRetainingStoreEffects deriveEffects(const MirFunctionInstance &function,
                                       AnalysisContext &context) {
  if (context.program && context.program->checkedPackageDefinition(function.id))
    return importedEffects(
        function, context.program->checkedPackageRetention(function.id));
  MirRetainingStoreEffects result;
  // The private process allocator ABI takes only scalar/raw-address inputs
  // and retains none of them. This is not a purity or memory-validity fact:
  // allocation, release, and output-status writes keep their normal effects.
  // Recheck the exact declaration before using its non-retention contract;
  // arbitrary native declarations still remain unknown.
  if (context.program &&
      function.processMemoryOperation != ProcessMemoryRuntimeOperation::None &&
      mir_detail::exactProcessMemoryRuntimeFunction(*context.program,
                                                    function)) {
    result.complete = true;
    return result;
  }
  if (function.definitionKind == MirDefinitionKind::Source &&
      function.body.kind == MirBodyKind::Function)
    result = deriveSourceEffects(
        function.body, function.parameterTypes, function.parameterBindings,
        function.staticMember ? std::nullopt : function.owner, context);
  // Callers depend on the signature: a store it declares may happen whether
  // or not this body performs it. Generic packs have no declared stores.
  if (function.parameterBindings.size() == function.parameterTypes.size()) {
    const auto root = [&](std::size_t input) {
      return input == 0 ? Root{MirPlaceRootKind::This, 0}
                        : Root{MirPlaceRootKind::Binding,
                               function.parameterBindings[input - 1]};
    };
    for (const auto &store : function.declaredStores)
      if (store.permitted && store.assumed &&
          (store.source == 0 || !context.program ||
           mirTypeMayHoldBorrow(*context.program,
                                function.parameterTypes[store.source - 1])))
        result.effects.push_back({root(store.destination), root(store.source)});
    std::ranges::sort(result.effects);
    result.effects.erase(std::ranges::unique(result.effects).begin(),
                         result.effects.end());
  }
  return result;
}

MirRetainingStoreEffects
deriveConstructorEffectsUncached(const MirConstructorInstance &constructor,
                                 AnalysisContext &context);
MirRetainingStoreEffects
deriveConstructorEffects(const MirConstructorInstance &constructor,
                         AnalysisContext &context) {
  if (const auto *cached =
          context.lookup(context.constructorEffects, constructor.id))
    return *cached;
  SummaryReads reads(context);
  auto result = deriveConstructorEffectsUncached(constructor, context);
  reads.remember(context.constructorEffects, constructor.id, result);
  return result;
}
MirRetainingStoreEffects
deriveConstructorEffectsUncached(const MirConstructorInstance &constructor,
                                 AnalysisContext &context) {
  if (const auto *record =
          context.program ? context.program->packageConstructor(constructor.id)
                          : nullptr)
    return importedEffects(constructor, *record);
  if (constructor.definitionKind != MirDefinitionKind::Source ||
      constructor.body.kind != MirBodyKind::Constructor ||
      !context.enter(context.activeConstructors, constructor.id))
    return {};
  auto result = deriveSourceEffects(
      constructor.body, constructor.parameterTypes,
      constructor.parameterBindings, constructor.owner, context);
  context.activeConstructors.erase(constructor.id);
  if (!result.complete)
    return result;
  // A compiler-owned storage class keeps its constructor's inputs in storage
  // its MIR body does not show: the body only retires the moved parameter.
  // The constructed object holds whatever each input held.
  if (const auto *owner = context.program ? context.program->findClassInstance(
                                                constructor.owner)
                                          : nullptr;
      owner && owner->compilerCapability != CompilerCapabilityTypeKind::None)
    for (std::size_t index = 0; index < constructor.parameterTypes.size() &&
                                index < constructor.parameterBindings.size();
         ++index) {
      const auto &type = constructor.parameterTypes[index];
      const SemanticType &held =
          type.kind == SemanticType::Reference && type.arguments.size() == 1
              ? type.arguments.front()
              : type;
      if (!mayStoreBorrow(context, held, true))
        continue;
      const MirRetainingStoreEffect effect{
          .destination = {MirPlaceRootKind::This, 0},
          .source = {MirPlaceRootKind::Binding,
                     constructor.parameterBindings[index]}};
      if (std::find(result.effects.begin(), result.effects.end(), effect) ==
          result.effects.end())
        result.effects.push_back(effect);
    }
  // Reference fields publish through the constructor's initializer schedule,
  // not an Initialize instruction. Recover each exact escaping publication;
  // the declared summary alone is not evidence that the initializer stores it.
  const auto *owner =
      context.program ? context.program->findClassInstance(constructor.owner)
                      : nullptr;
  for (const auto &initializer : constructor.initializers) {
    if (!initializer.storesReference)
      continue;
    const auto unknown = [&]() {
      result.complete = false;
      return result;
    };
    if (!owner || initializer.kind != ConstructorInitializerTargetKind::Field ||
        !initializer.field || initializer.arguments.size() != 1 ||
        initializer.targetType.kind != SemanticType::Reference ||
        initializer.targetType.arguments.size() != 1 ||
        initializer.borrowAccess != initializer.targetType.referenceAccess)
      return unknown();
    const auto exactField = [&](const auto &field) {
      return field.symbol == initializer.field &&
             field.type == initializer.targetType;
    };
    if (std::count_if(owner->declaredFields.begin(),
                      owner->declaredFields.end(), exactField) != 1 ||
        std::count_if(constructor.initializers.begin(),
                      constructor.initializers.end(),
                      [&](const auto &candidate) {
                        return candidate.field == initializer.field;
                      }) != 1)
      return unknown();
    const MirLoan *publication = nullptr;
    for (const auto &loan : constructor.body.loans) {
      if (loan.kind != MirLoanKind::Stored || !loan.escapes ||
          loan.storedField != initializer.field)
        continue;
      if (publication || loan.access != initializer.borrowAccess ||
          !loan.additionalDependencies.empty() ||
          (loan.producedBy != initializer.arguments.front() &&
           !(loan.entry && !loan.producedBy)))
        return unknown();
      publication = &loan;
    }
    const auto sourceId =
        publication ? mir_detail::borrowSourceForPlace(constructor.body,
                                                       publication->source, 0)
                    : std::nullopt;
    const auto *source =
        sourceId ? constructor.body.findPlace(*sourceId) : nullptr;
    if (!source || source->root != MirPlaceRootKind::Binding || source->capture)
      return unknown();
    Root origin{MirPlaceRootKind::Binding, source->binding};
    std::size_t projection = 0;
    if (!source->projections.empty() &&
        source->projections.front().kind == MirProjectionKind::PackElement) {
      if (!mirConcretePackElementType(constructor.body, *source))
        return unknown();
      origin.packElement = *source->projections.front().constantIndex;
      ++projection;
    }
    // Reference-field publication names the formal's referent. Accept only
    // its single checked dereference, never arbitrary projected/raw storage.
    const bool dereferenced = projection < source->projections.size();
    if (dereferenced && (source->projections.size() != projection + 1 ||
                         source->projections[projection].kind !=
                             MirProjectionKind::Dereference))
      return unknown();
    const auto parameter =
        mirRetainingParameterIndex(constructor.body, constructor.parameterTypes,
                                   constructor.parameterBindings, origin);
    const auto &sourceType = dereferenced
                                 ? initializer.targetType.arguments.front()
                                 : initializer.targetType;
    if (!parameter ||
        constructor.parameterTypes[*parameter] != initializer.targetType ||
        source->type != sourceType)
      return unknown();
    result.effects.push_back({{MirPlaceRootKind::This, 0}, origin});
  }
  std::sort(result.effects.begin(), result.effects.end());
  result.effects.erase(
      std::unique(result.effects.begin(), result.effects.end()),
      result.effects.end());
  return result;
}

// Solve finite store and return relations over formal roots across all
// reachable static helpers. Bottom is an empty relation, not a certificate:
// callers consume it only after every dependent body reaches a fixed point.
// Unsupported bodies/calls move to unknown and propagate to every caller.
void solveCallEffects(const MirBody &body, AnalysisContext &context,
                      const MirFunctionInstance *root = nullptr) {
  if (!context.program)
    return;
  std::map<HirFunctionInstanceId, const MirFunctionInstance *> functions;
  std::map<HirFunctionInstanceId, std::set<HirFunctionInstanceId>> callers;
  std::deque<HirFunctionInstanceId> discover;
  const auto add = [&](HirFunctionInstanceId id) {
    // Previously cached entries describe a closed, already converged reachable
    // graph in this immutable program. New callers can consume them directly.
    // Entries added by this solve are also in functions and participate in its
    // fixed point before this query returns.
    if (context.callEffects.contains(id))
      return;
    // A previous component already closed this relation. It names only
    // formal roots, never body-local write sites. The independent verifier
    // does not install predecessors.
    if (id && id <= context.predecessors.size()) {
      const auto &retention = context.predecessors[id - 1].retention;
      if (retention) {
        context.callEffects.emplace(
            id, MirRetainingStoreEffects{.effects = retention->effects,
                                         .returnedOrigins =
                                             retention->returnedOrigins,
                                         .complete = retention->complete});
        context.changed(id);
        return;
      }
    }
    const auto *function = root && root->id == id
                               ? root
                               : context.program->findFunctionInstance(id);
    // A package supplies the closed relation in place of the body.
    if (function && context.program->checkedPackageDefinition(id)) {
      context.callEffects.emplace(id, deriveEffects(*function, context));
      context.changed(id);
      return;
    }
    if (auto *shared = context.shared; shared && function) {
      context.callEffects.emplace(id, parentCallEffects(*function, *shared));
      context.changed(id);
      return;
    }
    functions.emplace(id, function);
    context.callEffects.emplace(
        id, MirRetainingStoreEffects{.returnedOrigins = std::vector<Root>{},
                                     .complete = function != nullptr});
    context.changed(id);
    if (function)
      discover.push_back(id);
  };
  const auto scan = [&](const MirBody &candidate,
                        std::optional<HirFunctionInstanceId> caller) {
    // Constructor and cleanup bodies participate in the caller's summary.
    // Discover their helper calls too, so later changes to those helpers
    // invalidate the enclosing function instead of leaving a provisional fact.
    std::set<const MirBody *> visited;
    const auto walk = [&](const auto &self, const MirBody &nested) -> void {
      // A missed edge may make a result conservative, but must never make
      // such a provisional result available to a later component.
      if (!nested.entry)
        context.observedPendingBody = true;
      if (!visited.insert(&nested).second)
        return;
      const auto cleanup = [&](const MirDropType &recipe) {
        for (const auto target : cleanupDestructorReach(
                 *context.program, context.selections(), recipe))
          if (const auto *destructor =
                  context.program->findDestructorInstance(target);
              destructor && !context.program->packageDestructor(target))
            self(self, destructor->body);
      };
      for (const auto &drop : nested.dropObligations)
        cleanup(drop.dropType);
      for (const auto &block : nested.blocks)
        for (const auto &instruction : block.instructions) {
          // A virtual call whose signature declares stores reads the declared
          // function's effects as obligations, like a static call's.
          const auto *declared =
              instruction.kind == MirInstructionKind::Call &&
                      instruction.dispatch == CallDispatch::Virtual &&
                      instruction.functionTarget
                  ? context.program->findFunctionInstance(
                        *instruction.functionTarget)
                  : nullptr;
          if (instruction.kind == MirInstructionKind::Call &&
              (instruction.dispatch == CallDispatch::Static ||
               (declared && !declared->declaredStores.empty())) &&
              instruction.functionTarget) {
            const auto target = *instruction.functionTarget;
            add(target);
            if (caller)
              callers[target].insert(*caller);
          }
          // A called lambda's body runs as part of its caller, which reads
          // the effects of what that body calls. Without these edges a
          // caller derived before those callees settle would keep their
          // provisional effects.
          if (instruction.kind == MirInstructionKind::Call &&
              instruction.lambdaTarget)
            if (const auto *lambda =
                    context.program->findLambda(*instruction.lambdaTarget))
              self(self, lambda->body);
          if (instruction.constructorTarget)
            if (const auto *constructor =
                    context.program->findConstructorInstance(
                        *instruction.constructorTarget);
                constructor &&
                !context.program->packageConstructor(constructor->id))
              self(self, constructor->body);
          if (instruction.elementCleanup)
            cleanup(*instruction.elementCleanup);
          if (instruction.replacementCleanup)
            cleanup(*instruction.replacementCleanup);
        }
    };
    walk(walk, candidate);
  };
  if (root)
    add(root->id);
  else
    scan(body, std::nullopt);
  while (!discover.empty()) {
    const auto id = discover.front();
    discover.pop_front();
    scan(functions.at(id)->body, id);
  }

  // Solve a function after the ones it calls. Otherwise it is solved again as
  // each of their relations grows.
  std::map<HirFunctionInstanceId, std::vector<HirFunctionInstanceId>> callees;
  for (const auto &[callee, from] : callers)
    if (functions.contains(callee))
      for (const auto caller : from)
        callees[caller].push_back(callee);
  std::map<HirFunctionInstanceId, std::size_t> order;
  std::vector<HirFunctionInstanceId> solveOrder;
  std::vector<std::pair<HirFunctionInstanceId, std::size_t>> path;
  std::set<HirFunctionInstanceId> entered;
  for (const auto &[start, function] : functions) {
    if (entered.insert(start).second)
      path.emplace_back(start, 0);
    while (!path.empty()) {
      const auto id = path.back().first;
      const auto &next = callees[id];
      if (path.back().second == next.size()) {
        order.emplace(id, solveOrder.size());
        solveOrder.push_back(id);
        path.pop_back();
      } else if (const auto callee = next[path.back().second++];
                 entered.insert(callee).second) {
        path.emplace_back(callee, 0);
      }
    }
  }

  struct ActiveSolve {
    std::size_t &count;
    explicit ActiveSolve(std::size_t &count) : count(++count) {}
    ~ActiveSolve() { --count; }
  } active(context.activeSolves);
  std::set<std::size_t> pending;
  for (const auto &[id, function] : functions)
    if (function)
      pending.insert(order.at(id));
  while (!pending.empty()) {
    const auto id = solveOrder[*pending.begin()];
    pending.erase(pending.begin());
    auto &current = context.callEffects.at(id);
    auto next = deriveEffects(*functions.at(id), context);
    // Unknown remains absorbing for permission, while known obligations
    // continue growing through callers and recursive components.
    next.complete = next.complete && current.complete;
    if (next.complete) {
      if (next.returnedOrigins && current.returnedOrigins) {
        auto &returned = *next.returnedOrigins;
        returned.insert(returned.end(), current.returnedOrigins->begin(),
                        current.returnedOrigins->end());
        std::sort(returned.begin(), returned.end());
        returned.erase(std::unique(returned.begin(), returned.end()),
                       returned.end());
      } else {
        next.returnedOrigins.reset();
      }
    } else {
      next.returnedOrigins.reset();
    }
    next.effects.insert(next.effects.end(), current.effects.begin(),
                        current.effects.end());
    std::sort(next.effects.begin(), next.effects.end());
    next.effects.erase(std::unique(next.effects.begin(), next.effects.end()),
                       next.effects.end());
    // So do the operations that keep a summary from being complete.
    if (!current.complete) {
      next.otherwiseComplete =
          next.otherwiseComplete && current.otherwiseComplete;
      next.unresolved.insert(next.unresolved.end(), current.unresolved.begin(),
                             current.unresolved.end());
    }
    std::sort(next.unresolved.begin(), next.unresolved.end());
    next.unresolved.erase(
        std::unique(next.unresolved.begin(), next.unresolved.end()),
        next.unresolved.end());
    if (current.complete == next.complete && current.effects == next.effects &&
        current.writeEffects == next.writeEffects &&
        current.returnedOrigins == next.returnedOrigins &&
        current.unresolved == next.unresolved &&
        current.otherwiseComplete == next.otherwiseComplete)
      continue;
    current = std::move(next);
    context.changed(id);
    for (const auto caller : callers[id])
      pending.insert(order.at(caller));
  }
}
// A worker lane's parent solves the whole reachable graph under one lock, so
// no worker can read a recursive provisional fact, even if an exceptional
// solve aborts.
MirRetainingStoreEffects parentCallEffects(const MirFunctionInstance &function,
                                           SharedCallEffects &shared) {
  std::lock_guard lock(shared.mutex);
  if (shared.failure)
    std::rethrow_exception(shared.failure);
  auto &parent = *shared.parent;
  try {
    if (!parent.callEffects.contains(function.id))
      solveCallEffects(function.body, parent, &function);
  } catch (...) {
    shared.failure = std::current_exception();
    throw;
  }
  return parent.callEffects.at(function.id);
}
} // namespace

bool mirTextOnlyType(const SemanticType &type) {
  if (type.kind == SemanticType::StringView ||
      type.kind == SemanticType::CString)
    return true;
  if ((type.kind != SemanticType::Array && type.kind != SemanticType::Class) ||
      type.arguments.empty())
    return false;
  return std::all_of(type.arguments.begin(), type.arguments.end(),
                     [](const SemanticType &argument) {
                       return mirTextOnlyType(argument) ||
                              isPassiveScalarValueType(argument);
                     }) &&
         std::any_of(type.arguments.begin(), type.arguments.end(),
                     [](const SemanticType &argument) {
                       return mirTextOnlyType(argument);
                     });
}

bool mirOwnerlessTextOnlyType(const MirProgram &program,
                              const SemanticType &type) {
  // Text is the only borrow such a value may carry: every field, base and
  // argument, walked through the program, holds no reference, pointer-like
  // borrow or capture. An unresolved class fails closed.
  return mirTextOnlyType(type) &&
         !mayStoreBorrow(program, type, true, false, true);
}

bool mirTypeMayHoldBorrow(const MirProgram &program, const SemanticType &type) {
  return mayStoreBorrow(program, type, true);
}

bool mirConcretePayloadHasNoBorrow(const MirProgram &program,
                                   const MirClassInstance &model) {
  AnalysisContext context{.program = &program};
  std::set<HirClassInstanceId> visited;
  const auto inspect = [&](const auto &self,
                           const MirClassInstance &record) -> bool {
    if (!visited.insert(record.id).second)
      return true;
    if (record.compilerCapability != CompilerCapabilityTypeKind::None ||
        record.unionLayout || record.cOpaqueHandle ||
        record.lifecycleBoundBorrowCarrier || record.mutexGuardBorrowCarrier)
      return false;
    for (const auto &field : record.declaredFields)
      if (!field.staticText && !holdsNoBorrow(context, field.type, false, true))
        return false;
    for (const auto *bases : {&record.bases, &record.structuralBases})
      for (const auto &base : *bases) {
        const auto *parent = program.findClassInstance(base.instance);
        if (!parent || !self(self, *parent))
          return false;
      }
    return true;
  };
  return inspect(inspect, model);
}

struct MirCarrierAnalysis::Impl {
  AnalysisContext context;
  // Set while a MirCarrierAnalysisScope holds the program immutable.
  bool memoize = false;
  std::set<const MirBody *> programBodies;
  std::unordered_map<ClassId, std::vector<const MirClassInstance *>>
      classesByDeclaration;
  std::map<std::pair<const MirBody *, bool>, MirCarrierFlow> flows;
  // Flows of the same bodies analysed without program context.
  std::map<std::pair<const MirBody *, bool>, MirCarrierFlow> programlessFlows;
  // mirRememberedOpaqueResult answers: each walks the type's whole owned
  // graph, and program verification asks about every call's result.
  std::unordered_map<SemanticType, bool, AnalysisContext::StoreBorrowKeyHash>
      opaqueResults;
  mir_detail::MirOpaqueBorrowMemo opaqueWalks;
  std::uint64_t session = 0;
  explicit Impl(const MirProgram &program) : context{.program = &program} {}
};

namespace {
thread_local MirCarrierAnalysis *activeCarrierAnalysis = nullptr;
thread_local std::uint64_t nextCarrierSession = 0;
} // namespace

MirCarrierAnalysisScope::MirCarrierAnalysisScope(MirCarrierAnalysis &analysis)
    : previous(activeCarrierAnalysis) {
  auto &impl = *analysis.implementation;
  if (!impl.memoize) {
    impl.memoize = true;
    impl.session = ++nextCarrierSession;
    for (const auto &instance : impl.context.program->classInstances())
      impl.classesByDeclaration[instance.type.classId].push_back(&instance);
    for (const MirBodyAddress address :
         enumerateMirBodyAddresses(*impl.context.program))
      if (const MirBody *body = findMirBody(*impl.context.program, address))
        impl.programBodies.insert(body);
  }
  activeCarrierAnalysis = &analysis;
}

MirCarrierAnalysisScope::~MirCarrierAnalysisScope() {
  activeCarrierAnalysis = previous;
}

MirCarrierAnalysis *activeMirCarrierAnalysis(const MirProgram &program) {
  return activeCarrierAnalysis && &activeCarrierAnalysis->program() == &program
             ? activeCarrierAnalysis
             : nullptr;
}

bool mirRememberedOpaqueResult(
    const MirProgram &program, const SemanticType &type,
    const std::function<bool(mir_detail::MirOpaqueBorrowMemo &)> &compute) {
  auto *analysis = activeMirCarrierAnalysis(program);
  if (analysis == nullptr || !analysis->implementation->memoize) {
    mir_detail::MirOpaqueBorrowMemo walks;
    return compute(walks);
  }
  auto &answers = analysis->implementation->opaqueResults;
  if (const auto found = answers.find(type); found != answers.end())
    return found->second;
  const bool answer = compute(analysis->implementation->opaqueWalks);
  answers.emplace(type, answer);
  return answer;
}

const MirClassInstance *findMirClassByType(const MirProgram &program,
                                           const SemanticType &type,
                                           MirClassTypeMatch match) {
  const auto search = [&](const auto &rows,
                          auto instanceOf) -> const MirClassInstance * {
    const MirClassInstance *found = nullptr;
    for (const auto &row : rows) {
      const auto &instance = instanceOf(row);
      if (instance.type.classId != type.classId || instance.type != type)
        continue;
      if (match == MirClassTypeMatch::First)
        return &instance;
      if (found)
        return nullptr;
      found = &instance;
    }
    return found;
  };
  if (const auto *analysis = activeMirCarrierAnalysis(program)) {
    const auto &classes = analysis->implementation->classesByDeclaration;
    const auto it = classes.find(type.classId);
    if (it == classes.end())
      return nullptr;
    return search(it->second, [](const MirClassInstance *row) -> const auto & {
      return *row;
    });
  }
  if (match == MirClassTypeMatch::First) {
    const auto found = program.findClassByType(type);
    return found == program.classInstances().end() ? nullptr : &*found;
  }
  return search(program.classInstances(), std::identity{});
}

std::uint64_t activeMirCarrierSession(const MirProgram &program) {
  const auto *analysis = activeMirCarrierAnalysis(program);
  return analysis ? analysis->implementation->session : 0;
}

unsigned MirBodyWorkers::count(std::size_t functions, unsigned jobs) {
  // The last groups of a program have few bodies, but its largest.
  return static_cast<unsigned>(
      std::clamp<std::size_t>(functions, 1, std::clamp(jobs, 1u, 8u)));
}

void MirBodyWorkers::run(
    unsigned workers, std::size_t bodies, MirCarrierAnalysis *parent,
    Input input,
    const std::function<void(std::size_t, MirCarrierAnalysis *)> &process) {
  struct Lane {
    std::unique_ptr<MirCarrierAnalysis> analysis;
    std::size_t index = 0;
    std::exception_ptr failure;
  };
  std::vector<Lane> lanes(workers);
  SharedCallEffects shared{.parent = parent ? &parent->implementation->context
                                            : nullptr};
  std::atomic<std::size_t> next = 0;
  const auto run = [&](unsigned i) {
    auto &lane = lanes[i];
    try {
      std::optional<MirCarrierAnalysisScope> scope;
      if (parent) {
        lane.analysis = std::make_unique<MirCarrierAnalysis>(parent->program());
        lane.analysis->implementation->context.shared = &shared;
        lane.analysis->implementation->context.settledSummaries =
            parent->implementation->context.settledSummaries;
        if (input == Input::WholeProgram)
          scope.emplace(*lane.analysis);
      }
      for (;;) {
        lane.index = next.fetch_add(1, std::memory_order_relaxed);
        if (lane.index >= bodies)
          break;
        process(lane.index, lane.analysis.get());
      }
    } catch (...) {
      lane.failure = std::current_exception();
    }
  };
  std::vector<llvm::thread> threads;
  threads.reserve(workers);
  const auto join = [&] {
    for (auto &thread : threads)
      thread.join();
  };
  try {
    for (unsigned i = 0; i < workers; ++i)
      threads.emplace_back(std::optional<unsigned>{8u << 20}, run, i);
  } catch (...) {
    join();
    throw;
  }
  join();
  const Lane *failed = nullptr;
  for (const auto &lane : lanes)
    if (lane.failure && (!failed || lane.index < failed->index))
      failed = &lane;
  if (failed)
    std::rethrow_exception(failed->failure);

  // Later program contracts consume the same body flows as serial checking.
  // Detached caller bodies may change or disappear and are never retained.
  if (parent && input == Input::WholeProgram) {
    auto &target = *parent->implementation;
    for (auto &lane : lanes) {
      auto &from = *lane.analysis->implementation;
      target.flows.merge(from.flows);
      target.programlessFlows.merge(from.programlessFlows);
    }
  }
}

MirCarrierAnalysis::MirCarrierAnalysis(const MirProgram &program)
    : implementation(std::make_unique<Impl>(program)) {}
void MirCarrierAnalysis::readPredecessors(
    std::span<const mir_detail::MirFunctionSummary> summaries) {
  implementation->context.predecessors = summaries;
  implementation->context.settledSummaries = summaries;
}

void MirCarrierAnalysis::publishPredecessors(
    std::span<mir_detail::MirFunctionSummary> summaries) {
  const auto &context = implementation->context;
  if (context.observedPendingBody ||
      context.predecessors.data() != summaries.data())
    return;
  for (const auto &[id, proof] : context.callEffects) {
    if (!id || id > summaries.size() || summaries[id - 1].retention)
      continue;
    const auto *function = program().findFunctionInstance(id);
    if (function && function->body.entry)
      summaries[id - 1].retention =
          mir_detail::MirFunctionSummary::projectRetention(*function, proof);
  }
  const auto settle = [&](HirFunctionInstanceId id, const OuterTargets &value) {
    if (!id || id > summaries.size() || summaries[id - 1].storeTargets)
      return;
    const auto *function = program().findFunctionInstance(id);
    if (function && function->body.entry)
      summaries[id - 1].storeTargets = value;
  };
  for (const auto &[id, cached] : context.functionTargets)
    if (context.unchangedSince(cached.generation, cached.reads))
      settle(id, cached.value);
}

MirCarrierAnalysis::~MirCarrierAnalysis() = default;

const MirProgram &MirCarrierAnalysis::program() const {
  return *implementation->context.program;
}

MirCarrierFlow MirCarrierAnalysis::flow(const MirBody &body,
                                        bool includeBlockEntries) {
  auto &impl = *implementation;
  const bool memoized = impl.memoize && impl.programBodies.contains(&body);
  if (memoized)
    if (const auto found = impl.flows.find({&body, includeBlockEntries});
        found != impl.flows.end())
      return found->second;
  auto &context = impl.context;
  solveCallEffects(body, context);
  auto result = deriveFlow(body, context, false, {.all = includeBlockEntries});
  if (memoized)
    impl.flows.emplace(std::pair{&body, includeBlockEntries}, result);
  return result;
}

std::optional<ApplicationInventory>
applicationInventory(const SemanticModel &model, const SourceGraph &graph,
                     const HirProgram &hir, const MirProgram &program,
                     const PersistentInstanceIdentities &ids) {
  const bool partial = omittedEntry(program);
  AnalysisContext context{.program = &program};
  const auto &choices = context.selections();
  if (!choices.complete)
    return std::nullopt;
  const auto shapes = applicationClassShapes(model, hir);
  ApplicationInventory result;
  // The set of address-taken bodies is a whole-program input too; see
  // indirectTargets. Admit only already known, dependency-defined lambda
  // adapters in the edited fragment.
  const auto *entry = graph.findUnit(graph.entryUnit());
  if (!entry)
    return std::nullopt;
  for (const auto address : enumerateMirBodyAddresses(program)) {
    const auto *body = findMirBody(program, address);
    if (!body)
      continue;
    for (const auto &block : body->blocks)
      for (const auto &inst : block.instructions) {
        if (inst.tombstone)
          continue;
        if (!inst.functionPointerLambdaTarget)
          continue;
        const auto id = *inst.functionPointerLambdaTarget;
        if (!id || id > ids.lambdas.size() || ids.lambdas[id - 1].empty())
          return std::nullopt;
        const auto *source = hir.lambdaInstances()[id - 1].source;
        if (partial && (!source || source->bracket().generated ||
                        source->bracket().expansion))
          return std::nullopt;
        // Indirect targets record the application's own lambdas by the
        // function that defines them.
        if (source &&
            std::ranges::any_of(graph.sourceUnits(), [&](const auto &unit) {
              return unit.role == SourceUnitRole::Application &&
                     unit.packageIdentity == entry->packageIdentity &&
                     unit.path.string() == source->bracket().source.text();
            }))
          continue;
        result.pointerTargets.insert(ids.lambdas[id - 1]);
      }
  }
  for (const auto &view : program.classInstances()) {
    if (!view.abstract && !view.polymorphic)
      continue;
    if (!view.id || view.id > shapes.size() || shapes[view.id - 1].empty())
      return std::nullopt;
    auto &entries = result.implementations[shapes[view.id - 1]];
    // What the analysis assumed omitted code still creates.
    if (const auto *hidden = choices.hiddenOf(view.id))
      entries.insert(hidden->begin(), hidden->end());
    if (const auto found = choices.concrete.find(view.id);
        found != choices.concrete.end())
      for (auto id : found->second) {
        if (!id || id > shapes.size() || shapes[id - 1].empty())
          return std::nullopt;
        const auto *type = program.findClassInstance(id);
        if (!type)
          return std::nullopt;
        entries.emplace(shapes[id - 1],
                        holdsNoBorrow(context, type->type, false, true));
      }
  }
  return result;
}

std::optional<IndirectTargets>
indirectTargets(const SourceGraph &graph, const HirProgram &hir,
                const MirProgram &program,
                const PersistentInstanceIdentities &ids) {
  IndirectTargets result;
  const auto *entry = graph.findUnit(graph.entryUnit());
  if (!entry)
    return std::nullopt;
  // The application function whose body defines a lambda: an edit replaces
  // the lambda with it.
  const auto owner =
      [&](const HirLambda &lambda) -> std::optional<std::string> {
    if (!lambda.source)
      return std::nullopt;
    const auto &bracket = lambda.source->bracket();
    const auto path = bracket.source.text();
    if (std::ranges::none_of(graph.sourceUnits(), [&](const auto &unit) {
          return unit.role == SourceUnitRole::Application &&
                 unit.packageIdentity == entry->packageIdentity &&
                 unit.path.string() == path;
        }))
      return std::string();
    const FunctionDecl *best = nullptr;
    for (const auto &row : hir.functionInstances()) {
      if (!row.source || !row.source->body())
        continue;
      const auto &extent = row.source->body()->extent();
      if (extent && extent->source == path &&
          extent->start <= bracket.position && bracket.position < extent->end &&
          (!best || extent->start > best->body()->extent()->start))
        best = row.source;
    }
    if (!best)
      return std::nullopt;
    return std::string(best->name().source.text()) + ":" +
           std::to_string(best->name().position);
  };
  const auto function = [&](HirFunctionInstanceId id,
                            std::set<std::string> &into) {
    if (!id || id > ids.functions.size() || ids.functions[id - 1].empty())
      return false;
    into.insert(ids.functions[id - 1]);
    return true;
  };
  const auto lambda = [&](HirLambdaId id) {
    if (!id || id > ids.lambdas.size() || ids.lambdas[id - 1].empty() ||
        id > hir.lambdaInstances().size())
      return false;
    const auto defined = owner(hir.lambdaInstances()[id - 1]);
    if (!defined)
      return false;
    if (defined->empty()) {
      result.pointerLambdas.insert(ids.lambdas[id - 1]);
    } else {
      result.lambdaOwners[*defined];
      result.ownedLambdas[*defined].push_back(id);
    }
    return true;
  };
  // An edited program cannot analyse an indirect call while a recorded
  // target has no instance in it.
  const bool incomplete = program.assumedPointerTargets().incomplete;
  for (const auto address : enumerateMirBodyAddresses(program)) {
    const auto *body = findMirBody(program, address);
    if (!body)
      continue;
    for (const auto &block : body->blocks)
      for (const auto &inst : block.instructions) {
        if (inst.tombstone)
          continue;
        if (inst.intrinsic == IntrinsicKind::FunctionPointerInvoke) {
          if (incomplete)
            return std::nullopt;
        }
        if (inst.functionPointerFunctionTarget &&
            !function(*inst.functionPointerFunctionTarget,
                      result.pointerFunctions))
          return std::nullopt;
        if (const auto target = inst.functionPointerLambdaTarget) {
          if (!lambda(*target))
            return std::nullopt;
          result.addressTakenLambdas.insert(ids.lambdas[*target - 1]);
        }
        if (inst.nativeCallbackAdapter) {
          const auto *callback =
              program.findNativeCallbackAdapter(*inst.nativeCallbackAdapter);
          if (!callback || !function(callback->target, result.adapterFunctions))
            return std::nullopt;
        }
        if (inst.threadTaskAdapter) {
          const auto *task =
              program.findThreadTaskAdapter(*inst.threadTaskAdapter);
          if (!task ||
              (task->functionTarget &&
               !function(*task->functionTarget, result.adapterFunctions)) ||
              (task->lambdaTarget && !lambda(*task->lambdaTarget)))
            return std::nullopt;
        }
      }
  }
  return result;
}

bool MirCarrierAnalysis::requiresClassInventory(const MirBody &body) {
  auto &context = implementation->context;
  const auto &choices = context.selections();
  if (!choices.complete)
    return true;
  // Neither side of an erasure can disappear behind a precompiled call.
  // A consumer can introduce the first implementation, or the producer
  // could hide an implementation that carries checked dependencies.
  if (!context.borrowedImplementations) {
    auto &classes = context.borrowedImplementations.emplace();
    for (const auto &type : program().classInstances()) {
      if (!type.abstract)
        continue;
      context.abstractViews = true;
      const auto found = choices.concrete.find(type.id);
      if (found == choices.concrete.end())
        continue;
      for (const auto id : found->second) {
        const auto &concrete = program().findClassInstance(id)->type;
        if (!holdsNoBorrow(context, concrete, false, true)) {
          classes.insert(type.type.classId);
          classes.insert(concrete.classId);
        }
      }
    }
  }
  // Match the declaration across specializations, including indirect
  // storage and type arguments at conversions to an interface.
  const auto mentions = [&](const auto &self,
                            const SemanticType &type) -> bool {
    if (type.kind == SemanticType::Class &&
        context.borrowedImplementations->contains(type.classId))
      return true;
    return std::ranges::any_of(type.arguments, [&](const auto &argument) {
      return self(self, argument);
    });
  };
  if (!context.borrowedImplementations->empty() &&
      (mentions(mentions, body.returnType) ||
       std::ranges::any_of(
           body.places,
           [&](const auto &place) { return mentions(mentions, place.type); }) ||
       std::ranges::any_of(body.values, [&](const auto &value) {
         return mentions(mentions, value.info.type);
       })))
    return true;
  return context.abstractViews && flow(body).requiresClassInventory;
}

MirRetainingStoreEffects
MirCarrierAnalysis::retainingStores(HirFunctionInstanceId id) {
  auto &context = implementation->context;
  const auto *function = context.program->findFunctionInstance(id);
  if (!function)
    return {};
  solveCallEffects(function->body, context, function);
  return context.callEffects.at(id);
}

MirRetainingStoreEffects
MirCarrierAnalysis::constructorStores(HirConstructorInstanceId id) {
  auto &context = implementation->context;
  const auto *constructor = context.program->findConstructorInstance(id);
  if (!constructor)
    return {};
  solveCallEffects(constructor->body, context);
  return deriveConstructorEffects(*constructor, context);
}

std::vector<std::size_t>
MirCarrierAnalysis::constructedFrom(HirConstructorInstanceId id) {
  const auto *constructor =
      implementation->context.program->findConstructorInstance(id);
  std::vector<std::size_t> parameters;
  for (const auto &effect : constructorStores(id).effects)
    if (effect.destination.kind == MirPlaceRootKind::This)
      if (const auto index = mirRetainingParameterIndex(
              constructor->body, constructor->parameterTypes,
              constructor->parameterBindings, effect.source))
        parameters.push_back(*index);
  return parameters;
}

std::optional<std::vector<MirCarrierRoot>>
MirCarrierAnalysis::functionTargets(HirFunctionInstanceId id,
                                    bool withInputReach) {
  auto &context = implementation->context;
  const auto *function = context.program->findFunctionInstance(id);
  if (!function || context.program->checkedPackageDefinition(id) ||
      function->definitionKind != MirDefinitionKind::Source)
    return std::nullopt;
  solveCallEffects(function->body, context, function);
  return callerTargets(functionCallTargets(function, id, context),
                       withInputReach);
}

std::optional<std::vector<MirCarrierRoot>>
MirCarrierAnalysis::constructorTargets(HirConstructorInstanceId id) {
  auto &context = implementation->context;
  const auto *constructor = context.program->findConstructorInstance(id);
  if (!constructor)
    return std::nullopt;
  solveCallEffects(constructor->body, context);
  return callerTargets(cachedTargets(constructor, id,
                                     context.activeConstructorStores,
                                     context.constructorTargets, context));
}

std::optional<std::vector<MirCarrierRoot>>
MirCarrierAnalysis::lambdaTargets(HirLambdaId id, bool withInputReach) {
  auto &context = implementation->context;
  const auto *lambda = context.program->findLambda(id);
  if (!lambda)
    return std::nullopt;
  solveCallEffects(lambda->body, context);
  return callerTargets(cachedTargets(lambda, id, context.activeLambdaStores,
                                     context.lambdaTargets, context),
                       withInputReach);
}

std::optional<bool> MirCarrierAnalysis::closureRelays(HirLambdaId id) {
  auto &context = implementation->context;
  const auto *lambda = context.program->findLambda(id);
  if (!lambda)
    return std::nullopt;
  solveCallEffects(lambda->body, context);
  return closureResult(*lambda, id, context);
}

std::vector<std::size_t>
MirCarrierAnalysis::unkeptParameters(HirFunctionInstanceId id) {
  auto &context = implementation->context;
  const auto *function = context.program->findFunctionInstance(id);
  if (!function || context.program->checkedPackageDefinition(id) ||
      function->definitionKind != MirDefinitionKind::Source)
    return {};
  solveCallEffects(function->body, context, function);
  return lang::unkeptParameters(*function, context);
}

std::optional<std::vector<HirDestructorInstanceId>>
MirCarrierAnalysis::cleanupDestructors(const MirDropType &recipe) {
  return lang::cleanupDestructors(recipe, implementation->context);
}

MirOuterStores
MirCarrierAnalysis::outerStores(const MirBody &body,
                                const std::vector<SemanticType> &parameterTypes,
                                const std::vector<HirBindingId> &bindings,
                                std::optional<HirClassInstanceId> owner) {
  auto &context = implementation->context;
  solveCallEffects(body, context);
  MirOuterStores result;
  (void)deriveSourceEffects(body, parameterTypes, bindings, owner, context,
                            &result);
  return result;
}

std::optional<std::string>
MirCarrierAnalysis::packageConstructor(HirConstructorInstanceId id) {
  auto &context = implementation->context;
  const auto *constructor = context.program->findConstructorInstance(id);
  if (!constructor)
    return std::nullopt;
  solveCallEffects(constructor->body, context);
  if (!localConstructor(*constructor, context))
    return std::nullopt;
  return retentionRecord(*constructor,
                         deriveConstructorEffects(*constructor, context));
}

bool MirCarrierAnalysis::packageDestructor(HirDestructorInstanceId id) {
  auto &context = implementation->context;
  const auto *destructor = context.program->findDestructorInstance(id);
  if (!destructor)
    return false;
  solveCallEffects(destructor->body, context);
  return privateDestructor(id, context);
}

bool mirSelfOriginLoan(const MirBody &body, const MirLoan &loan) {
  const auto *source = body.findPlace(loan.source);
  if (!source || source->root != MirPlaceRootKind::Value ||
      !source->projections.empty() || loan.parent || loan.storedDependency ||
      !loan.additionalDependencies.empty())
    return false;
  const auto *producer = mir_detail::definitionFor(body, source->value);
  return producer && producer->kind == MirInstructionKind::Call &&
         producer->borrowOrigin == BorrowOriginKind::Global &&
         producer->loan == loan.id;
}

MirCarrierFlow deriveMirCarrierFlow(const MirBody &body,
                                    const MirProgram *program,
                                    bool includeBlockEntries) {
  if (program && activeCarrierAnalysis &&
      &activeCarrierAnalysis->program() == program)
    return activeCarrierAnalysis->flow(body, includeBlockEntries);
  // A program-less flow of one of the scope's own bodies is equally fixed.
  auto *memo =
      !program && activeCarrierAnalysis &&
              activeCarrierAnalysis->implementation->programBodies.contains(
                  &body)
          ? &activeCarrierAnalysis->implementation->programlessFlows
          : nullptr;
  if (memo)
    if (const auto found = memo->find({&body, includeBlockEntries});
        found != memo->end())
      return found->second;
  if (memo) {
    AnalysisContext context{.program = nullptr};
    auto result =
        deriveFlow(body, context, false, {.all = includeBlockEntries});
    memo->emplace(std::pair{&body, includeBlockEntries}, result);
    return result;
  }
  AnalysisContext context{.program = program};
  solveCallEffects(body, context);
  return deriveFlow(body, context, false, {.all = includeBlockEntries});
}

std::map<MirBlockId, std::optional<MirReturnedContents>>
deriveMirReturnedContents(const MirBody &body, const MirProgram &program) {
  // Concrete flow that keeps what formals held on entry in returned facts.
  // No closure capture is taken for the closure's contents here: a lambda
  // body's captures read as unknown.
  const std::vector<bool> noCaptures;
  const auto derive = [&](AnalysisContext &context) {
    solveCallEffects(body, context);
    return deriveFlow(body, context, false, {}, &noCaptures);
  };
  MirCarrierFlow flow;
  if (activeCarrierAnalysis && &activeCarrierAnalysis->program() == &program) {
    flow = derive(activeCarrierAnalysis->implementation->context);
  } else {
    AnalysisContext context{.program = &program};
    flow = derive(context);
  }
  std::map<MirBlockId, std::optional<MirReturnedContents>> result;
  for (const auto &[block, fact] : flow.returned) {
    if (!fact) {
      result.emplace(block, std::nullopt);
      continue;
    }
    MirReturnedContents contents;
    for (const MirLoanId loan : *fact)
      if (loan == callerContents)
        contents.callerContents = true;
      else
        contents.loans.push_back(loan);
    result.emplace(block, std::move(contents));
  }
  return result;
}

void indexMirCarrierFlowUses(MirBody &body) {
  // Use liveness pruning only with a complete index, including value-rooted
  // and projected places. An unfinished body may still lack some definitions.
  if (body.blocks.size() >= minCarrierLivenessBlocks && !body.values.empty() &&
      !rebuildMirValueUses(body))
    body.valueUses.clear();
}

MirCarrierFlow deriveMirPrefixCarrierFlow(MirBody &prefix, MirBlockId target,
                                          const MirProgram *program,
                                          MirCarrierAnalysis *analysis) {
  // The lowerer exclusively owns this unfinished body. Temporarily seal
  // its open exits and rebuild the use index, which can be stale even when
  // its size is right. Nothing else in the body changes during this query.
  // A chain of branch joins need not copy every instruction at every join.
  std::vector<MirTerminator *> open;
  auto savedUses = std::move(prefix.valueUses);
  llvm::scope_exit restore([&] {
    prefix.valueUses = std::move(savedUses);
    for (auto *end : open)
      end->kind = MirTerminatorKind::None;
  });
  for (auto &block : prefix.blocks)
    if (block.terminator.kind == MirTerminatorKind::None) {
      open.push_back(&block.terminator);
      block.terminator.kind = MirTerminatorKind::Unreachable;
    }
  indexMirCarrierFlowUses(prefix);

  if (!analysis && program)
    analysis = activeMirCarrierAnalysis(*program);
  AnalysisContext local{.program = program};
  auto &context = analysis ? analysis->implementation->context : local;
  solveCallEffects(prefix, context);
  return deriveFlow(prefix, context, false, {.block = target});
}

MirRetainingStoreEffects
deriveMirRetainingStoreEffects(const MirFunctionInstance &function,
                               const MirProgram *program) {
  AnalysisContext context{.program = program};
  if (!program)
    return deriveEffects(function, context);
  solveCallEffects(function.body, context, &function);
  return context.callEffects.at(function.id);
}
} // namespace lang
