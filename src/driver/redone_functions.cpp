#include "redone_functions.h"

#include "application_records.h"
#include "gti/application_functions.h"
#include "gti/ast.h"
#include "gti/instance_identities.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>

namespace lang::driver::detail {

std::size_t RedoneFunctions::unaccepted() const {
  return static_cast<std::size_t>(
      std::ranges::count(rows, false, &RedoneFunction::accepted));
}

std::string RedoneFunctions::summary() const {
  std::map<std::string, std::size_t> reasons;
  for (const auto &row : rows)
    if (!row.accepted)
      ++reasons[row.reason];
  std::vector<std::pair<std::string, std::size_t>> ordered(reasons.begin(),
                                                           reasons.end());
  std::ranges::stable_sort(ordered, [](const auto &a, const auto &b) {
    return a.second > b.second;
  });
  std::string text = "redid " + std::to_string(rows.size()) + " and reused " +
                     std::to_string(reused) + " functions" +
                     (rounds > 1 ? " in " + std::to_string(rounds) + " rounds"
                                 : std::string()) +
                     "; " + std::to_string(unaccepted()) + " redone needlessly";
  constexpr std::size_t shown = 8;
  for (std::size_t i = 0; i < std::min(shown, ordered.size()); ++i)
    text += (i == 0 ? ": " : ", ") + std::to_string(ordered[i].second) + " (" +
            ordered[i].first + ")";
  if (ordered.size() > shown)
    text += ", and " + std::to_string(ordered.size() - shown) + " more reasons";
  if (!evaluated.empty())
    text += "; checked " + std::to_string(evaluated.size()) +
            " more to run at compile time";
  return text;
}

std::string RedoneFunctions::table() const {
  std::string text = "accepted\tkind\treason\tname\tplace\n";
  const auto write = [&](std::string_view accepted, const auto &row) {
    text += std::string(accepted) + '\t' + row.kind + '\t' + row.reason + '\t' +
            row.name + '\t' + row.place + '\n';
  };
  for (const auto &row : rows)
    write(row.accepted ? "yes" : "no", row);
  for (const auto &row : evaluated)
    write("compile time", row);
  return text;
}

namespace {
void writeTable(const RedoneFunctions &found) {
  if (const char *path = std::getenv("GTI_REDONE_FUNCTIONS"); path && *path)
    std::ofstream(path, std::ios::binary) << found.table();
}

// Each written body that `built` checked, and whether compile-time evaluation
// can be what needed it.
template <typename Visit>
void eachCheckedBody(const StmtList &items, const SemanticModel &model,
                     Visit visit) {
  const auto written = [](const Token &name) {
    return !name.generated && name.expansion == 0;
  };
  for (const auto &item : items) {
    if (const auto *space = stmtAs<NamespaceDecl>(item.get())) {
      eachCheckedBody(space->declarations(), model, visit);
    } else if (const auto *choice = stmtAs<ConditionalStmt>(item.get())) {
      for (const auto &branch : choice->branches())
        eachCheckedBody(branch.statements, model, visit);
    } else if (const auto *owner = stmtAs<ClassDecl>(item.get())) {
      eachCheckedBody(owner->members(), model, visit);
    } else if (const auto *function = stmtAs<FunctionDecl>(item.get())) {
      const bool macro = function->isMacro() || function->isProceduralMacro();
      if (function->body() && written(function->name()) &&
          model.hasAnalyzedFunctionBody(*function))
        visit(macro ? "macro" : "function", function->name(),
              macro || function->isConstexpr());
    } else if (const auto *constructor = stmtAs<ConstructorDecl>(item.get())) {
      if (written(constructor->name()) &&
          model.checkedLifecycle(constructor->name()))
        visit("constructor", constructor->name(),
              constructor->isConstexpr() || constructor->isConsteval());
    } else if (const auto *destructor = stmtAs<DestructorDecl>(item.get())) {
      if (written(destructor->name()) &&
          model.checkedLifecycle(destructor->name()))
        visit("destructor", destructor->name(), false);
    }
  }
}
} // namespace

RedoneCause ApplicationRecords::factChanged(std::string fact,
                                            std::string reason) {
  changedFacts_.insert(fact);
  return {.reason = std::move(reason), .facts = {std::move(fact)}};
}

void ApplicationRecords::confirmViews(
    const std::vector<std::pair<const std::optional<ApplicationInventory> *,
                                const ApplicationInventory *>> &found) {
  const auto about = [](const auto &rows) {
    return std::ranges::any_of(rows, [](const auto &row) {
      return std::ranges::any_of(row.second.facts, [](const auto &fact) {
        return fact.starts_with("view ");
      });
    });
  };
  if (!about(causes_) && !about(stale_) && !about(staleLambdas_))
    return;
  for (const auto &[before, now] : found) {
    if (!*before || !now)
      continue;
    auto known = **before;
    const auto changes = known.worsen(*now);
    if (!changes)
      continue;
    for (const auto *views : {&changes->holds, &changes->destroys})
      for (const auto &view : *views)
        changedFacts_.insert("view " + view);
  }
}

void RedoneCause::confirm(const std::set<std::string> &changed) {
  if (facts.empty() || std::ranges::any_of(facts, [&](const auto &fact) {
        return changed.contains(fact);
      }))
    return;
  accepted = false;
  reason += ", but only until the rest of the edit was checked";
  facts.clear();
}

void ApplicationRecords::confirmCauses() {
  for (auto &[name, cause] : causes_)
    cause.confirm(changedFacts_);
  for (auto *rows : {&stale_, &staleLambdas_})
    for (auto &[name, cause] : *rows)
      cause.confirm(changedFacts_);
}

void ApplicationRecords::explain(const FrontendResult &built, int rounds) {
  confirmCauses();
  redone_ = {.rounds = rounds};
  const auto &hir = built.hir;
  const auto ids = persistentInstanceIdentities(built.semantics, hir);
  // The edit that holds a declaration, or nothing if none does.
  const auto causeOf = [&](const SourceName &name) -> const Cause * {
    const auto &[path, position] = name;
    if (const auto found = causes_.find(name); found != causes_.end())
      return &found->second;
    if (!changedUnits_.contains(path) &&
        std::ranges::none_of(
            edited_, [&](const auto &row) { return row.first == path; }))
      return nullptr;
    const auto *source = read(path);
    if (!source)
      return nullptr;
    for (const auto &function : source->functions)
      if (function.body <= position && position < function.end)
        if (const auto found = causes_.find({path, function.position});
            found != causes_.end())
          return &found->second;
    return nullptr;
  };
  std::map<HirLambdaId, std::size_t> creators;
  // The rows by the identity of their bodies.
  std::map<BodyName, std::size_t> rows;
  std::set<SourceName> listed;
  const auto add = [&](std::string kind, std::string name, const Token *at,
                       const HirBody &body, const BodyName &identity,
                       Cause cause) {
    if (const auto found = stale_.find(identity); found != stale_.end())
      cause = found->second;
    else if (at)
      if (const auto *edit =
              causeOf({std::string(at->source.text()), at->position}))
        cause = *edit;
    if (cause.reason.empty())
      cause.reason = "its own code changed";
    for (const auto &value : body.values)
      if (value.kind == HirValueKind::Lambda && value.lambdaTarget)
        creators.emplace(*value.lambdaTarget, redone_.rows.size());
    rows.emplace(identity, redone_.rows.size());
    if (at)
      listed.emplace(at->source.text(), at->position);
    redone_.rows.push_back({.kind = std::move(kind),
                            .name = std::move(name),
                            .place = at ? std::string(at->source.text()) + ":" +
                                              std::to_string(at->line)
                                        : std::string(),
                            .reason = std::move(cause.reason),
                            .accepted = cause.accepted});
  };
  const auto ownerName = [&](HirClassInstanceId id) {
    const auto *owner =
        built.semantics.findClassType(hir.classInstances()[id - 1].declaration);
    return owner ? owner->qualifiedName : std::string("?");
  };
  const auto lifecycle = [&](MirBodyKind kind,
                             const std::string &identity) -> Cause {
    if (identity.empty())
      return {"it has no stable name", false};
    const auto found = bodies_.find({unsigned(kind), identity});
    if (found == bodies_.end())
      return {"the last build did not compile it", false};
    const auto &row = found->second.lifecycle;
    if (!row.contract.empty())
      return {"its record was refused", false};
    return {row.refusal.empty() ? "its facts were not recorded" : row.refusal,
            false};
  };
  const Cause checkedAgain{"its record was not enough for a caller", false};
  const auto rechecked = [](const auto &rows, const auto &row) {
    return std::ranges::find(rows, row.id) != rows.end();
  };
  for (const auto &row : hir.functionInstances()) {
    const bool again = row.bodyOmitted && row.source && row.source->body() &&
                       rechecked(built.recheckedFunctions, row);
    if (row.bodyOmitted && !again) {
      ++redone_.reused;
      continue;
    }
    if (!row.source || !row.source->body())
      continue;
    const auto &identity = ids.functions[row.id - 1];
    const auto found = functions_.find(identity);
    Cause cause{.accepted = false};
    if (identity.empty())
      cause.reason = "it has no stable name";
    else if (found == functions_.end())
      cause.reason =
          bodies_.contains({unsigned(MirBodyKind::Function), identity})
              ? "its facts were not recorded"
              : "the last build did not compile it";
    else if (found->second.contract.empty())
      cause.reason = found->second.refusal;
    else
      cause = again ? checkedAgain : Cause{"its record was refused", false};
    const auto *info = built.semantics.findFunction(row.declaration);
    add("function", info ? info->qualifiedName : std::string("?"),
        &row.source->name(), row.body,
        {unsigned(MirBodyKind::Function), identity}, std::move(cause));
  }
  for (const auto &row : hir.constructorInstances()) {
    const bool again =
        row.bodyOmitted && rechecked(built.recheckedConstructors, row);
    if (row.bodyOmitted && !again) {
      ++redone_.reused;
      continue;
    }
    if (!row.source && !row.generatedDefault)
      continue;
    add("constructor", ownerName(row.owner),
        row.source ? &row.source->name() : nullptr, row.body,
        {unsigned(MirBodyKind::Constructor), ids.constructors[row.id - 1]},
        again ? checkedAgain
              : lifecycle(MirBodyKind::Constructor,
                          ids.constructors[row.id - 1]));
  }
  for (const auto &row : hir.destructorInstances()) {
    if (row.bodyOmitted) {
      ++redone_.reused;
      continue;
    }
    if (!row.source)
      continue;
    add("destructor", ownerName(row.owner), &row.source->name(), row.body,
        {unsigned(MirBodyKind::Destructor), ids.destructors[row.id - 1]},
        lifecycle(MirBodyKind::Destructor, ids.destructors[row.id - 1]));
  }
  // A lambda is checked with the function that creates it.
  std::vector<const HirLambda *> waiting;
  for (const auto &row : hir.lambdaInstances())
    if (row.bodyOmitted)
      ++redone_.reused;
    else if (row.source)
      waiting.push_back(&row);
  const auto readsLine = lineReadingLambdas();
  std::map<BodyName, const CheckedLambda *> checkedNow;
  if (built.applicationUses)
    for (const auto &row : built.applicationUses->rows)
      if (row.checked)
        checkedNow.emplace(row.name, row.checked.get());
  // Why a lambda is redone with the function that it is written in.
  const auto lambdaCause = [&](const BodyName &name, std::uint64_t code,
                               const RedoneFunction &parent) -> Cause {
    if (const auto found = staleLambdas_.find(name);
        found != staleLambdas_.end())
      return found->second;
    const auto known = useRows_.find(name);
    if (known == useRows_.end() || uses_.rows[known->second].code != code)
      return {parent.accepted ? "its own code changed" : parent.reason,
              parent.accepted};
    const auto &row = uses_.rows[known->second];
    const auto checked = checkedNow.find(name);
    if (checked != checkedNow.end() && row.checked) {
      const auto &then = row.checked->written;
      const auto *now = &checked->second->written;
      if (then.digest != now->digest)
        return {"its own code changed"};
      const auto &before = row.checked->given, &after = checked->second->given;
      const auto [first, other] = std::ranges::mismatch(
          before, after, {},
          [&](auto type) { return uses_.requests.describe(type); },
          [&](auto type) {
            return built.applicationUses->requests.describe(type);
          });
      const auto captures = std::ptrdiff_t(then.ownerless.size());
      if (then.ownerless != now->ownerless ||
          (first != before.end() && first - before.begin() < captures))
        return {"what it captures changed"};
      if (first != before.end() || other != after.end())
        return {"what it is called with changed"};
      if (readsLine.contains(known->second) && !sameLines(then, *now))
        return {"the line number that it reads changed"};
      if (auto reason = reordered(row.checked->asks, checked->second->asks))
        return {std::move(*reason)};
      if (const auto *cause = mentions(now->names)) {
        // Another function can have the name.
        const bool uses = std::ranges::any_of(row.uses, [&](const auto used) {
          const auto place = placeNow(uses_.rows[used].place);
          const auto *source = place ? read(place->first) : nullptr;
          const auto *function = source ? source->find(place->second) : nullptr;
          return function && mentions({function->name}) == cause;
        });
        return uses ? *cause
                    : Cause{"mentions the name of a function that changed",
                            false};
      }
    }
    return {parent.accepted ? "the function that it is written in is redone"
                            : parent.reason,
            false};
  };
  // A further specialization shares the closure of the first.
  for (const auto &row : hir.lambdaInstances())
    if (row.environment)
      if (const auto creator = creators.find(*row.environment);
          creator != creators.end())
        creators.emplace(row.id, creator->second);
  // One lambda can create another, in any order.
  for (bool progress = true; progress && !waiting.empty();) {
    progress = false;
    std::vector<const HirLambda *> rest;
    for (const auto *row : waiting) {
      const auto creator = creators.find(row->id);
      if (creator == creators.end()) {
        rest.push_back(row);
        continue;
      }
      progress = true;
      const auto parent = redone_.rows[creator->second];
      const BodyName name(unsigned(MirBodyKind::Lambda),
                          ids.lambdas[row->id - 1]);
      add("lambda", "in " + parent.name, nullptr, row->body, name,
          lambdaCause(name, row->code, parent));
      redone_.rows.back().place = parent.place;
    }
    waiting = std::move(rest);
  }
  for (const auto *row : waiting)
    add("lambda", "?", nullptr, row->body, {},
        {"its creator is not known", false});
  // The program has no use of these, but the build checked them.
  constexpr std::string_view unused = " (unused)";
  for (const auto &checked : built.applicationChecked) {
    const auto kind = static_cast<MirBodyKind>(checked.name.first);
    if (kind == MirBodyKind::Lambda)
      continue;
    Cause cause{"the last build did not check it", false};
    if (const auto found = stale_.find(checked.name); found != stale_.end())
      cause = found->second;
    else if (const auto *edit = causeOf(checked.source))
      cause = *edit;
    else if (bodies_.contains(checked.name))
      cause = {"its facts were not recorded", false};
    if (cause.reason.empty())
      cause.reason = "its own code changed";
    const auto *source = read(checked.source.first);
    const auto *function =
        source ? source->find(checked.source.second) : nullptr;
    rows.emplace(checked.name, redone_.rows.size());
    listed.insert(checked.source);
    redone_.rows.push_back(
        {.kind = kind == MirBodyKind::Function      ? "function"
                 : kind == MirBodyKind::Constructor ? "constructor"
                                                    : "destructor",
         .name = (function ? function->name : "?") + std::string(unused),
         .place = checked.source.first,
         .reason = std::move(cause.reason),
         .accepted = cause.accepted});
  }
  if (built.applicationUses) {
    const auto &uses = built.applicationUses->rows;
    const std::set<BodyName> lambdas = [&] {
      std::set<BodyName> names;
      for (const auto &checked : built.applicationChecked)
        if (checked.name.first == unsigned(MirBodyKind::Lambda))
          names.insert(checked.name);
      return names;
    }();
    for (const auto &row : uses) {
      if (!lambdas.contains(row.name) || rows.contains(row.name))
        continue;
      // Its creator is not always redone here: a constant can hold a lambda.
      const auto *creator = &row;
      while (creator->creator &&
             (creator == &row ||
              creator->name.first == unsigned(MirBodyKind::Lambda)))
        creator = &uses[*creator->creator];
      const auto parent = rows.find(creator->name);
      const RedoneFunction unknown{.name = "?",
                                   .reason = "its creator is not known"};
      const auto &from =
          parent == rows.end() ? unknown : redone_.rows[parent->second];
      auto cause = lambdaCause(row.name, row.code, from);
      redone_.rows.push_back({.kind = "lambda",
                              .name = "in " + from.name,
                              .place = from.place,
                              .reason = std::move(cause.reason),
                              .accepted = cause.accepted});
    }
  }
  // A caller can need the check of a body that is not compiled again, or that
  // only its instances are compiled of.
  eachCheckedBody(
      built.program.declarations(), built.semantics,
      [&](const std::string &kind, const Token &name, bool runs) {
        const SourceName place(name.source.text(), name.position);
        if (!listed.insert(place).second)
          return;
        const auto *edit = causeOf(place);
        if (kind == "macro" || (runs && !edit && checkBefore(place))) {
          redone_.evaluated.push_back(
              {.kind = kind,
               .name = name.lexeme,
               .place = place.first + ":" + std::to_string(name.line),
               .reason = "it can run at compile time",
               .accepted = false});
          return;
        }
        const auto *before = edit ? nullptr : checkBefore(place);
        const Cause cause =
            edit      ? *edit
            : !before ? Cause{"the last build did not check it", false}
            : before->complete
                ? checkedAgain
                : Cause{"the record cannot say what its check found", false};
        redone_.rows.push_back(
            {.kind = kind,
             .name = name.lexeme,
             .place = place.first + ":" + std::to_string(name.line),
             .reason =
                 cause.reason.empty() ? "its own code changed" : cause.reason,
             .accepted = cause.accepted});
      });
  writeTable(redone_);
}

void ApplicationRecords::explainRefusal() {
  RedoneFunctions found;
  for (const auto &[name, cause] : causes_) {
    const auto *source = read(name.first);
    const auto *function = source ? source->find(name.second) : nullptr;
    if (!function)
      continue;
    const auto &tokens = source->tokens;
    const auto token =
        std::ranges::lower_bound(tokens, name.second, {}, &Token::position);
    found.rows.push_back(
        {.kind = function->constructor  ? "constructor"
                 : function->destructor ? "destructor"
                                        : "function",
         .name = function->name,
         .place = name.first + (token == tokens.end()
                                    ? std::string()
                                    : ":" + std::to_string(token->line)),
         .reason = cause.reason.empty() ? "its own code changed" : cause.reason,
         .accepted = cause.accepted});
  }
  writeTable(found);
}

} // namespace lang::driver::detail
