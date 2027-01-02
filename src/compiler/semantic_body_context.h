#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lang {

class ConstructorDecl;
class FunctionDecl;

// ---- Body readiness ------------------------------------------------------
// Bounded analysis may leave a compiler-trusted body unanalysed until
// something demands it. Every analysis context answers "may a fact derived
// from this body be read here?" from one table: the body's state in the
// context. A body the table does not track was analysed in place (or is not
// subject to deferral), so it is always Analysed.
//
// The key names a body by kind and session-local id, so later body kinds
// (constructors, destructors) can share the table. It is an extension point,
// not a persistent identity: bodies are still found by AST pointer.
//
// Transitional state: the table is the readiness authority for compile-time
// paths, but deferredBodies/deferredBodyIndex (a deferred body's declaration
// context), analyzedBodies (bodies this analyzer ran) and
// constexprDefinitionsAnalyzed (executable definitions) remain alongside it.
// For the context's owner, a tracked body is Deferred exactly when it is in
// deferredBodyIndex and not in analyzedBodies; checkBodyContextConsistency
// asserts this under GTI_COMPILER_VALIDATION. See semantic-analysis.md,
// "Compile-Time Body Demand".

enum class BodyKind : std::uint8_t { Function, Constructor, Destructor };

struct BodyKey {
  BodyKind kind = BodyKind::Function;
  std::size_t id = 0;

  friend bool operator==(const BodyKey &, const BodyKey &) = default;
};

struct BodyKeyHash {
  [[nodiscard]] std::size_t operator()(const BodyKey &key) const {
    return key.id * 4 + static_cast<std::size_t>(key.kind);
  }
};

enum class BodyState : std::uint8_t {
  // Facts are final in this context.
  Analysed,
  // Being analysed (recursion): its facts are not available yet.
  InProgress,
  // Not analysed; the context's owner may analyse it on demand.
  Deferred,
  // Analysed in an adopted preamble but not yet reached by this analysis:
  // reaching it reports what it held back.
  HeldBack,
};

enum class BodyReadiness : std::uint8_t { Ready, Unavailable };

// One per body-analysis context. The request's root analyzer owns one; a
// worker that completes bodies in a private context of its own (the program
// effect worker) owns a fork; every other worker shares its creator's. Only
// the owner may change a body's state: a worker that is not the owner
// records a need instead of completing the body privately.
class BodyContext {
public:
  explicit BodyContext(const void *owner) : owner(owner) {}

  [[nodiscard]] bool ownedBy(const void *candidate) const {
    return owner == candidate;
  }

  // Starts tracking `declaration` in `state` (Deferred or HeldBack). Tracking
  // order is the resolution order, so it follows declaration order.
  // `compileTime`: a constexpr or procedural definition (see
  // compileTimeBodies).
  void track(const FunctionDecl &declaration, BodyKey key, BodyState state,
             bool compileTime) {
    const auto [entry, inserted] = entries.try_emplace(
        &declaration, Entry{.key = key, .state = state, .order = nextOrder});
    if (!inserted)
      return;
    ++nextOrder;
    keys.emplace(key, &declaration);
    if (compileTime)
      trackedCompileTime.push_back(&declaration);
    if (state != BodyState::Analysed)
      ++unfinished;
  }
  // The tracked constexpr and procedural definitions, in tracking order.
  [[nodiscard]] const std::vector<const FunctionDecl *> &
  compileTimeBodies() const {
    return trackedCompileTime;
  }
  // Whether any tracked body is not final yet; with none, nothing in this
  // context can need one.
  [[nodiscard]] bool anyUnfinished() const { return unfinished != 0; }

