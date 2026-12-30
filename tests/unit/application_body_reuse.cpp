// A broken sibling, undo and a novel repair reuse only closed integer returns.
#include "gti/driver/compilation.h"
#include "gti/frontend.h"
#include "gti/mir_printer.h"
#include "gti/source_loader.h"
#include "gti/work_census.h"
#include "unit_test.h"

#include <iostream>

namespace {
using namespace lang;

bool same(const FrontendResult &a, const FrontendResult &b) {
  if (a.diagnostics != b.diagnostics ||
      a.canGenerateCode() != b.canGenerateCode())
    return false;
  if (a.canGenerateCode() &&
      MirPrinter().print(a.mir) != MirPrinter().print(b.mir)) {
    std::cerr << "MIR mismatch\n";
    return false;
  }
  const auto &left =
      a.semantics.database().occurrences(a.sourceGraph.entryUnit());
  const auto &right =
      b.semantics.database().occurrences(b.sourceGraph.entryUnit());
  if (left.size() != right.size()) {
    std::cerr << "occurrences " << left.size() << " vs " << right.size()
              << '\n';
    return false;
  }
  for (std::size_t i = 0; i < left.size(); ++i) {
    const auto &x = left[i];
    const auto &y = right[i];
    if (x.span != y.span || x.name != y.name || x.kind != y.kind ||
        x.roles != y.roles || x.symbol != y.symbol || x.type != y.type ||
        x.access != y.access || x.traits != y.traits ||
        x.bindingKind != y.bindingKind || x.sourceUnit != y.sourceUnit) {
      std::cerr << "occurrence " << i << " " << x.name << " vs " << y.name
                << '\n';
      return false;
    }
  }
  return true;
}
} // namespace

GTI_UNIT_TEST(application_body_reuse) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang;
  const auto path = std::filesystem::current_path() / "reuse.gti";
  const auto source = [](std::string value) {
    return "int edited() { return " + value +
           "; }\nint stable(int n) { return n * 3 + 2; }\n"
           "T identity<T>(T n) { return n; }\n"
           "int main() { return identity(stable(edited())); }";
  };
  for (bool editor : {false, true}) {
    FrontendOptions options;
    options.toolingOccurrences = editor;
    options.lowerEntryUnitOnly = editor;
    options.trustedBodies = TrustedBodyAnalysis::Reachable;
    auto fresh = options;
    options.cache = std::make_shared<FrontendCache>();
    FrontendWorkMetrics metrics;
    options.workMetrics = &metrics;
    const auto check = [&](std::string value, bool success, std::size_t hits) {
      metrics.clear();
      const auto text = source(value);
      const auto start = workCensus()[WorkKind::SemanticFunctionBody];
      const auto actual = Frontend(options).analyze(path, text);
      const auto middle = workCensus()[WorkKind::SemanticFunctionBody];
      const auto expected = Frontend(fresh).analyze(path, text);
      const auto end = workCensus()[WorkKind::SemanticFunctionBody];
      std::cerr << value << " bodies " << middle - start << " fresh "
                << end - middle << " hits " << metrics.applicationBodyHits
                << " instances " << metrics.applicationInstanceBodyHits << '\n';
      for (const auto &d : actual.diagnostics)
        std::cerr << d.message << '\n';
      return same(actual, expected) && actual.canGenerateCode() == success &&
             metrics.applicationBodyHits == hits &&
             (!hits || middle - start < end - middle);
    };
    if (!check("1", true, 0) || !check("missing", false, 1) ||
        !check("1", true, 2) || !check("missing", false, 1) ||
        !check("300", true, 1) || !metrics.applicationInstanceBodyHits)
      return 1;
    options.cache->invalidate(path.string());
    if (!check("300", true, 0))
      return 1;
    options.reuseApplicationBodies = false;
    if (!check("300", true, 0) || metrics.applicationInstanceBodyHits)
      return 1;
  }

  // Changing the binding or introducing a demand must discard the old
  // answer. An erroneous attempt cannot populate the next revision.
  FrontendOptions shared;
  shared.cache = std::make_shared<FrontendCache>();
  FrontendWorkMetrics trace;
  shared.workMetrics = &trace;
  const auto compare = [&](std::string text, std::size_t hits) {
    trace.clear();
    const auto actual = Frontend(shared).analyze(path, text);
    const auto fresh = Frontend().analyze(path, text);
    return same(actual, fresh) && trace.applicationBodyHits == hits;
  };
  if (!compare("int f(int x){return x / 2;} int main(){return f(4);}", 0) ||
      !compare("\nint f(int x){return x / 2;} int main(){return f(5);}", 1) ||
      !compare("int f(int y){return x / 2;} int main(){return f(4);}", 0) ||
      !compare("int f(int x){return x / 3;} int main(){return bad;}", 0) ||
      !compare("int f(int x){return x / 3;} int main(){return f(4);}", 0) ||
      !compare("int f(int x){return other(x);} int main(){return f(4);}", 0))
    return 1;
  shared.cache = std::make_shared<FrontendCache>(FrontendCacheLimits{0, 0});
  if (!compare("int main(){return 5;}", 0) ||
      !compare("int main(){return 5;}", 0) ||
      shared.cache->stats().entries != 0)
    return 1;

  const auto request =
      driver::CompilationRequest(path, {}, TargetInfo::host(),
                                 OptimizationLevel::O0, CppStandard::Cpp20)
          .withFrontendReuse({.parses = std::make_shared<FrontendCache>()});
  const auto driverCheck = [&](const std::string &edit, bool success) {
    SourceLoader loader;
    driver::CompilationInputs inputs;
    inputs.sourceGraph = loader.load(path, source(edit));
    inputs.sources = loader.sources();
    inputs.sourceValid = !loader.hadError();
    auto before = workCensus()[WorkKind::SemanticFunctionBody];
    auto result = driver::checkCompilation(request, std::move(inputs), nullptr);
    if (result.succeeded() != success)
      return std::size_t{0};
    return workCensus()[WorkKind::SemanticFunctionBody] - before;
  };
  const auto initial = driverCheck("1", true);
  const auto error = driverCheck("missing", false);
  const auto undo = driverCheck("1", true);
  const auto repair = driverCheck("22", true);
  return error && undo && repair && undo < repair && repair < initial ? 0 : 1;
}
