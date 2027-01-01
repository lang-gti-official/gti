#include "application_records.h"

#include "edit_comparison.h"
#include "gti/application_comparison.h"
#include "sha256.h"

#include <algorithm>
#include <fstream>
#include <ranges>

// An accepted edit leaves the record that a complete build of the same source
// would have left: a row for each body that it did again, and the last
// record's rows for all others, at the places where the source now has them.
namespace lang::driver::detail {

std::string ApplicationRecords::addedSymbol(const BodyName &body) {
  Sha256 hash;
  hash.update(std::to_string(body.first) + ':' + body.second);
  return "gti.edit." + hash.finishHex().substr(0, 32);
}

const MovedSource *ApplicationRecords::movedPart(const std::string &path,
                                                 std::size_t start,
                                                 std::size_t end) const {
  for (const auto *files : {&remains_, &keptText_})
    if (const auto parts = files->find(path); parts != files->end())
      for (const auto &part : parts->second)
        if (part.start <= start && end <= part.end)
          return &part;
  return nullptr;
}

std::shared_ptr<const CheckedLambda>
ApplicationRecords::adopt(const InstanceRequestTable &table,
                          const CheckedLambda &row) {
  auto result = row;
  result.result = uses_.requests.adopt(table, row.result);
  for (auto &type : result.given)
    type = uses_.requests.adopt(table, type);
  result.call = uses_.requests.adopt(table, row.call);
  return std::make_shared<const CheckedLambda>(std::move(result));
}

std::optional<ApplicationRecords::SourceName>
ApplicationRecords::movedTo(const SourceName &recorded) const {
  if (auto function = placeNow(recorded))
    return function;
  const auto *part =
      movedPart(recorded.first, recorded.second, recorded.second + 1);
  if (!part)
    return std::nullopt;
  return SourceName(recorded.first,
                    recorded.second + static_cast<std::size_t>(part->bytes));
}

CheckedBodies ApplicationRecords::checksNow(const Unit &unit) const {
  if (!changedUnits_.contains(unit.path) &&
      std::ranges::none_of(
          edited_, [&](const auto &body) { return body.first == unit.path; }))
    return unit.checks;
  CheckedBodies result;
  for (const auto &[position, checked] : unit.checks)
    if (const auto place = placeNow({unit.path, position});
        place && !edited_.contains(*place))
      result.emplace(place->second, checked);
  return result;
}

std::vector<DeclaredStatic>
ApplicationRecords::staticsNow(const Unit &unit) const {
  if (!changedUnits_.contains(unit.path))
    return unit.statics;
  std::vector<DeclaredStatic> result;
  for (auto variable : unit.statics)
    if (const auto *part = movedPart(unit.path, variable.start, variable.end)) {
      variable.start += static_cast<std::size_t>(part->bytes);
      variable.end += static_cast<std::size_t>(part->bytes);
      variable.line += static_cast<int>(part->lines);
      result.push_back(std::move(variable));
    }
  return result;
}

std::vector<BodyAsk>
ApplicationRecords::asksNow(const std::vector<BodyAsk> &asks) const {
  std::vector<BodyAsk> result;
  for (const auto &ask : asks)
    if (auto body = placeNow(ask.body))
      result.push_back({std::move(*body), ask.unfinished});
  return result;
}

BodyAsks ApplicationRecords::asksNow(const BodyAsks &asks) const {
  BodyAsks result;
  for (const auto &[asker, rows] : asks)
    if (auto place = movedTo(asker))
      result.emplace(std::move(*place), asksNow(rows));
  return result;
}

const CheckedBody *
ApplicationRecords::checkBefore(const SourceName &now) const {
  if (const auto unit = std::ranges::find(units_, now.first, &Unit::path);
      unit != units_.end())
    for (const auto &[position, checked] : unit->checks)
      if (placeNow({unit->path, position}) == now)
        return &checked;
  return nullptr;
}

void ApplicationRecords::advanceUnits(const ApplicationRecords &part,
                                      const std::set<BodyName> &done) {
  // What this build compiled, also where the source is as it was.
  auto fresh = edited_;
  for (const auto &name : done)
    if (const auto row = part.bodies_.find(name); row != part.bodies_.end())
      fresh.insert(row->second.source);
  for (std::size_t at = 0; at < units_.size(); ++at) {
    auto &unit = units_[at];
    auto now = part.units_.at(at);
    auto checks = checksNow(unit);
    checks.insert(now.checks.begin(), now.checks.end());
    if (unit.text.empty()) {
      unit.checks = std::move(checks);
      unit.statics = std::move(now.statics);
      for (const auto &[where, function] : unit.constants)
        if (auto target = placeNow(function))
          now.constants.emplace(where, std::move(*target));
      unit.constants = std::move(now.constants);
      for (const auto &[where, declaration] : unit.lineConstants)
        if (auto target = movedTo(declaration))
          now.lineConstants.emplace(where, std::move(*target));
      unit.lineConstants = std::move(now.lineConstants);
      continue;
    }
    now.checks = std::move(checks);
    // The bytes of each function that this build compiled again.
    std::vector<std::pair<std::size_t, std::size_t>> edited;
    if (const auto *source = read(unit.path))
      for (auto row = edited_.lower_bound({unit.path, 0});
           row != edited_.end() && row->first == unit.path; ++row)
        if (const auto *function = source->find(row->second))
          edited.emplace_back(function->start, function->end);
    const auto kept = keptText_.find(unit.path);
    const auto redone = [&](std::size_t position) {
      return std::ranges::any_of(edited,
                                 [&](const auto &range) {
                                   return range.first <= position &&
                                          position < range.second;
                                 }) &&
             (kept == keptText_.end() ||
              std::ranges::none_of(kept->second, [&](const auto &part) {
                const auto was =
                    position - static_cast<std::size_t>(part.bytes);
                return part.start <= was && was < part.end;
              }));
    };
    std::map<std::size_t, Body> bodies;
    for (auto row = checked_.lower_bound({unit.path, 0});
         row != checked_.end() && row->first.first == unit.path; ++row) {
      const auto recheck = unrecorded_.find(row->first);
      if (!edited_.contains(row->first))
        bodies.emplace(row->first.second,
                       Body{.name = row->first.second,
                            .checked = row->second,
                            .recheck = recheck == unrecorded_.end()
                                           ? Recheck::Compare
                                           : recheck->second,
                            .constant = constants_.contains(row->first)});
    }
    for (const auto &row : now.bodies)
      if (fresh.contains({unit.path, row.name}))
        bodies.insert_or_assign(row.name, row);
    now.bodies.clear();
    for (auto &[position, row] : bodies)
      now.bodies.push_back(std::move(row));

    std::map<std::size_t, SourceName> targets;
    for (const auto &[name, rows] : unit.functionUses)
      for (const auto &row : rows) {
        if (row.target.first.empty())
          continue;
        const auto user = movedTo({unit.path, row.position});
        const auto target = placeNow(row.target);
        if (user && target)
          targets.emplace(user->second, *target);
      }
    for (auto &[name, rows] : now.functionUses)
      for (auto &row : rows)
        if (const auto known = targets.find(row.position);
            known != targets.end() && !redone(row.position))
          row.target = known->second;

    // One that generated code works out can be in any lambda of its function.
    const auto keepsLambda = [&](const SourceName &function) {
      return std::ranges::any_of(keptLambdas_, [&](const auto &name) {
        return outermost(uses_.rows[useRows_.at(name)])->place == function;
      });
    };
    const auto keep = [&](const auto &before, auto &after, const auto &find) {
      for (const auto &[where, used] : before) {
        const SourceName was(unit.path, where);
        const auto place = movedTo(was);
        std::optional<SourceName> target = find(used);
        if (place && target && (!redone(place->second) || keepsLambda(was)))
          after.emplace(place->second, std::move(*target));
      }
    };
    keep(unit.constants, now.constants,
         [&](const auto &function) { return placeNow(function); });
    keep(unit.lineConstants, now.lineConstants,
         [&](const auto &declaration) { return movedTo(declaration); });

    std::erase_if(now.declarationReaders,
                  [&](const auto &row) { return !done.contains(row.second); });
    for (const auto &[position, reader] : unit.declarationReaders)
      if (const auto place = movedTo({unit.path, position});
          place && !done.contains(reader))
        now.declarationReaders.emplace(place->second, reader);

    std::erase_if(now.lineReaders,
                  [&](const auto &row) { return !done.contains(row.second); });
    for (const auto &[line, reader] : unit.lineReaders)
      if (!done.contains(reader)) {
        // One whose line got another number was redone.
        if (!isKeptLambda(reader) && !movedTo({unit.path, line}))
          continue;
        if (const auto place = endOfLine(
                now.text, static_cast<std::size_t>(lineAt(unit.text, line))))
          now.lineReaders.emplace(*place, reader);
      }
    unit = std::move(now);
  }
}

// Adds a row for each body that is new, and replaces those of `done`.
void ApplicationRecords::advanceUses(const ApplicationUseGraph &part,
                                     const std::set<BodyName> &done) {
  for (auto &row : uses_.rows) {
    for (auto *methods : {&row.dispatches, &row.overrides}) {
      std::set<SourceName> now;
      for (const auto &method : *methods)
        if (auto place = movedTo(method))
          now.insert(std::move(*place));
      *methods = std::move(now);
    }
    if (row.checked) {
      auto checked = *row.checked;
      auto &at = checked.written;
      bool found = true;
      const bool changed = changedUnits_.contains(at.path);
      if (changed) {
        const auto move = [&](std::size_t &position, int *line) {
          const auto *part = movedPart(at.path, position, position + 1);
          found &= part != nullptr;
          if (!part)
            return;
          position += static_cast<std::size_t>(part->bytes);
          if (line)
            *line += static_cast<int>(part->lines);
        };
        move(at.start, &at.line);
        move(--at.end, nullptr);
        ++at.end;
        for (auto &token : at.tokens)
          move(token.start, &token.line);
      }
      if (changed || !checked.asks.empty()) {
        checked.asks = asksNow(checked.asks);
        row.checked =
            found ? std::make_shared<const CheckedLambda>(std::move(checked))
                  : nullptr;
      }
    }
    if (const auto place = movedTo(row.place)) {
      row.place = *place;
      continue;
    }
    // Its code is gone, or is now that of a row in `part`.
    useRows_.erase(row.name);
    row.name.second.clear();
    row.uses.clear();
    row.formed.clear();
    row.holds.clear();
    row.destroys.clear();
    row.creator.reset();
    row.order = 0;
    row.checked.reset();
    row.pointers = row.destructors = row.async = row.leavesOut = false;
    row.dispatches.clear();
    row.overrides.clear();
    row.unwritten.clear();
  }
  std::vector<UseIndex> indices;
  std::vector<bool> written;
  for (const auto &row : part.rows) {
    const auto known =
        row.name.second.empty() ? useRows_.end() : useRows_.find(row.name);
    if (known != useRows_.end()) {
      indices.push_back(known->second);
      written.push_back(done.contains(row.name));
      continue;
    }
    const auto index = static_cast<UseIndex>(uses_.rows.size());
    uses_.rows.emplace_back().name = row.name;
    if (!row.name.second.empty())
      useRows_.emplace(row.name, index);
    indices.push_back(index);
    written.push_back(true);
  }
  std::map<std::string, UseIndex> known;
  for (const auto &view : uses_.views)
    known.emplace(view, static_cast<UseIndex>(known.size()));
  std::vector<UseIndex> views;
  for (const auto &view : part.views) {
    const auto [found, added] =
        known.try_emplace(view, static_cast<UseIndex>(uses_.views.size()));
    if (added)
      uses_.views.push_back(view);
    views.push_back(found->second);
  }
  for (std::size_t i = 0; i < part.rows.size(); ++i) {
    if (!written[i]) {
      // The function around a lambda says which of its lambdas it is.
      const auto &now = part.rows[i];
      if (!keptLambdas_.contains(now.name))
        continue;
      auto &row = uses_.rows[indices[i]];
      row.order = now.order;
      row.number = now.number;
      if (now.checked)
        row.checked = adopt(part.requests, *now.checked);
      if (now.creator)
        row.creator = indices.at(*now.creator);
      continue;
    }
    auto row = part.rows[i];
    if (row.checked)
      row.checked = adopt(part.requests, *row.checked);
    for (auto *used : {&row.holds, &row.destroys}) {
      for (auto &view : *used)
        view = views.at(view);
      std::ranges::sort(*used);
    }
    if (row.creator)
      row.creator = indices.at(*row.creator);
    for (auto *bodies : {&row.uses, &row.formed}) {
      for (auto &used : *bodies)
        used = indices.at(used);
      std::ranges::sort(*bodies);
    }
    row.request = uses_.requests.adopt(part.requests, row.request);
    uses_.rows[indices[i]] = std::move(row);
  }
  // The edited program has only some of the implementations of a view.
  for (const auto &[view, cleanup] : part.cleanups) {
    auto &row = uses_.cleanups[views.at(view)];
    row.isPrivate = cleanup.isPrivate;
    for (const auto destructor : cleanup.destructors)
      row.destructors.insert(indices.at(destructor));
    for (const auto nested : cleanup.views)
      row.views.insert(views.at(nested));
  }
  // So it does not know what destroying one runs. The record does.
  for (std::size_t i = 0; i < part.rows.size(); ++i) {
    auto &row = uses_.rows[indices[i]];
    if (!written[i] || !row.destructors)
      continue;
    std::set<UseIndex> runs(row.uses.begin(), row.uses.end());
    std::set<UseIndex> seen(row.destroys.begin(), row.destroys.end());
    std::vector<UseIndex> pending(seen.begin(), seen.end());
    bool all = !pending.empty();
    while (all && !pending.empty()) {
      const auto found = uses_.cleanups.find(pending.back());
      pending.pop_back();
      all = found != uses_.cleanups.end();
      if (!all || found->second.isPrivate)
        continue;
      runs.insert(found->second.destructors.begin(),
                  found->second.destructors.end());
      for (const auto nested : found->second.views)
        if (seen.insert(nested).second)
          pending.push_back(nested);
    }
    if (!all)
      continue;
    row.destructors = false;
    runs.erase(indices[i]);
    row.uses.assign(runs.begin(), runs.end());
  }
  uses_.linkOverrides();
}

// Drops the rows of bodies that the program no longer has. If a later edit
// needs one again, it is new.
void ApplicationRecords::dropUnreached() {
  if (!demandGraph_)
    return;
  std::set<BodyName> reached;
  constexpr auto ofClass = unsigned(MirBodyKind::FieldInitializers);
  for (const auto &node : demandGraph_->nodes)
    if (const auto kind = bodyKind(node.kind))
      reached.emplace(*kind, node.identity);
    else if (node.kind == ApplicationDemandGraph::Kind::Class)
      reached.emplace(ofClass, node.identity);
  const auto gone = [&](const BodyName &name) {
    if (name.first == unsigned(MirBodyKind::StaticFieldInitializers))
      return !name.second.empty() && !reached.contains({ofClass, name.second});
    return !name.second.empty() &&
           (demandKind(name.first) || name.first == ofClass) &&
           !reached.contains(name);
  };
  std::erase_if(bodies_, [&](const auto &row) {
    if (!gone(row.first))
      return false;
    if (row.first.first == unsigned(MirBodyKind::Function))
      functions_.erase(row.first.second);
    overlays_.erase(row.second.symbol);
    return true;
  });
  for (auto &unit : units_)
    for (auto *readers : {&unit.lineReaders, &unit.declarationReaders})
      std::erase_if(*readers,
                    [&](const auto &row) { return gone(row.second); });
  // What an edit calls again comes from the package.
  std::erase_if(packageSources_.functions, [&](const SourceName &function) {
    return std::ranges::none_of(bodies_, [&](const auto &row) {
      return row.second.source == function;
    });
  });
  const auto none = std::numeric_limits<UseIndex>::max();
  std::vector<UseIndex> index(uses_.rows.size(), none);
  std::vector<ApplicationUseGraph::Row> kept;
  for (std::size_t at = 0; at < uses_.rows.size(); ++at)
    if (!gone(uses_.rows[at].name)) {
      index[at] = static_cast<UseIndex>(kept.size());
      kept.push_back(std::move(uses_.rows[at]));
    }
  useRows_.clear();
  for (UseIndex at = 0; at < kept.size(); ++at) {
    auto &row = kept[at];
    if (row.creator)
      row.creator = index[*row.creator];
    for (auto *bodies : {&row.uses, &row.formed}) {
      for (auto &used : *bodies)
        used = index[used];
      std::erase(*bodies, none);
    }
    if (row.creator == none)
      row.creator.reset();
    if (!row.name.second.empty())
      useRows_.emplace(row.name, at);
  }
  for (auto &[view, cleanup] : uses_.cleanups) {
    std::set<UseIndex> left;
    for (const auto destructor : cleanup.destructors)
      if (index[destructor] != none)
        left.insert(index[destructor]);
    cleanup.destructors = std::move(left);
  }
  uses_.rows = std::move(kept);
}

void ApplicationRecords::advanceDemands(
    const std::optional<ApplicationDemandGraph> &part) {
  if (!demandGraph_)
    return;
  const auto place = [&](const SourceSpan &span) -> std::optional<SourceSpan> {
    if (!changedUnits_.contains(span.source))
      return span;
    const auto parts = remains_.find(span.source);
    if (parts == remains_.end())
      return std::nullopt;
    const auto at = [&](std::size_t position) -> const MovedSource * {
      const auto found =
          std::ranges::find_if(parts->second, [&](const MovedSource &row) {
            return row.start <= position && position < row.end;
          });
      return found == parts->second.end() ? nullptr : &*found;
    };
    const auto *first = at(span.start);
    const auto *last = span.end == 0 ? nullptr : at(span.end - 1);
    if (!first)
      return std::nullopt;
    const auto start = span.start + static_cast<std::size_t>(first->bytes);
    std::optional<std::size_t> end;
    if (last) {
      end = span.end + static_cast<std::size_t>(last->bytes);
    } else if (const auto file = kept_.find(span.source); file != kept_.end()) {
      // A function that is a statement of its own ends where its new body does.
      const auto name = file->second.lower_bound(span.start);
      const auto *source = read(span.source);
      if (name != file->second.end() && name->first < span.end && source)
        if (const auto *function = source->find(name->second))
          end = function->end;
    }
    if (!end)
      return std::nullopt;
    return SourceSpan{span.source, start, *end,
                      span.line + static_cast<int>(first->lines)};
  };
  if (!updateApplicationDemands(*demandGraph_, part ? &*part : nullptr, place))
    demandGraph_.reset();
}

bool ApplicationRecords::advance(
    const FrontendResult &built, const LlvmReplacement &replacement,
    const std::vector<LlvmStorage> &storage,
    const std::vector<Diagnostic> &warnings,
    const std::vector<std::string> &testCases,
    const std::optional<std::string> &writtenEntry) {
  const auto ids = persistentInstanceIdentities(built.semantics, built.hir);
  const auto identity = [&](MirBodyKind kind, std::size_t owner) {
    const auto *names = kind == MirBodyKind::Function      ? &ids.functions
                        : kind == MirBodyKind::Constructor ? &ids.constructors
                        : kind == MirBodyKind::Destructor  ? &ids.destructors
                        : kind == MirBodyKind::Lambda      ? &ids.lambdas
                                                           : &ids.classes;
    return BodyName(unsigned(kind), owner && owner <= names->size()
                                        ? (*names)[owner - 1]
                                        : std::string());
  };
  // The native code of this edit, by the body that it is for.
  LlvmBaseDefinitions definitions{.storage = storage};
  std::set<BodyName> done;
  const std::set<std::string> compiled(newSymbols_.begin(), newSymbols_.end());
  for (const auto &[body, symbol] : base_.bodies)
    if (compiled.contains(symbol))
      definitions.bodies.emplace(body, symbol);
  for (const auto &[body, symbol] : replacement.names)
    if (compiled.contains(symbol))
      definitions.bodies.emplace(body, symbol);
  for (const auto &body : replacement.bodies)
    done.insert(identity(body.first, body.second));
  for (const auto &[body, symbol] : definitions.bodies)
    done.insert(identity(body.first, body.second));
  ApplicationRecords part(file_, producer_, testSuite_, currentMacroInputs_);
  if (!part.capture(built, definitions, testCases, writtenEntry))
    return false;

  advanceUnits(part, done);
  opaqueCallees_.merge(part.opaqueCallees_);
  // Nearly all are in `part`, as an edited build asks for the same again.
  auto asked = asksNow(asks_);
  asks_ = part.asks_;
  asks_.merge(asked);
  std::map<BodyName, Defined> bodies;
  for (auto &[name, row] : bodies_) {
    if (done.contains(name))
      continue;
    if (!row.source.first.empty()) {
      const auto place = movedTo(row.source);
      if (!place) {
        // Nothing can use what is gone. Its code may use what goes with it.
        if (name.first == unsigned(MirBodyKind::Function))
          functions_.erase(name.second);
        overlays_.erase(row.symbol);
        continue;
      }
      row.source = *place;
    }
    const auto move = [&](CodeSources &code) {
      CodeSources now;
      for (const auto &source : code)
        if (auto place = movedTo(source))
          now.insert(std::move(*place));
      code = std::move(now);
    };
    move(row.lifecycle.code);
    if (name.first == unsigned(MirBodyKind::Function))
      if (const auto found = functions_.find(name.second);
          found != functions_.end())
        move(found->second.code);
    bodies.emplace(name, std::move(row));
  }
  for (auto &[name, row] : part.bodies_) {
    if (!done.contains(name) && bodies.contains(name))
      continue;
    if (name.first == unsigned(MirBodyKind::Function)) {
      functions_.erase(name.second);
      if (auto known = part.functions_.extract(name.second))
        functions_.insert(std::move(known));
    }
    bodies.insert_or_assign(name, std::move(row));
  }
  bodies_ = std::move(bodies);

  for (const auto &row : built.mir.classInstances())
    if (const auto &name = ids.classes[row.id - 1];
        row.polymorphic && !name.empty())
      polymorphic_.emplace(name, replacement.allocated &&
                                     replacement.allocated->contains(row.id));
  startsThreads_ = part.startsThreads_;
  if (replacement.data)
    base_.state.insert(replacement.data->begin(), replacement.data->end());
  if (inventory_ && newInventory_)
    inventory_->add(*newInventory_);
  // Without one of its own, the edited program's checks used this one.
  if (diagnosticInventory_ && (built.diagnosticInventory || newInventory_))
    diagnosticInventory_->add(built.diagnosticInventory
                                  ? *built.diagnosticInventory
                                  : *newInventory_);
  advanceDemands(built.applicationDemands);
  firstInventory_.reset();
  firstDiagnosticInventory_.reset();
  advanceUses(part.uses_, done);
  const auto move = [&](FailureTable &table) {
    for (auto &site : table.sites)
      site = movedFailureSite(std::move(site), replacement.moved);
  };
  move(failures_);
  failuresMoved_ |= !replacement.moved.empty();
  for (auto &[symbol, table] : layers_)
    move(table);
  layers_.emplace(replacement.layer, std::move(part.failures_));
  ++nextLayer_;
  for (std::size_t i = 0; i < newSymbols_.size(); ++i)
    overlays_.insert_or_assign(
        newSymbols_[i],
        Overlay{.layer = replacement.layer, .object = newObjects_.at(i)});
  dropUnreached();
  std::set<std::string_view> live;
  for (const auto &[symbol, overlay] : overlays_)
    live.insert(overlay.layer);
  std::erase_if(layers_,
                [&](const auto &row) { return !live.contains(row.first); });
  warnings_ = warnings;
  return true;
}

namespace {
std::string placeText(const std::pair<std::string, std::size_t> &name) {
  return name.first + ":" + std::to_string(name.second);
}
} // namespace

std::map<std::string, std::string> ApplicationRecords::rows() const {
  std::map<std::string, std::string> result;
  const auto place = placeText;
  const auto asked = [&](const std::vector<BodyAsk> &asks) {
    std::string text;
    for (const auto &ask : asks)
      text += " " + place(ask.body) + (ask.unfinished ? "!" : "");
    return text;
  };
  const auto body = [](const BodyName &name) {
    return std::to_string(name.first) + ":" + name.second;
  };
  const auto code = [&](const CodeSources &sources) {
    std::string text;
    for (const auto &source : sources)
      text += " " + place(source);
    return text;
  };
  const auto views = [&](const std::vector<UseIndex> &used) {
    std::set<std::string> names;
    for (const auto view : used)
      names.insert(uses_.views[view]);
    std::string text;
    for (const auto &name : names)
      text += " " + name;
    return text;
  };
  const auto storage = [](const std::set<std::string> &uses) {
    std::string text;
    for (const auto &row : uses)
      text += " " + row;
    return text;
  };
  const auto publishedText = [](const CheckedBody &checked) {
    std::string text;
    for (const auto &[parameter, field] : checked.publishedText)
      text += " " + std::to_string(parameter) + ":" + field;
    return text;
  };
  const auto callables = [](const CheckedBody &checked) {
    std::string text;
    for (const auto &entry : checked.callables)
      text += "\n  " + entry;
    return text;
  };
  for (const auto &unit : units_) {
    result["unit " + unit.path] =
        std::to_string(unit.digest) + unit.embedded + unit.logicalName;
    for (const auto &[position, checked] : unit.checks)
      result["check " + place({unit.path, position})] =
          std::string(checked.complete ? "" : "incomplete ") +
          std::to_string(checked.requiresCThreadRuntime) +
          (checked.proceduralOnly ? " syntax " : " ") +
          (checked.movedParameter ? std::to_string(*checked.movedParameter)
                                  : "") +
          publishedText(checked) + callables(checked);
    for (const auto &variable : unit.statics)
      result["static " + place({unit.path, variable.start})] =
          variable.qualifiedName + " " + variable.name + "-" +
          std::to_string(variable.end) + "@" + std::to_string(variable.line) +
          (variable.threadLocal ? " thread" : "") +
          (variable.text ? " text" : "") + storage(variable.initializer);
    for (const auto &[at, function] : unit.constants)
      result["constant " + place({unit.path, at}) + " runs " + place(function)];
    for (const auto &[at, declaration] : unit.lineConstants)
      result["constant " + place({unit.path, at}) + " reads the line of " +
             place(declaration)];
    if (unit.text.empty())
      continue;
    for (const auto &row : unit.bodies)
      result["checked " + place({unit.path, row.name})] =
          std::to_string(row.checked.requiresCThreadRuntime) + " " +
          row.checked.borrowContract;
    for (const auto &[line, reader] : unit.lineReaders)
      result["line " + place({unit.path, line}) + " " + body(reader)];
    for (const auto &[position, reader] : unit.declarationReaders)
      result["line of " + place({unit.path, position}) + " " + body(reader)];
    for (const auto &[name, uses] : unit.functionUses)
      for (const auto &row : uses)
        if (!row.target.first.empty())
          result["mention " + place({unit.path, row.position}) + " " + name] =
              place(row.target);
  }
  for (const auto &[name, row] : bodies_) {
    result["body " + body(name)] =
        std::to_string(row.raises) + " " + place(row.source) + "\n" +
        row.lifecycle.facts + "\n" + row.lifecycle.contract + "\n" +
        row.lifecycle.refusal + "\n" + row.lifecycle.retention + "\n" +
        storage(row.lifecycle.storage) + "\n" + code(row.lifecycle.code) +
        "\n" + encodeRegionRelations(row.lifecycle.relations);
  }
  for (const auto &[name, row] : functions_) {
    auto &text = result["function " + name];
    text = std::to_string(row.mayRaiseDefinedFailure) + "\n" + row.facts +
           "\n" + row.contract + "\n" + row.refusal + "\n" + row.retention +
           "\n" + storage(row.storage) + "\n" + code(row.code) + "\n" +
           encodeRegionRelations(row.relations);
    for (const auto parameter : row.once)
      text += " " + std::to_string(parameter);
  }
  for (const auto &row : uses_.rows) {
    if (row.name.second.empty())
      continue;
    // A body that may run any destructor is done again for each.
    for (const auto used : row.uses)
      if (const auto &name = uses_.rows[used].name;
          !row.destructors || name.first != unsigned(MirBodyKind::Destructor))
        result["use " + body(row.name) + " of " + body(name)];
    for (const auto target : row.formed)
      result["pointer to " + body(uses_.rows[target].name) + " in " +
             body(row.name)];
    if (row.destructors)
      result["any destructor " + body(row.name)];
    for (const auto &name : row.unwritten)
      result["opaque " + name + " in " + body(row.name)];
    auto &text = result["uses " + body(row.name)];
    text = place(row.place) + (row.instance ? " instance" : "") +
           (row.pointers ? " pointers" : "") + (row.async ? " async" : "") +
           (row.leavesOut ? " leaves out" : "") +
           (row.creator ? " in " + body(uses_.rows[*row.creator].name) + " " +
                              std::to_string(row.order) + ":" +
                              std::to_string(row.number) + ":" +
                              std::to_string(row.code)
                        : "") +
           "\n  dispatches" + code(row.dispatches) + "\n  overrides" +
           code(row.overrides) + "\n  holds" + views(row.holds) +
           "\n  destroys" + views(row.destroys) + "\n  request " +
           uses_.requests.describe(row.request);
    if (!row.checked)
      continue;
    const auto &checked = *row.checked;
    const auto &written = checked.written;
    auto &lambda = result["lambda " + body(row.name)];
    lambda = written.digest + " " + place({written.path, written.start}) + "-" +
             std::to_string(written.end) + "@" + std::to_string(written.line) +
             (written.nested ? " nested" : "") +
             (checked.capturedText ? " text" : "") +
             (checked.rawAccessFree ? " free" : "") +
             (checked.requiresCThreadRuntime ? " threads" : "") +
             (checked.placed ? " placed" : "") + " " +
             std::to_string(unsigned(checked.capability)) + " " +
             std::to_string(unsigned(checked.returnBorrowOrigin)) + ":" +
             std::to_string(checked.returnBorrowParameter) + ":" +
             std::to_string(unsigned(checked.returnBorrowAccess)) +
             "\n  returns " + uses_.requests.describe(checked.result) +
             "\n  names";
    for (const auto &name : written.names)
      lambda += " " + name;
    lambda += "\n  asks" + asked(checked.asks) + "\n  tokens";
    for (const auto &token : written.tokens)
      lambda += " " + std::to_string(token.start) + "+" +
                std::to_string(token.size) + "@" + std::to_string(token.line);
    for (std::size_t at = 0; at < checked.given.size(); ++at)
      lambda +=
          "\n  given " + uses_.requests.describe(checked.given[at]) +
          (at < written.ownerless.size() && written.ownerless[at] ? " ownerless"
                                                                  : "");
  }
  for (const auto &[view, cleanup] : uses_.cleanups) {
    if (cleanup.isPrivate)
      continue;
    const auto about = "cleanup of " + uses_.views[view];
    for (const auto destructor : cleanup.destructors)
      result[about + " runs " + body(uses_.rows[destructor].name)];
    for (const auto nested : cleanup.views)
      result[about + " destroys " + uses_.views[nested]];
  }
  if (demandGraph_) {
    const auto &graph = *demandGraph_;
    const auto vertex = [&](ApplicationDemandGraph::Index at) {
      if (at < graph.roots.size()) {
        const auto &root = graph.roots[at];
        return "root " + std::to_string(unsigned(root.kind)) +
               (root.source ? place({root.source->source, root.source->start}) +
                                  "-" + std::to_string(root.source->end) + "@" +
                                  std::to_string(root.source->line)
                            : "");
      }
      const auto &node = graph.nodes[at - graph.roots.size()];
      return std::to_string(unsigned(node.kind)) + ":" + node.identity;
    };
    for (std::size_t at = 0; at < graph.nodes.size(); ++at) {
      const auto &node = graph.nodes[at];
      result["demanded " + vertex(static_cast<ApplicationDemandGraph::Index>(
                               graph.roots.size() + at))] =
          std::to_string(node.unresolvedOwner) + " " +
          std::to_string(node.fixedBody) + " " + node.shape;
    }
    for (const auto &edge : graph.edges)
      result["demand " + vertex(edge.from) + " -> " + vertex(edge.to) + " " +
             std::to_string(unsigned(edge.phase))];
  }
  for (const auto &[asker, rows] : asks_)
    if (!rows.empty() && ownUnit(asker.first))
      result["asks " + place(asker)] = asked(rows);
  for (const auto &name : opaqueCallees_)
    result["opaque " + name];
  for (const auto &[name, owned] : polymorphic_)
    result["polymorphic " + name];
  result["starts threads"] = std::to_string(startsThreads_);
  return result;
}

namespace {
// The bodies that an edit compiled.
std::set<ApplicationUseGraph::BodyName>
compiledBodies(const FrontendResult &edited,
               const LlvmReplacement &replacement) {
  const auto ids = persistentInstanceIdentities(edited.semantics, edited.hir);
  std::set<ApplicationUseGraph::BodyName> result;
  for (const auto &[kind, owner] : replacement.bodies) {
    const auto *names = kind == MirBodyKind::Function      ? &ids.functions
                        : kind == MirBodyKind::Constructor ? &ids.constructors
                        : kind == MirBodyKind::Destructor  ? &ids.destructors
                        : kind == MirBodyKind::Lambda      ? &ids.lambdas
                                                           : nullptr;
    if (names && owner && owner <= names->size())
      result.emplace(unsigned(kind), (*names)[owner - 1]);
  }
  return result;
}
} // namespace

void ApplicationRecords::compare(
    const FrontendResult &whole, const FrontendResult &edited,
    const LlvmReplacement &replacement,
    const std::vector<std::string> &testCases,
    const std::optional<std::string> &writtenEntry) const {
  ApplicationRecords record(file_, producer_, testSuite_, currentMacroInputs_);
  if (!record.capture(whole, {}, testCases, writtenEntry))
    return;
  const auto mine = rows();
  std::size_t differences = 0;
  // An edit keeps what it assumed of an implementation that is gone, so what
  // dispatch can do in a body that it kept is more than a whole build finds.
  // These are the bodies that use such an interface, and all that use them.
  AssumedViews assumed;
  const auto assumes = [&](const std::optional<ApplicationInventory> &kept,
                           const std::optional<ApplicationInventory> &now) {
    if (!kept || !now)
      return;
    auto views = assumedViews(*kept, *now);
    assumed.gone.merge(views.gone);
    assumed.behind.merge(views.behind);
  };
  assumes(inventory_, record.inventory_);
  assumes(diagnosticInventory_, record.diagnosticInventory_);
  std::vector<std::vector<UseIndex>> users(uses_.rows.size());
  for (UseIndex at = 0; at < uses_.rows.size(); ++at)
    for (const auto used : uses_.rows[at].uses)
      users[used].push_back(at);
  const auto assumingOf = [&](const std::set<std::string> &views) {
    std::set<UseIndex> reached;
    std::vector<UseIndex> found;
    const auto reach = [&](UseIndex at) {
      if (reached.insert(at).second)
        found.push_back(at);
    };
    for (UseIndex at = 0; at < uses_.rows.size(); ++at) {
      const auto &row = uses_.rows[at];
      for (const auto *used : {&row.holds, &row.destroys})
        if (std::ranges::any_of(*used, [&](const auto view) {
              return views.contains(uses_.views[view]);
            }))
          reach(at);
    }
    while (!found.empty()) {
      const auto at = found.back();
      found.pop_back();
      std::ranges::for_each(users[at], reach);
    }
    std::set<std::string> result;
    for (const auto at : reached) {
      const auto &name = uses_.rows[at].name;
      result.insert("body " + std::to_string(name.first) + ":" + name.second);
      if (name.first == unsigned(MirBodyKind::Function))
        result.insert("function " + name.second);
    }
    return result;
  };
  const auto assuming = assumingOf(assumed.gone);
  const auto assumingBehind = assumingOf(assumed.behind);
  // The edit knows the facts and the check of each body that it compiled.
  std::set<std::string> known;
  for (const auto &body : compiledBodies(edited, replacement)) {
    if (body.first == unsigned(MirBodyKind::Function))
      known.insert("function " + body.second);
    if (const auto row = useRows_.find(body); row != useRows_.end())
      known.insert("check " + placeText(uses_.rows[row->second].place));
  }
  std::map<std::string_view, std::size_t> allowed;
  const auto differs = [&](const std::string &about, const std::string *now,
                           const std::string *whole) {
    if (++differences <= 40)
      std::fprintf(stderr, "gti edit compare: record %s\n  is %s\n  not %s\n",
                   about.c_str(), now ? now->c_str() : "missing",
                   whole ? whole->c_str() : "missing");
  };
  // Why a whole build may have this row where the edit's differs or is missing.
  const auto wholeOnly = [&](const std::string &about,
                             const std::string *now) -> std::string_view {
    if (!now && known.contains(about))
      return {};
    if (!now && about.starts_with("function "))
      return "facts that the edit does not know, so that callers are redone";
    if (!now && about.starts_with("check "))
      return "checks that only one of the builds needed";
    if (now && assuming.contains(about))
      return "bodies that assume an implementation that is gone";
    if (now && assumingBehind.contains(about))
      return "bodies that assume one that is gone behind another view";
    // The row says what the code that starts the program does.
    if (about == "starts threads" && startsThreads_)
      return "a start of the program that still allows threads";
    if (demandGraphTooLarge_ && about.starts_with("demand"))
      return "demands, which are too many to record";
    // An edit that is the first to use a dependency's function does not know
    // what that demands, and need not.
    if (!now && about.starts_with("demand ")) {
      const auto from =
          mine.find("demanded " + about.substr(7, about.find(" -> ") - 7));
      if (from != mine.end() && from->second.starts_with("1 1 "))
        return "demands of a dependency's function";
    }
    if (about.starts_with("use ") &&
        mine.contains("any destructor " +
                      about.substr(4, about.find(" of ") - 4)) &&
        about.find(" of " + std::to_string(unsigned(MirBodyKind::Destructor)) +
                   ":") != std::string::npos)
      return "destructors of a body that may run any";
    return {};
  };
  // Why the edit's record may have a row that a whole build's does not.
  const auto editOnly = [&](const std::string &about) -> std::string_view {
    // It is resolved where the call is lowered.
    if (about.starts_with("mention "))
      return "calls in code that the program no longer reaches";
    // Each is generated again where a test run selects it.
    const auto space = about.find(' ');
    const auto name = about.substr(space + 1);
    const auto function = std::to_string(unsigned(MirBodyKind::Function)) + ":";
    if (about.starts_with("function ") || about.starts_with("body " + function))
      if (const auto found = bodies_.find({unsigned(MirBodyKind::Function),
                                           name.starts_with(function)
                                               ? name.substr(function.size())
                                               : name});
          found != bodies_.end() && found->second.testSelector)
        return "generated tests that this run does not select";
    // An earlier build compiled it, and an edit that calls it again uses that
    // code, so the record has to know the lines that the code has.
    if (about.starts_with("line ")) {
      const auto reader = about.substr(about.rfind(' ') + 1);
      const auto colon = reader.find(':');
      if (record.leftUncompiled(
              {static_cast<unsigned>(std::stoul(reader.substr(0, colon))),
               reader.substr(colon + 1)}))
        return "lines in code that a whole build does not compile";
    }
    if (about.starts_with("polymorphic "))
      return "classes that are gone, whose compiled code is still there";
    if (about.starts_with("check "))
      return "checks that only one of the builds needed";
    return {};
  };
  const auto theirs = record.rows();
  for (const auto &[about, text] : theirs) {
    const auto found = mine.find(about);
    const auto *now = found == mine.end() ? nullptr : &found->second;
    if (now && *now == text)
      continue;
    if (const auto why = wholeOnly(about, now); !why.empty())
      ++allowed[why];
    else
      differs(about, now, &text);
  }
  for (const auto &[about, text] : mine)
    if (!theirs.contains(about)) {
      if (const auto why = editOnly(about); !why.empty())
        ++allowed[why];
      else
        differs(about, &text, nullptr);
    }
  for (const auto &[why, count] : allowed)
    std::fprintf(stderr, "gti edit compare: %zu rows may differ: %s\n", count,
                 std::string(why).c_str());
  if (differences == 0)
    return;
  std::fprintf(stderr,
               "gti edit compare: the next edit's record differs from a whole "
               "build in %zu rows\n",
               differences);
  std::abort();
}

namespace {
std::filesystem::path codeOf(std::filesystem::path record) {
  record += ".code";
  return record;
}

// With GTI_EDIT_COMPARE_DUMP, also leaves the text in that directory.
std::string codeDigest(const std::string &text) {
  Sha256 hash;
  hash.update(text);
  const auto digest = hash.finishHex();
  if (const char *dump = std::getenv("GTI_EDIT_COMPARE_DUMP"))
    std::ofstream(std::filesystem::path(dump) / (digest + ".mir")) << text;
  return digest;
}
} // namespace

void ApplicationRecords::dropCode() const {
  std::error_code error;
  std::filesystem::remove(codeOf(file_), error);
}

void ApplicationRecords::writeCode(const FrontendResult &whole) const {
  std::ofstream out(codeOf(file_), std::ios::binary | std::ios::trunc);
  for (const auto &[body, text] : bodyTexts(whole)) {
    const auto digest = codeDigest(text);
    out << body.first << ' ' << digest << ' ' << body.second << '\n';
  }
}

void ApplicationRecords::compareCode(const FrontendResult &whole,
                                     const FrontendResult &edited,
                                     const LlvmReplacement &replacement) const {
  std::map<BodyName, std::string> before;
  if (std::ifstream in(codeOf(file_), std::ios::binary); in) {
    std::string digest, identity;
    for (unsigned kind = 0;
         in >> kind >> digest && in.get() == ' ' && std::getline(in, identity);)
      before.emplace(BodyName(kind, identity), digest);
  }
  if (before.empty())
    std::fprintf(stderr, "gti edit compare: the last build left no code to "
                         "compare with\n");
  const auto compiled = compiledBodies(edited, replacement);
  std::size_t same = 0, differences = 0, redone = 0, added = 0;
  const auto texts = bodyTexts(whole);
  for (const auto &[body, text] : texts) {
    const auto was = before.find(body);
    if (compiled.contains(body)) {
      ++redone;
      continue;
    }
    if (was == before.end()) {
      ++added;
      continue;
    }
    const auto digest = codeDigest(text);
    if (digest == was->second) {
      ++same;
    } else if (++differences <= 40) {
      const auto row = useRows_.find(body);
      const auto place = row == useRows_.end() ? SourceName("?", 0)
                                               : uses_.rows[row->second].place;
      std::fprintf(stderr,
                   "gti edit compare: %s at %s:%zu was not compiled again, but "
                   "its code changed from %s to %s\n",
                   body.second.c_str(), place.first.c_str(), place.second,
                   was->second.c_str(), digest.c_str());
    }
  }
  if (differences != 0)
    std::abort();
  if (before.empty())
    return;
  const auto all = enumerateMirBodyAddresses(whole.mir);
  const std::size_t others = std::ranges::count_if(all, [](const auto &body) {
    return body.kind != MirBodyKind::Function &&
           body.kind != MirBodyKind::Constructor &&
           body.kind != MirBodyKind::Destructor &&
           body.kind != MirBodyKind::Lambda;
  });
  std::fprintf(stderr,
               "gti edit compare: the code of %zu kept bodies is that of the "
               "last build\n"
               "gti edit compare: not compared: %zu bodies that the edit "
               "compiled, %zu that the last build did not have, %zu without a "
               "name of their own, %zu initializers and startup bodies\n",
               same, redone, added, all.size() - others - texts.size(), others);
}

} // namespace lang::driver::detail