  [[nodiscard]] BodyState state(const FunctionDecl *declaration) const {
    if (declaration == nullptr)
      return BodyState::Analysed;
    const auto found = entries.find(declaration);
    return found == entries.end() ? BodyState::Analysed : found->second.state;
  }
  [[nodiscard]] BodyState state(BodyKey key) const {
    const auto found = keys.find(key);
    return found == keys.end() ? BodyState::Analysed : state(found->second);
  }
  // Deferred or held back: a fact derived from it is not available yet, but
  // the context's owner can make it available.
  [[nodiscard]] bool pending(const FunctionDecl *declaration) const {
    const BodyState current = state(declaration);
    return current == BodyState::Deferred || current == BodyState::HeldBack;
  }
  [[nodiscard]] bool tracked(const FunctionDecl *declaration) const {
    return declaration != nullptr && entries.contains(declaration);
  }
  [[nodiscard]] std::optional<BodyKey>
  key(const FunctionDecl *declaration) const {
    const auto found = entries.find(declaration);
    if (found == entries.end())
      return std::nullopt;
    return found->second.key;
  }
  [[nodiscard]] const FunctionDecl *declaration(BodyKey key) const {
    const auto found = keys.find(key);
    return found == keys.end() ? nullptr : found->second;
  }

  // The tracked bodies that are not final yet, in resolution order.
  [[nodiscard]] std::vector<const FunctionDecl *> unfinishedBodies() const {
    std::vector<const FunctionDecl *> bodies;
    for (const auto &[declaration, entry] : entries)
      if (entry.state != BodyState::Analysed)
        bodies.push_back(declaration);
    return inResolutionOrder(std::move(bodies));
  }

  // Revision advances whenever a pending body becomes Analysed, so an
  // attempt that began at an older revision may now succeed.
  [[nodiscard]] std::uint64_t revision() const { return currentRevision; }
  // Advances only when a constexpr or procedural body becomes Analysed: a
  // staged-evaluation snapshot depends on no other body.
  [[nodiscard]] std::uint64_t compileTimeRevision() const {
    return currentCompileTimeRevision;
  }

  void markInProgress(const FunctionDecl &declaration) {
    const auto found = entries.find(&declaration);
    if (found != entries.end() && found->second.state == BodyState::Deferred)
      found->second.state = BodyState::InProgress;
  }
  // Returns whether the body was pending or in progress before.
  // `compileTime`: the body is a constexpr or procedural definition, whose
  // facts a staged evaluation's closure may execute (compileTimeRevision).
  bool markAnalysed(const FunctionDecl &declaration, bool compileTime) {
    const auto found = entries.find(&declaration);
    if (found == entries.end() || found->second.state == BodyState::Analysed)
      return false;
    found->second.state = BodyState::Analysed;
    ++currentRevision;
    if (compileTime)
      ++currentCompileTimeRevision;
    --unfinished;
    return true;
  }

  // The declarations in `bodies` sorted into resolution (tracking) order,
  // without repeats.
  [[nodiscard]] std::vector<const FunctionDecl *>
  inResolutionOrder(std::vector<const FunctionDecl *> bodies) const {
    std::erase_if(bodies, [&](const FunctionDecl *body) {
      return !entries.contains(body);
    });
    std::sort(bodies.begin(), bodies.end(),
              [&](const FunctionDecl *left, const FunctionDecl *right) {
                return entries.at(left).order < entries.at(right).order;
              });
    bodies.erase(std::unique(bodies.begin(), bodies.end()), bodies.end());
    return bodies;
  }

  // A child context for a worker that completes bodies privately. It starts
  // from this context's states; its completions never change this context.
  [[nodiscard]] std::shared_ptr<BodyContext> fork(const void *child) const {
    auto forked = std::make_shared<BodyContext>(*this);
    forked->owner = child;
    forked->recordedNeeds.clear();
    forked->openAttempts.clear();
    forked->requestedBodies.clear();
    forked->resolvingAttempts = 0;
    return forked;
  }

