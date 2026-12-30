// A checked application's executable prefix must match independent fresh MIR,
// including compact failure locations, hosted startup and initialization.
#include "gti/frontend.h"
#include "gti/mir_lowering.h"
#include "unit_test.h"

#include <iostream>

GTI_UNIT_TEST(reachable_mir_projection) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang;
  const auto source = R"gti(
    mut int seed = 4;
    [[track_caller]] int step(int n) { return 20 / n; }
    int unused(int n) { return step(n) + 100 / n; }
    struct Owner {
      int value;
      Owner(int n) : value(step(n)) {}
      ~Owner() { int seen = step(this.value); }
    };
    T identity<T>(T n) { return n; }
    int main() { Owner local{seed}; return step(identity(local.value)) / seed; }
  )gti";
  for (const auto debug :
       {SourceDebugProfile::None, SourceDebugProfile::LexicalV1}) {
    FrontendWorkMetrics work;
    FrontendOptions options;
    options.lowerReachableOnly = true;
    options.lowerLibraryReachableOnly = true;
    options.requireEntryPoint = true;
    options.sourceDebugProfile = debug;
    options.workMetrics = &work;
    auto result = Frontend(options).analyze("prefix.gti", source);
    if (!result.canGenerateCode() || work.mirReachablePrefixReuses != 1 ||
        work.mirReachablePrefixFallbacks != 0 || !result.mir.hostedStartup() ||
        result.mir.constructorInstances().empty() ||
        result.mir.destructorInstances().empty() ||
        result.failureMetadata.assignments().empty() ||
        result.failureMetadata.callerAssignments().empty()) {
      for (const auto &diagnostic : result.diagnostics)
        std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
      std::cerr << "Expected a projected, executable root closure, reused "
                << work.mirReachablePrefixReuses << ", fell back "
                << work.mirReachablePrefixFallbacks << '\n';
      return 1;
    }
    auto fresh = MirLowerer().lower(result.hir, result.failureMetadata);
    if (!fresh.valid() || fresh.program != result.mir) {
      std::cerr << "Projected MIR differs from fresh executable lowering.\n";
      return 1;
    }
    options.retainApplicationBodies = true;
    auto complete = Frontend(options).analyze("prefix.gti", source);
    if (!complete.canGenerateCode() ||
        complete.mir.functionInstances().size() <=
            result.mir.functionInstances().size())
      return 1;
    bool remappedLocal = false, remappedCaller = false;
    for (const auto &assignment : result.failureMetadata.assignments()) {
      const DefinedFailureOrigin origin{.outcomes = assignment.outcomes,
                                        .sourceUnit = assignment.sourceUnit,
                                        .start = assignment.start,
                                        .end = assignment.end,
                                        .line = assignment.line};
      const auto fullSite = complete.failureMetadata.siteFor(origin);
      if (!fullSite)
        return 1;
      remappedLocal |= *fullSite != assignment.site;
    }
    for (const auto &assignment : result.failureMetadata.callerAssignments()) {
      const auto fullSite =
          complete.failureMetadata.callerSiteFor(assignment.origin);
      if (!fullSite)
        return 1;
      remappedCaller |= *fullSite != assignment.site;
    }
    if (!remappedLocal || !remappedCaller) {
      std::cerr << "Fixture must move both caller and failure location IDs.\n";
      return 1;
    }
  }
  return 0;
}

GTI_UNIT_TEST(reachable_mir_checks_unused_bodies) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang;
  FrontendWorkMetrics work;
  FrontendOptions options;
  options.requireEntryPoint = true;
  options.lowerReachableOnly = true;
  options.lowerLibraryReachableOnly = true;
  options.rawPointerAudit = RawPointerAuditMode::Warn;
  options.workMetrics = &work;
  const auto warn = Frontend(options).analyze("unused.gti", R"gti(
    mut int global = 7;
    int* source() { return &global; }
    int unused() {
      auto pointer = source();
      int& checked = global;
      unsafe { *pointer = 9; }
      return checked;
    }
    int main() { return 0; }
  )gti");
  if (!warn.canGenerateCode() || work.mirReachablePrefixReuses != 1 ||
      std::ranges::count_if(warn.diagnostics, [](const auto &d) {
        return d.code == "GTI-S2102";
      }) != 1) {
    std::cerr << "Lost or duplicated the unused function's raw audit.\n";
    return 1;
  }
  work.clear();
  const auto reject = Frontend(options).analyze("unused.gti", R"gti(
    mut int global = 7;
    void bump() { global = global + 1; }
    int unused() {
      int& borrowed = global;
      bump();
      return borrowed;
    }
    int main() { return 0; }
  )gti");
  if (reject.canGenerateCode() || !reject.mirBorrowRejected ||
      work.mirReachablePrefixReuses != 0 ||
      !std::ranges::any_of(reject.diagnostics, [](const auto &d) {
        return d.code == "GTI-S2045";
      })) {
    std::cerr
        << "An unused application's persistent-storage rejection was lost.\n";
    return 1;
  }
  return 0;
}

// Dynamic receivers and TLS still have their final closed-world contracts
// when the discarded application declares another override.
GTI_UNIT_TEST(reachable_mir_virtual_storage) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang;
  FrontendWorkMetrics work;
  FrontendOptions options;
  options.requireEntryPoint = true;
  options.lowerReachableOnly = true;
  options.lowerLibraryReachableOnly = true;
  options.workMetrics = &work;
  const auto result = Frontend(options).analyze("virtual.gti", R"gti(
    thread_local mut int value = 7;
    class Source {
    public:
      Source() = default;
      virtual int read() { return 0; }
    };
    class Reader : public Source {
    public:
      Reader() = default;
      int read() override { return value; }
    };
    class Unused : public Source {
    public:
      Unused() = default;
      int read() override { value = 4; return 42 / value; }
    };
    int inspect(Source& input) { return input.read(); }
    int unused() { Unused input{}; return inspect(input); }
    int main() { Reader input{}; return inspect(input); }
  )gti");
  if (!result.canGenerateCode() ||
      work.mirReachablePrefixReuses + work.mirReachablePrefixFallbacks != 1 ||
      result.mir.threadLocalStorage().empty()) {
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
    return 1;
  }
  auto fresh = MirLowerer().lower(result.hir, result.failureMetadata);
  if (!fresh.valid() || fresh.program != result.mir) {
    std::cerr << "Final dynamic dispatch and storage differ from fresh MIR.\n";
    return 1;
  }
  return 0;
}
