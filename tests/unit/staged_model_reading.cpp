// A staged constant reads the analysis that requires it in place: its lookups
// record no demand there, and the entry it synthesises is lent, not recorded.
#include "gti/frontend.h"
#include "semantic_model_test_access.h"
#include "unit_test.h"

#include <iostream>
#include <string_view>
#include <unordered_set>

namespace {
using namespace lang;

bool failed = false;
void require(bool value, const char *message) {
  if (value)
    return;
  std::cerr << message << '\n';
  failed = true;
}

const FunctionDecl *function(const FrontendResult &source,
                             std::string_view name) {
  for (const auto &statement : source.program.declarations())
    if (const auto *found = stmtAs<FunctionDecl>(statement.get());
        found && found->name().lexeme == name)
      return found;
  return nullptr;
}

FrontendResult analyze(const char *text, FrontendWorkMetrics *metrics) {
  FrontendOptions options;
  options.stopAfter = FrontendPhase::Semantics;
  options.workMetrics = metrics;
  return Frontend(std::move(options)).analyze("staged-reading.gti", text);
}
} // namespace

GTI_UNIT_TEST(staged_model_reading_demand) {
  const auto source = analyze("int value() { return 7; }\n"
                              "int other() { return value(); }\n"
                              "int main() { return other(); }\n",
                              nullptr);
  const auto *value = function(source, "value");
  const auto *other = function(source, "other");
  const auto *main = function(source, "main");
  if (!source.semanticValid || !value || !other || !main)
    return 1;
  const SemanticModel &model = source.semantics;
  require(model.onlyDemandObservesReads(),
          "a finished model has no base and no journal");
  const auto *info = model.findFunction(*value);
  if (!info)
    return 1;

  std::unordered_set<FunctionId> demands;
  auto *const previous = model.setFunctionDemandSink(&demands);
  SemanticModel delta;
  SemanticModelTestAccess::beginInstanceDelta(delta, model);
  require(!delta.onlyDemandObservesReads(),
          "a delta can mark the model it extends");
  require(delta.findFunction(*value) == info && demands.contains(info->id),
          "an ordinary delta demands what it looks up in its base");

  demands.clear();
  delta.silenceBaseDemand();
  SemanticModel nested;
  SemanticModelTestAccess::beginInstanceDelta(nested, delta);
  require(delta.findFunction(*value) == info &&
              delta.findFunction(info->id) == info &&
              nested.findFunction(*value) == info &&
              nested.findFunction(info->id) == info && demands.empty(),
          "a staged delta reads its base without a demand, and so does a "
          "delta over it");
  require(model.findFunction(info->id) == info && demands.size() == 1,
          "the model's own readers still demand between those reads");
  demands.clear();
  const SemanticModel moved = std::move(delta);
  require(moved.findFunction(*value) == info && demands.empty(),
          "a moved staged delta stays silent");
  SemanticModel reused;
  SemanticModelTestAccess::beginInstanceDelta(reused, model);
  reused.silenceBaseDemand();
  SemanticModelTestAccess::beginInstanceDelta(reused, model);
  require(reused.findFunction(*value) == info && demands.size() == 1,
          "a new delta demands again");

  SemanticModel journaled;
  SemanticModelTestAccess::beginInstanceReuseJournal(journaled);
  require(!journaled.onlyDemandObservesReads(),
          "a reuse journal observes more than function lookups");
  model.setFunctionDemandSink(previous);

  // Any declaration the model has not recorded can stand for the entry.
  const auto foreign = analyze("int entry() { return 1; }\n"
                               "int main() { return 0; }\n",
                               nullptr);
  const auto *entry = function(foreign, "entry");
  if (!entry || !entry->body())
    return 1;
  const FunctionId id = 1'000'000'000;
  const Stmt *statement = entry->body()->statements().front().get();
  const SemanticModel::LentFunction lent{
      .info = {.id = id, .declaration = entry, .qualifiedName = "$entry"},
      .statement = statement,
      .fullExpressions = {{.order = 1, .statement = statement}}};
  const auto absent = [&](const SemanticModel &reader) {
    return !reader.findFunction(*entry) && !reader.findFunction(id) &&
           !reader.hasAnalyzedFunctionBody(*entry) &&
           reader.fullExpressionsFor(*statement).empty();
  };
  const auto count = model.functionCount();
  require(absent(model), "the entry is not recorded");
  require(model.lendFunction(&lent) == nullptr, "nothing was lent before");
  require(model.findFunction(*entry) == &lent.info &&
              model.findFunction(id) == &lent.info &&
              model.hasAnalyzedFunctionBody(*entry) &&
              model.fullExpressionsFor(*statement).size() == 1,
          "a lent entry reads as recorded");
  require(model.findFunction(*value) == info && model.functionCount() == count,
          "a loan changes no recorded function");
  require(model.lendFunction(nullptr) == &lent && absent(model),
          "nothing of the entry outlives its loan");
  return failed ? 1 : 0;
}

// Preparing a constant inside a function body used to copy the whole model
// twice: once for the entry's reader and once for the instance worker. So did
// reading a field whose extent is not resolved yet.
GTI_UNIT_TEST(staged_model_reading_copies_no_program) {
  FrontendWorkMetrics metrics;
  const auto source = analyze(R"(
constexpr uint64_t extent = 3;
class Pair<T> {
public:
  T first;
  int count = 2;
  constexpr Pair(T value) : first(value) {}
  constexpr int size() { return this.count; }
};
int read<T>(Table<T>& table) { return table.values[0]; }
class Table<T> {
public:
  int values[extent] = {};
  T extra;
  Table(T value) : extra(value) {}
};
consteval int total(int extra) {
  Pair<int> pair = Pair<int>(extra);
  return pair.size() + pair.first;
}
int main() {
  int first = total(4);
  int second = total(5);
  mut Table<int> table = Table<int>(2);
  return first + second - 13 + read(table);
}
)",
                              &metrics);
  for (const auto &diagnostic : source.diagnostics)
    std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  require(source.semanticValid, "the staged constants are accepted");
  require(metrics.constexprMirExecutions >= 2, "both constants were staged");
  if (metrics.constexprStagedModelCopies != 0)
    std::cerr << metrics.constexprStagedModelCopies << " model copies\n";
  require(metrics.constexprStagedModelCopies == 0,
          "a constant required by a body copies no semantic model");
  return failed ? 1 : 0;
}