  // ---- Needs ---------------------------------------------------------------
  // A demand that could not be met where it arose. It is recorded in the
  // innermost open attempt (see BodyAttemptNeeds), or, with none open, in the
  // request-level record that the frontend's net examines. Every need is
  // recorded, repeats included.
  void need(const FunctionDecl &declaration) {
    everNeeded.push_back(&declaration);
    if (!openAttempts.empty())
      openAttempts.back()->needs.push_back(&declaration);
    else {
      recordedNeeds.push_back(&declaration);
    }
  }
  // A constructor body that was left alone because an earlier build checked it,
  // and whose own facts the evaluator reads after all. Only the request can
  // meet this, by repeating the analysis with the body required, so forks share
  // one record.
  void needConstructor(const ConstructorDecl &declaration) {
    constructorNeeds->insert(&declaration);
  }
  [[nodiscard]] const std::unordered_set<const ConstructorDecl *> &
  neededConstructors() const {
    return *constructorNeeds;
  }
  // The ones that an earlier round of this request needed.
  void requireConstructors(
      const std::unordered_set<const ConstructorDecl *> &declarations) {
    requiredConstructors = declarations;
  }
  [[nodiscard]] bool
  constructorRequired(const ConstructorDecl &declaration) const {
    return requiredConstructors.contains(&declaration);
  }
  // An attempt whose result may be discarded and repeated collects the needs
  // recorded while it is open, by any analyzer sharing this context.
  struct AttemptNeeds {
    std::vector<const FunctionDecl *> needs;
    // Whether the attempt's owner can resolve its needs and repeat it. While
    // such an attempt is open, a sharing worker records a pending body
    // instead of analysing it privately.
    bool resolving = false;
    // Only a bounded, repeatable attempt owned by the active analyzer may
    // stop before producing a result to request helpers for staged HIR.
    const std::unordered_map<const FunctionDecl *, std::size_t> *reschedulable =
        nullptr;
    // Cache writes made while the attempt is open. They take effect only if
    // it ends clean (see commitWrites), so a result computed while a needed
    // body was unavailable never enters a cache.
    std::vector<std::function<void()>> writes;
    // Bodies a reader requested without needing them (see noteRequested).
    std::vector<const FunctionDecl *> requested;
    // What the attempt has to say if it stands, clean or not (see keep).
    std::vector<std::function<void()>> kept;
  };
  // A closed attempt that stands (clean, or kept with its needs passed on)
  // carries its requests to the enclosing attempt or the request; a
  // discarded attempt's requests are dropped with it, and its repeat makes
  // them again.
  void carryRequests(const AttemptNeeds &attempt) {
    for (const FunctionDecl *body : attempt.needs)
      noteRequested(*body);
    for (const FunctionDecl *body : attempt.requested)
      noteRequested(*body);
    for (const auto &record : attempt.kept)
      keep(record);
  }
  // A record that must not get lost while its attempt stands. Unlike a cache
  // write (see write) it is also made if a body was missing. Only an attempt
  // that is repeated drops it, and the repeat makes it again.
  void keep(std::function<void()> record) {
    if (openAttempts.empty())
      record();
    else
      openAttempts.back()->kept.push_back(std::move(record));
  }
  // A write to a cache that outlives the current attempt: journaled in the
  // innermost open attempt, or performed now when none is open.
  void write(std::function<void()> cacheWrite) {
    if (openAttempts.empty())
      cacheWrite();
    else
      openAttempts.back()->writes.push_back(std::move(cacheWrite));
  }
  // A closed attempt that ended clean performs its writes now. Every need
  // raised while it was open was recorded in it (it was the innermost open
  // attempt), so its result depended on no unavailable body; an enclosing
  // attempt that is later discarded or repeated for its own needs (late
  // demand of a consulted body, say) cannot have changed that result.
  // Deferring the write to the enclosing attempt instead hides it from every
  // later evaluation in the same attempt and drops it when the enclosing
  // attempt repeats, so equal closures are lowered again.
  void commitWrites(AttemptNeeds &attempt) {
    for (auto &cacheWrite : attempt.writes)
      cacheWrite();
    attempt.writes.clear();
  }
  // Every need ever recorded in this context, monotonically. A computation
  // during which it changed depended on an unavailable body, wherever the
  // need was recorded.
  [[nodiscard]] std::uint64_t needSerial() const { return everNeeded.size(); }
  // The bodies that were needed since then, met later or not, without repeats.
  [[nodiscard]] std::vector<const FunctionDecl *>
  neededSince(std::uint64_t serial) const {
    return inResolutionOrder(
        {everNeeded.begin() + static_cast<std::ptrdiff_t>(serial),
         everNeeded.end()});
  }
  // Whether a reader asked for the body before reading its facts (a need, or
  // a request whose facts reach the reader by another route); the
  // validation check in checkBodyFactRead reads this.
  void noteRequested(const FunctionDecl &declaration) {
    if (openAttempts.empty())
      requestedBodies.insert(&declaration);
    else
      openAttempts.back()->requested.push_back(&declaration);
  }
  [[nodiscard]] bool requested(const FunctionDecl *declaration) const {
    if (requestedBodies.contains(declaration))
      return true;
    for (const AttemptNeeds *attempt : openAttempts)
      if (std::find(attempt->needs.begin(), attempt->needs.end(),
                    declaration) != attempt->needs.end() ||
          std::find(attempt->requested.begin(), attempt->requested.end(),
                    declaration) != attempt->requested.end())
        return true;
    return false;
  }
  void openAttempt(AttemptNeeds &attempt) {
    openAttempts.push_back(&attempt);
    if (attempt.resolving)
      ++resolvingAttempts;
  }
  void closeAttempt(AttemptNeeds &attempt) {
    if (!openAttempts.empty() && openAttempts.back() == &attempt)
      openAttempts.pop_back();
    if (attempt.resolving && resolvingAttempts != 0)
      --resolvingAttempts;
  }
  [[nodiscard]] bool resolvingAttemptOpen() const {
    return resolvingAttempts != 0;
  }
  // A non-owning stage passes its needs to the nearest resolver. Only
  // that resolver has the declaration index and controls the retry budget.
  // A final attempt, a held-back definition or a private worker without a
  // resolver still has to produce its ordinary result.
  [[nodiscard]] bool canReschedule(const FunctionDecl *body) const {
    if (state(body) != BodyState::Deferred)
      return false;
    for (auto it = openAttempts.rbegin(); it != openAttempts.rend(); ++it)
      if ((*it)->resolving)
        return (*it)->reschedulable && (*it)->reschedulable->contains(body);
    return false;
  }
  [[nodiscard]] std::size_t needCount() const { return recordedNeeds.size(); }
  [[nodiscard]] const std::vector<const FunctionDecl *> &needs() const {
    return recordedNeeds;
  }
  [[nodiscard]] std::vector<const FunctionDecl *>
  needsSince(std::size_t mark) const {
    return {recordedNeeds.begin() + static_cast<std::ptrdiff_t>(
                                        std::min(mark, recordedNeeds.size())),
            recordedNeeds.end()};
  }
  void dropNeedsFrom(std::size_t mark) {
    if (mark < recordedNeeds.size())
      recordedNeeds.resize(mark);
  }
  // The needs still pending here, without repeats, in resolution order.
  [[nodiscard]] std::vector<const FunctionDecl *> outstandingNeeds() const {
    std::vector<const FunctionDecl *> outstanding;
    for (const FunctionDecl *body : recordedNeeds)
      if (pending(body) || state(body) == BodyState::InProgress)
        outstanding.push_back(body);
    return inResolutionOrder(std::move(outstanding));
  }

private:
  struct Entry {
    BodyKey key;
    BodyState state = BodyState::Analysed;
    std::size_t order = 0;
  };

  const void *owner = nullptr;
  std::unordered_map<const FunctionDecl *, Entry> entries;
  std::unordered_map<BodyKey, const FunctionDecl *, BodyKeyHash> keys;
  std::vector<const FunctionDecl *> recordedNeeds;
  std::unordered_set<const ConstructorDecl *> requiredConstructors;
  std::shared_ptr<std::unordered_set<const ConstructorDecl *>>
      constructorNeeds =
          std::make_shared<std::unordered_set<const ConstructorDecl *>>();
  std::vector<const FunctionDecl *> trackedCompileTime;
  std::vector<AttemptNeeds *> openAttempts;
  std::size_t resolvingAttempts = 0;
  std::size_t unfinished = 0;
  std::vector<const FunctionDecl *> everNeeded;
  std::unordered_set<const FunctionDecl *> requestedBodies;
  std::size_t nextOrder = 0;
  std::uint64_t currentRevision = 0;
  std::uint64_t currentCompileTimeRevision = 0;
};

} // namespace lang
