#include "mir_body_answers.h"

#include "mir_text_contracts.h"
#include "mir_verification_queries.h"

#include <algorithm>
#include <charconv>
#include <ranges>
#include <set>

namespace lang::mir_detail {
namespace {
constexpr std::string_view prefix = "b:";

template <class Rows> std::string list(const Rows &rows) {
  std::string result;
  for (const auto row : rows) {
    if (!result.empty())
      result += ',';
    if (row == BodyAnswers::reach)
      result += '^';
    else if (row & BodyAnswers::statics)
      result += symbolMark + std::to_string(row & ~BodyAnswers::statics);
    else if (row & BodyAnswers::captures)
      result += 'c' + std::to_string(row & ~BodyAnswers::captures);
    else
      result += std::to_string(row);
  }
  return result;
}

bool number(std::string_view text, auto &value, int base = 10) {
  const auto *end = text.data() + text.size();
  return !text.empty() &&
         std::from_chars(text.data(), end, value, base).ptr == end;
}

bool list(std::string_view text, std::vector<std::size_t> &rows) {
  while (!text.empty()) {
    const auto comma = text.find(',');
    const auto entry = text.substr(0, comma);
    if (entry == "^")
      rows.push_back(BodyAnswers::reach);
    else if (entry.starts_with(symbolMark)) {
      if (!number(entry.substr(1), rows.emplace_back()))
        return false;
      rows.back() |= BodyAnswers::statics;
    } else if (entry.starts_with('c')) {
      if (!number(entry.substr(1), rows.emplace_back()))
        return false;
      rows.back() |= BodyAnswers::captures;
    } else if (!number(entry, rows.emplace_back()))
      return false;
    if (comma == std::string_view::npos)
      return true;
    text.remove_prefix(comma + 1);
  }
  return true;
}

template <class Callable> constexpr MirBodyKind kindOf() {
  return std::is_same_v<Callable, MirFunctionInstance>
             ? MirBodyKind::Function
             : MirBodyKind::Constructor;
}

template <class Callable>
bool number(const Callable &callable, const std::vector<MirCarrierRoot> &roots,
            std::vector<std::size_t> &rows) {
  for (const auto root : roots) {
    if (root == mirCallerReach) {
      rows.push_back(BodyAnswers::reach);
    } else if (root == MirCarrierRoot{MirPlaceRootKind::This, 0}) {
      rows.push_back(0);
    } else if (root.kind == MirPlaceRootKind::Symbol && !root.packElement) {
      rows.push_back(root.identity | BodyAnswers::statics);
    } else {
      const auto index =
          root.packElement || callable.parameterBindings.size() !=
                                  callable.parameterTypes.size()
              ? std::nullopt
              : mirRetainingParameterIndex(callable.body,
                                           callable.parameterTypes,
                                           callable.parameterBindings, root);
      if (!index)
        return false;
      rows.push_back(*index + 1);
    }
  }
  std::ranges::sort(rows);
  return true;
}

// Asks about each input, by the number that `KeptInputs` and a record use.
template <class Visit>
void eachInput(std::optional<std::size_t> object, std::size_t parameters,
               Visit visit) {
  if (object)
    visit(*object, std::size_t{0});
  for (std::size_t index = 0; index < parameters; ++index)
    visit(index, index + 1);
}

void recordKept(BodyAnswers &answers, KeptInputs &kept, MirBodyKind kind,
                std::size_t id, std::optional<std::size_t> object,
                std::size_t parameters) {
  eachInput(object, parameters, [&](std::size_t input, std::size_t name) {
    // Lent storage only adds to what counts, and a direct call only leaves
    // some out.
    if (!kept.keepsInput(kind, id, input, true, false, KeptInputs::everywhere))
      return;
    for (const bool lent : {false, true})
      for (const bool direct : {false, true}) {
        if (!kept.keepsInput(kind, id, input, lent, direct,
                             KeptInputs::everywhere))
          continue;
        // A route that no caller can name leads wherever it asks.
        BodyAnswers::Routes routes = KeptInputs::everywhere;
        eachInput(object, parameters, [&](std::size_t route, std::size_t) {
          if (!kept.keepsInput(kind, id, input, lent, direct,
                               KeptInputs::route(route)))
            routes &= ~KeptInputs::route(route);
        });
        answers.kept.push_back({name, lent, direct, routes});
      }
  });
}

template <class Callable>
std::optional<std::string>
recordOf(const Callable &callable, const MirRetainingStoreEffects &effects,
         const std::optional<std::vector<MirCarrierRoot>> &targets, bool method,
         BodyAnswers answers, KeptInputs &kept) {
  auto record = retentionRecord(callable, effects, true);
  if (!record)
    return std::nullopt;
  if (targets && !number(callable, *targets, answers.targets.emplace()))
    return std::nullopt;
  if (effects.returnedOriginsBesideOverrides &&
      !number(callable, *effects.returnedOriginsBesideOverrides,
              answers.returned.emplace()))
    return std::nullopt;
  recordKept(answers, kept, kindOf<Callable>(), callable.id,
             method ? std::optional(KeptInputs::receiver) : std::nullopt,
             callable.parameterTypes.size());
  if (record->empty())
    *record = "complete";
  return *record + ' ' + answers.text();
}
} // namespace

bool BodyAnswers::keeps(std::size_t input, bool lent, bool direct,
                        Routes routes) const {
  return std::ranges::any_of(kept, [&](const Kept &row) {
    return row.input == input && row.lent == lent && row.direct == direct &&
           (routes == KeptInputs::everywhere || (row.routes & routes) != 0);
  });
}

std::string BodyAnswers::text() const {
  std::string result(prefix);
  result += targets ? list(*targets) : "?";
  result += '|' + list(unkept);
  result += '|' + (returned ? list(*returned) : std::string("?"));
  result += '|' + (copied ? std::to_string(*copied) : std::string());
  result += '|' + list(owned) + '|';
  for (const auto &row : kept) {
    char routes[16];
    const auto end =
        std::to_chars(std::begin(routes), std::end(routes), row.routes, 16).ptr;
    if (result.back() != '|')
      result += ',';
    result += std::to_string(row.input) + (row.lent ? "l" : "") +
              (row.direct ? "d" : "") + '=' + std::string(routes, end);
  }
  return result + (outside ? "|x" : "|");
}

std::optional<std::string>
renameStatics(std::string_view record, char mark,
              const std::function<std::string(std::string_view)> &rename) {
  std::string result;
  // A name starts after one of these, and no name has one.
  constexpr std::string_view ends = " <,|:";
  while (!record.empty()) {
    const auto end = std::min(record.find_first_of(ends), record.size());
    const auto word = record.substr(0, end);
    if (word.starts_with(mark) && word.size() > 1 &&
        (mark != symbolMark ||
         std::ranges::all_of(word.substr(1), [](char letter) {
           return letter >= '0' && letter <= '9';
         }))) {
      const auto name = rename(word.substr(1));
      if (name.empty())
        return std::nullopt;
      result += name;
    } else {
      result += word;
    }
    if (end < record.size())
      result += record[end];
    record.remove_prefix(std::min(end + 1, record.size()));
  }
  return result;
}

void markOwnedText(std::string &record) {
  if (record.empty())
    record = "complete";
  record.append(" ").append(ownedTextMark);
}

std::optional<std::string_view> recordPart(std::string_view record,
                                           std::string_view name) {
  for (auto start = record.find(name); start != std::string_view::npos;
       start = record.find(name, start + 1))
    if (start == 0 || record[start - 1] == ' ') {
      const auto rest = record.substr(start + name.size());
      return rest.substr(0, rest.find(' '));
    }
  return std::nullopt;
}

std::optional<BodyAnswers> BodyAnswers::read(std::string_view record) {
  const auto rest = recordPart(record, prefix);
  if (!rest)
    return std::nullopt;
  std::vector<std::string_view> fields;
  for (const auto part : *rest | std::views::split('|'))
    fields.emplace_back(part.begin(), part.end());
  if (fields.size() != 7)
    return std::nullopt;
  BodyAnswers result;
  if (fields[0] != "?" && !list(fields[0], result.targets.emplace()))
    return std::nullopt;
  if (!list(fields[1], result.unkept) ||
      (fields[2] != "?" && !list(fields[2], result.returned.emplace())) ||
      (!fields[3].empty() && !number(fields[3], result.copied.emplace())) ||
      !list(fields[4], result.owned))
    return std::nullopt;
  auto rows = fields[5];
  while (!rows.empty()) {
    const auto comma = rows.find(',');
    const auto row = rows.substr(0, comma);
    const auto equal = row.find('=');
    if (equal == std::string_view::npos)
      return std::nullopt;
    auto name = row.substr(0, equal);
    auto &entry = result.kept.emplace_back();
    if (name.ends_with('d')) {
      entry.direct = true;
      name.remove_suffix(1);
    }
    if (name.ends_with('l')) {
      entry.lent = true;
      name.remove_suffix(1);
    }
    if (!number(name, entry.input) ||
        !number(row.substr(equal + 1), entry.routes, 16))
      return std::nullopt;
    rows = comma == std::string_view::npos ? std::string_view{}
                                           : rows.substr(comma + 1);
  }
  result.outside = fields[6] == "x";
  return result;
}

std::optional<std::string> bodyRecord(const MirProgram &program,
                                      const MirFunctionInstance &function,
                                      MirCarrierAnalysis &analysis,
                                      KeptInputs &kept) {
  BodyAnswers answers;
  answers.unkept = analysis.unkeptParameters(function.id);
  answers.copied = copiedReferenceParameter(function);
  for (const auto &loan : function.body.loans) {
    if (!loan.entry || !ownedContentEntry(function.body, loan, &program))
      continue;
    const auto *place = function.body.findPlace(loan.source);
    const auto binding =
        place ? std::ranges::find(function.parameterBindings, place->binding)
              : function.parameterBindings.end();
    if (place && place->root == MirPlaceRootKind::This)
      answers.owned.push_back(0);
    else if (binding != function.parameterBindings.end())
      answers.owned.push_back(binding - function.parameterBindings.begin() + 1);
    else
      return std::nullopt;
  }
  std::ranges::sort(answers.owned);
  const auto repeated = std::ranges::unique(answers.owned);
  answers.owned.erase(repeated.begin(), repeated.end());
  auto record = recordOf(function, analysis.retainingStores(function.id),
                         analysis.functionTargets(function.id),
                         function.owner && !function.staticMember,
                         std::move(answers), kept);
  if (record && kept.writesOwnedText(function.id))
    markOwnedText(*record);
  return record;
}

std::optional<std::string> bodyRecord(const MirProgram &program,
                                      const MirConstructorInstance &constructor,
                                      MirCarrierAnalysis &analysis,
                                      KeptInputs &kept) {
  BodyAnswers answers;
  answers.outside = !analysis.packageConstructor(constructor.id);
  const auto borrows = constructorBorrowRecord(program, constructor);
  const auto texts = constructorTextRecord(program, constructor);
  auto record =
      recordOf(constructor, analysis.constructorStores(constructor.id),
               analysis.constructorTargets(constructor.id), true,
               std::move(answers), kept);
  if (!record || !borrows || !texts)
    return std::nullopt;
  return *record + *borrows + *texts;
}

std::optional<std::string> bodyRecord(const MirProgram &,
                                      const MirDestructorInstance &destructor,
                                      MirCarrierAnalysis &analysis,
                                      KeptInputs &kept) {
  BodyAnswers answers;
  answers.outside = !analysis.packageDestructor(destructor.id);
  if (const auto targets = analysis.destructorTargets(destructor.id))
    for (auto &rows = answers.targets.emplace(); const auto root : *targets) {
      if (root == mirCallerReach)
        rows.push_back(BodyAnswers::reach);
      else if (root == MirCarrierRoot{MirPlaceRootKind::This, 0})
        rows.push_back(0);
      else
        return std::nullopt;
    }
  recordKept(answers, kept, MirBodyKind::Destructor, destructor.id,
             KeptInputs::receiver, 0);
  return answers.text();
}

std::optional<std::string> bodyRecord(const MirProgram &program,
                                      const MirLambdaInstance &lambda,
                                      MirCarrierAnalysis &analysis,
                                      KeptInputs &kept) {
  // The size of its frame depends on its body.
  if (lambda.async)
    return std::nullopt;
  BodyAnswers answers;
  if (const auto targets = analysis.lambdaTargets(lambda.id)) {
    auto &rows = answers.targets.emplace();
    for (const auto root : *targets) {
      const auto capture =
          root.kind == MirPlaceRootKind::Symbol
              ? std::ranges::find(lambda.captureSymbols, root.identity)
              : lambda.captureSymbols.end();
      if (capture != lambda.captureSymbols.end())
        rows.push_back(std::size_t(capture - lambda.captureSymbols.begin()) |
                       BodyAnswers::captures);
      else if (!number(lambda, {root}, rows))
        return std::nullopt;
    }
    std::ranges::sort(rows);
  }
  const auto relays = analysis.closureRelays(lambda.id);
  recordKept(answers, kept, MirBodyKind::Lambda, lambda.id, KeptInputs::closure,
             lambda.parameterTypes.size());
  return std::string("relays:") +
         (!relays   ? '?'
          : *relays ? '1'
                    : '0') +
         lambdaTextRecord(program, lambda) + ' ' + answers.text();
}

} // namespace lang::mir_detail
