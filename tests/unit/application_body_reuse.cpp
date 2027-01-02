// A broken sibling, undo and a new repair give what a fresh analysis gives.
#include "gti/driver/compilation.h"
#include "gti/frontend.h"
#include "gti/mir_printer.h"
#include "gti/source_loader.h"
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

GTI_UNIT_TEST(application_body_edits) {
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
    const auto check = [&](std::string value, bool success) {
      const auto text = source(value);
      const auto actual = Frontend(options).analyze(path, text);
      const auto expected = Frontend(fresh).analyze(path, text);
      return same(actual, expected) && actual.canGenerateCode() == success;
    };
    if (!check("1", true) || !check("missing", false) || !check("1", true) ||
        !check("missing", false) || !check("300", true))
      return 1;
    options.cache->invalidate(path.string());
    if (!check("300", true))
      return 1;
  }

  // Changing the binding or introducing a demand must discard the old
  // answer. An erroneous attempt cannot populate the next revision.
  FrontendOptions shared;
  shared.cache = std::make_shared<FrontendCache>();
  const auto compare = [&](std::string text) {
    const auto actual = Frontend(shared).analyze(path, text);
    const auto fresh = Frontend().analyze(path, text);
    return same(actual, fresh);
  };
  if (!compare("int f(int x){return x / 2;} int main(){return f(4);}") ||
      !compare("\nint f(int x){return x / 2;} int main(){return f(5);}") ||
      !compare("int f(int y){return x / 2;} int main(){return f(4);}") ||
      !compare("int f(int x){return x / 3;} int main(){return bad;}") ||
      !compare("int f(int x){return x / 3;} int main(){return f(4);}") ||
      !compare("int f(int x){return other(x);} int main(){return f(4);}"))
    return 1;
  shared.cache = std::make_shared<FrontendCache>(FrontendCacheLimits{0, 0});
  if (!compare("int main(){return 5;}") || !compare("int main(){return 5;}") ||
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
    return driver::checkCompilation(request, std::move(inputs), nullptr)
               .succeeded() == success;
  };
  return driverCheck("1", true) && driverCheck("missing", false) &&
                 driverCheck("1", true) && driverCheck("22", true)
             ? 0
             : 1;
}
