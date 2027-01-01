#include "application_records.h"

#include <algorithm>
#include <ranges>

// Which bodies an edit reaches. The record of a complete build says which
// bodies each one relies on, so that a changed fact redoes exactly those.
namespace lang::driver::detail {
using Graph = ApplicationDemandGraph;

std::optional<Graph::Kind> ApplicationRecords::demandKind(unsigned kind) {
  switch (static_cast<MirBodyKind>(kind)) {
  case MirBodyKind::Function:
    return Graph::Kind::Function;
  case MirBodyKind::Constructor:
    return Graph::Kind::Constructor;
  case MirBodyKind::Destructor:
    return Graph::Kind::Destructor;
  case MirBodyKind::Lambda:
    return Graph::Kind::Lambda;
  default:
    return std::nullopt;
  }
}

std::optional<unsigned> ApplicationRecords::bodyKind(Graph::Kind kind) {
  switch (kind) {
  case Graph::Kind::Function:
    return unsigned(MirBodyKind::Function);
  case Graph::Kind::Constructor:
    return unsigned(MirBodyKind::Constructor);
  case Graph::Kind::Destructor:
    return unsigned(MirBodyKind::Destructor);
  case Graph::Kind::Lambda:
    return unsigned(MirBodyKind::Lambda);
  default:
    return std::nullopt;
  }
}

const ApplicationRecords::Unit *
ApplicationRecords::ownUnit(const std::string &path) const {
  const auto unit = std::ranges::find(units_, path, &Unit::path);
  return unit != units_.end() && !unit->text.empty() ? &*unit : nullptr;
}

std::optional<ApplicationRecords::SourceName>
ApplicationRecords::placeNow(const SourceName &recorded) const {
  if (!changedUnits_.contains(recorded.first))
    return recorded;
  const auto file = kept_.find(recorded.first);
  if (file == kept_.end())
    return std::nullopt;
  const auto now = file->second.find(recorded.second);
  return now == file->second.end()
             ? std::nullopt
             : std::optional(SourceName(recorded.first, now->second));
}

bool ApplicationRecords::asksFor(const SourceName &asker,
                                 const SourceName &body) const {
  const auto at = [&](const SourceName &place, const SourceName &now) {
    return place.first == now.first && placeNow(place) == now;
  };
  return std::ranges::any_of(asks_, [&](const auto &row) {
    return at(row.first, asker) &&
           std::ranges::any_of(
               row.second, [&](const auto &ask) { return at(ask.body, body); });
  });
}

std::optional<std::string>
ApplicationRecords::reordered(const std::vector<BodyAsk> &before,
                              const std::vector<BodyAsk> &now) {
  for (const auto &ask : before) {
    const auto place = placeNow(ask.body);
    const auto same =
        place ? std::ranges::find(now, *place, &BodyAsk::body) : now.end();
    if (same == now.end() ||
        std::ranges::find(now, BodyAsk{*place, ask.unfinished}) != now.end())
      continue;
    const auto *source = read(place->first);
    const auto *callee = source ? source->find(place->second) : nullptr;
    return "what is known of '" + (callee ? callee->name : "a function") +
           "' where it is checked changed";
  }
  return std::nullopt;
}

std::optional<bool>
ApplicationRecords::redoReordered(const FrontendResult &built) {
  bool found = false;
  const auto &now = built.semantics.bodyAsks();
  for (const auto &[asker, asks] : asks_) {
    const auto place = placeNow(asker);
    const auto row = place ? now.find(*place) : now.end();
    auto reason =
        row == now.end() ? std::nullopt : reordered(asks, row->second);
    if (!reason || !ownUnit(place->first))
      continue;
    const auto *source = read(place->first);
    const auto *function = source ? source->find(place->second) : nullptr;
    if (!function)
      continue;
    const auto cause = factChanged("order " + place->first + ":" +
                                       std::to_string(place->second),
                                   std::move(*reason));
    if (edited_.contains(*place))
      continue;
    found = true;
    if (!edit(place->first, *function, cause))
      return std::nullopt;
  }
  return found;
}

// The declaration of a body that has no other instance, if an edit of the
// application can name it.
bool ApplicationRecords::editable(const ApplicationUseGraph::Row &row) const {
  return !row.instance && ownUnit(row.place.first);
}

bool ApplicationRecords::redone(const ApplicationUseGraph::Row &row) const {
  if (stale_.contains(row.name))
    return true;
  if (!editable(row))
    return false;
  const auto now = placeNow(row.place);
  // One that is gone has nothing to redo.
  return !now || edited_.contains(*now);
}

bool ApplicationRecords::redo(UseIndex index, const Cause &cause) {
  const auto &row = uses_.rows[index];
  switch (static_cast<MirBodyKind>(row.name.first)) {
  case MirBodyKind::Lambda:
    staleLambdas_.emplace(row.name, cause);
    return row.creator ? redo(*row.creator, cause)
                       : miss("a lambda that uses an edited function cannot be "
                              "found");
  case MirBodyKind::FieldInitializers:
    if (row.name.second.empty())
      return miss("a class that uses an edited function has no name");
    return !stale_.emplace(row.name, cause).second || redoUsers(index, cause);
  case MirBodyKind::Function:
  case MirBodyKind::Constructor:
  case MirBodyKind::Destructor:
    break;
  case MirBodyKind::Module:
  case MirBodyKind::HostedStartup:
    // Every edited program checks these. See `initializesWith` for their code.
    return true;
  default:
    return miss("the program's initialization uses an edited function");
  }
  if (redone(row))
    return true;
  if (editable(row)) {
    const auto now = placeNow(row.place);
    const auto *source = now ? read(now->first) : nullptr;
    const auto *function = source ? source->find(now->second) : nullptr;
    if (!function)
      return miss("an edited function cannot be found");
    return edit(now->first, *function, cause);
  }
  return redoInstance(index, cause);
}

// Whether the code that initializes the program calls a body.
bool ApplicationRecords::initializesWith(const BodyName &body) const {
  const auto row = useRows_.find(body);
  return row != useRows_.end() &&
         std::ranges::any_of(users_[row->second], [&](const auto user) {
           return uses_.rows[user].name.first == unsigned(MirBodyKind::Module);
         });
}

const ApplicationUseGraph::Row *
ApplicationRecords::outermost(const ApplicationUseGraph::Row &row) const {
  const auto *creator = &row;
  while (creator->creator)
    creator = &uses_.rows[*creator->creator];
  return creator;
}

bool ApplicationRecords::declarable(UseIndex index) const {
  std::set<UseIndex> seen;
  const auto declare = [&](const auto &self, UseIndex at) -> bool {
    if (!seen.insert(at).second)
      return true;
    const auto &row = uses_.rows[at];
    if (!row.checked || !row.checked->call || !row.creator || row.async ||
        !demandKind(outermost(row)->name.first) ||
        staleLambdas_.contains(row.name) || undeclarable_.contains(row.name))
      return false;
    const auto body = bodies_.find(row.name);
    if (body == bodies_.end() || body->second.lifecycle.contract.empty())
      return false;
    // Its captures and the arguments around it can be other lambdas. A redone
    // body makes its own.
    auto types = row.checked->given;
    types.push_back(row.checked->call);
    return std::ranges::all_of(types, [&](const auto type) {
      return std::ranges::all_of(
          uses_.requests.closures(type), [&](const auto &lambda) {
            const auto found =
                useRows_.find({unsigned(MirBodyKind::Lambda), lambda});
            return found != useRows_.end() &&
                   (redone(*outermost(uses_.rows[found->second])) ||
                    self(self, found->second));
          });
    });
  };
  return declare(declare, index);
}

std::set<ApplicationRecords::UseIndex>
ApplicationRecords::declaredLambdas() const {
  std::set<UseIndex> result;
  const auto add = [&](const auto &self,
                       InstanceRequestTable::Index type) -> void {
    for (const auto &lambda : uses_.requests.closures(type)) {
      const auto found = useRows_.find({unsigned(MirBodyKind::Lambda), lambda});
      if (found == useRows_.end())
        continue;
      const auto &row = uses_.rows[found->second];
      if (redone(*outermost(row)) || !declarable(found->second) ||
          !result.insert(found->second).second)
        continue;
      for (const auto part : row.checked->given)
        self(self, part);
      self(self, row.checked->call);
    }
  };
  for (const auto &[name, cause] : stale_)
    if (const auto row = useRows_.find(name); row != useRows_.end())
      if (const auto request = uses_.rows[row->second].request)
        add(add, request);
  return result;
}

constexpr std::string_view notNamed =
    "a generic instance that uses an edited function cannot be asked for";

// The edited program asks for the instance itself. It declares the lambdas in
// its name from their records, or lowers their creators.
bool ApplicationRecords::redoInstance(UseIndex index, const Cause &cause) {
  const auto &row = uses_.rows[index];
  if (row.name.second.empty())
    return miss("a generic instance that uses an edited function has no name");
  if (!stale_.emplace(row.name, cause).second)
    return true;
  if (!row.request)
    return miss(notNamed);
  return redoCreators(index);
}

// The functions that make the lambdas in an instance's name, unless their
// records are enough.
bool ApplicationRecords::redoCreators(UseIndex index) {
  for (const auto &lambda :
       uses_.requests.closures(uses_.rows[index].request)) {
    const auto found = useRows_.find({unsigned(MirBodyKind::Lambda), lambda});
    if (found == useRows_.end())
      return miss(notNamed);
    if (declarable(found->second))
      continue;
    auto creator = uses_.rows[found->second].creator;
    while (creator &&
           uses_.rows[*creator].name.first == unsigned(MirBodyKind::Lambda))
      creator = uses_.rows[*creator].creator;
    // Only these can be lowered by themselves.
    if (!creator || !demandKind(uses_.rows[*creator].name.first))
      return miss(notNamed);
    if (!redo(*creator, {"leads to a generic instance that is redone", false}))
      return false;
  }
  return true;
}

bool ApplicationRecords::redoUsers(UseIndex index, const Cause &cause) {
  for (const auto user : users_[index])
    if (!redo(user, cause))
      return false;
  if (uses_.rows[index].name.first != unsigned(MirBodyKind::Destructor))
    return true;
  for (UseIndex user = 0; user < uses_.rows.size(); ++user)
    if (uses_.rows[user].destructors && !redo(user, cause))
      return false;
  return true;
}

bool ApplicationRecords::redoUsers(const BodyName &body, const Cause &cause) {
  // The program had no use of a body that the record does not name.
  const auto row = useRows_.find(body);
  return row == useRows_.end() || redoUsers(row->second, cause);
}

std::set<std::string>
ApplicationRecords::storageOf(const BodyName &body) const {
  if (body.first == unsigned(MirBodyKind::Function)) {
    if (const auto row = functions_.find(body.second); row != functions_.end())
      return row->second.storage;
  } else if (const auto row = bodies_.find(body);
             row != bodies_.end() &&
             (body.first == unsigned(MirBodyKind::Lambda) ||
              !row->second.lifecycle.facts.empty())) {
    return row->second.lifecycle.storage;
  }
  // It is not known.
  return {std::string(ApplicationStorageNames::anyStorage),
          std::string(ApplicationStorageNames::pointerStorage)};
}

std::set<ApplicationRecords::BodyName>
ApplicationRecords::pointerTargets(bool all) const {
  std::set<BodyName> result;
  for (const auto &row : uses_.rows) {
    if (row.formed.empty())
      continue;
    const auto *written = &row;
    while (written->creator)
      written = &uses_.rows[*written->creator];
    if (all || (!redone(row) && !redone(*written)))
      for (const auto target : row.formed)
        result.insert(uses_.rows[target].name);
  }
  return result;
}

std::set<ApplicationRecords::UseIndex> ApplicationRecords::leavingOut() const {
  std::set<UseIndex> result;
  std::vector<UseIndex> found;
  const auto add = [&](UseIndex at) {
    if (result.insert(at).second)
      found.push_back(at);
  };
  for (UseIndex at = 0; at < uses_.rows.size(); ++at)
    if (uses_.rows[at].leavesOut)
      add(at);
  while (!found.empty()) {
    const auto at = found.back();
    found.pop_back();
    std::ranges::for_each(users_[at], add);
  }
  return result;
}

bool ApplicationRecords::redoPointerCalls(const Cause &cause) {
  const std::string call(ApplicationStorageNames::pointerStorage);
  std::vector<UseIndex> found;
  for (UseIndex at = 0; at < uses_.rows.size(); ++at) {
    const auto &row = uses_.rows[at];
    if (row.pointers ||
        (demandKind(row.name.first) && storageOf(row.name).contains(call)))
      found.push_back(at);
  }
  // Nothing says it of the other kinds.
  std::set<UseIndex> calls(found.begin(), found.end());
  while (!found.empty()) {
    const auto at = found.back();
    found.pop_back();
    for (const auto user : users_[at])
      if (!demandKind(uses_.rows[user].name.first) && calls.insert(user).second)
        found.push_back(user);
  }
  return std::ranges::all_of(calls,
                             [&](const auto at) { return redo(at, cause); });
}

bool ApplicationRecords::redoViewUsers(
    const ApplicationInventory::Changes &changes, const Cause &cause) {
  const auto relies = [&](const std::vector<UseIndex> &views,
                          const std::set<std::string> &changed) {
    return std::ranges::any_of(views, [&](const auto view) {
      return changed.contains(uses_.views[view]);
    });
  };
  for (UseIndex at = 0; at < uses_.rows.size(); ++at)
    if (const auto &row = uses_.rows[at];
        (relies(row.holds, changes.holds) ||
         relies(row.destroys, changes.destroys)) &&
        !redo(at, cause))
      return false;
  return true;
}

// Every instance of a declaration that was edited.
bool ApplicationRecords::redoInstances(const SourceName &now,
                                       const Cause &cause) {
  auto recorded = now;
  if (changedUnits_.contains(now.first)) {
    const auto file = kept_.find(now.first);
    if (file == kept_.end())
      return true;
    const auto was = std::ranges::find(
        file->second, now.second, [](const auto &row) { return row.second; });
    if (was == file->second.end())
      return true; // It is new.
    recorded.second = was->first;
  }
  for (UseIndex at = 0; at < uses_.rows.size(); ++at)
    if (const auto &row = uses_.rows[at];
        row.instance && row.place == recorded && !redoInstance(at, cause))
      return false;
  return true;
}

} // namespace lang::driver::detail
