// A native refusal left out for a reported error returns if that error goes,
// and goes with an analysis attempt that is discarded.
#include "../../src/compiler/semantic_analyzer_impl.h"
#include "../../src/compiler/verified_macro_unit.h"
#include "gti/frontend.h"
#include "gti/semantic_analyzer.h"
#include "unit_test.h"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <random>

namespace {
using namespace lang;

// An explicit instantiation may name private members: the repeated attempts
// below run the analyzer's own loops, which have no public entry.
struct ImplKey {};
struct AttemptKey {};
struct SessionKey {};
struct OutcomeKey {};
struct BeginKey {};
struct EndKey {};
template <typename Key, auto Member> struct Expose {
  friend auto expose(Key) { return Member; }
};
auto expose(ImplKey);
auto expose(AttemptKey);
auto expose(SessionKey);
auto expose(OutcomeKey);
auto expose(BeginKey);
auto expose(EndKey);
template struct Expose<ImplKey, &SemanticVisitor::impl>;
auto &implOf(SemanticVisitor &visitor) { return *(visitor.*expose(ImplKey{})); }
using Impl = std::remove_reference_t<decltype(implOf(
    std::declval<SemanticVisitor &>()))>;
using Attempt = std::function<int()>;
template struct Expose<AttemptKey, &Impl::withBodyDemands<Attempt &>>;
template struct Expose<SessionKey, &Impl::requestSession>;
template struct Expose<OutcomeKey, &Impl::concreteClassAssertionsFail>;
template struct Expose<BeginKey, &Impl::beginAssertionTracking>;
template struct Expose<EndKey, &Impl::endAssertionTracking>;
auto &sessionOf(Impl &impl) { return impl.*expose(SessionKey{}); }

enum class Fault {
  None,
  DropError,
  BorrowOnly,
  BorrowWithStructural,
  RepeatAttempt,
  KeepAttempt,
  Refuse,
  RefuseAlone
};
// The analysis under test, and what happens to it after the refusal.
SemanticVisitor *analysis = nullptr;
const FunctionDecl *finished = nullptr; // a body no analysis can complete
Fault fault = Fault::None;
int refused = 0, dropped = 0, attempts = 0;
const char *borrowCode = "GTI-S2017";

// The refusals the analysis has left out so far.
std::size_t omitted(Impl &impl) {
  return std::ranges::count_if(
      sessionOf(impl).diagnostics,
      [](const Diagnostic &diagnostic) { return diagnostic.omittedRefusal; });
}

void require(bool ok, int line = __builtin_LINE()) {
  if (ok)
    return;
  std::fprintf(stderr, "failed at line %d\n", line);
  std::abort();
}

Diagnostic problem(const char *code, const char *text) {
  Diagnostic result;
  result.severity = DiagnosticSeverity::Error;
  result.code = code;
  result.message = text;
  return result;
}

// What an attempt leaves when its macro is refused for an error it reported.
void refuseIn(Impl &impl) {
  sessionOf(impl).diagnostics.push_back(problem("GTI-TEST", "artefact"));
  auto refusal = problem("GTI-S2124", "no native form");
  refusal.severity = DiagnosticSeverity::Warning;
  refusal.omittedRefusal = true;
  sessionOf(impl).diagnostics.push_back(std::move(refusal));
}

// An attempt that needs a body: the loop completes that body and repeats the
// attempt, or keeps it when nothing new became available.
void attemptIn(SemanticVisitor &visitor) {
  auto &impl = implOf(visitor);
  const auto &context = sessionOf(impl).bodyContext;
  const auto *needed = fault == Fault::RepeatAttempt
                           ? context->unfinishedBodies().front()
                           : finished;
  require(needed && !omitted(impl));
  const auto before = sessionOf(impl).diagnostics.size();
  attempts = 0;
  Attempt attempt = [&] {
    if (++attempts == 1 || fault == Fault::KeepAttempt) {
      refuseIn(impl);
      context->need(*needed);
    }
    return 0;
  };
  (impl.*expose(AttemptKey{}))(attempt);
  if (fault == Fault::RepeatAttempt)
    require(attempts == 2 && !omitted(impl) &&
            sessionOf(impl).diagnostics.size() == before);
  else
    require(omitted(impl) == 1 &&
            sessionOf(impl).diagnostics.size() == before + 2);
}

MirProceduralEvaluation execute(std::shared_ptr<const VerifiedMacroUnit> unit,
                                MirProceduralRequest &request, size_t steps,
                                size_t depth, std::uint64_t, bool *) {
  if (unit->functionName(unit->entry()).ends_with("refuses")) {
    ++refused;
    MirProceduralEvaluation result;
    result.unsupportedProgram = true;
    result.execution.failure = ConstantEvaluationFailure::UnsupportedExpression;
    result.execution.detail = "no native form";
    return result;
  }
  // The second macro call runs in the middle of the same analysis.
  if (analysis && fault == Fault::DropError) {
    auto &errors = sessionOf(implOf(*analysis)).diagnostics;
    dropped += std::erase_if(
        errors, [](const auto &each) { return !each.omittedRefusal; });
  } else if (analysis && (fault == Fault::BorrowOnly ||
                          fault == Fault::BorrowWithStructural)) {
    // Keep the real failed native invocation and its omitted refusal, but
    // replace the explanatory diagnostic's policy as a controlled fault.
    auto &errors = sessionOf(implOf(*analysis)).diagnostics;
    require(omitted(implOf(*analysis)) == 1);
    int marked = 0;
    for (auto &error : errors)
      if (!error.omittedRefusal &&
          error.severity == DiagnosticSeverity::Error) {
        error.code = borrowCode;
        error.phase = DiagnosticPhase::Semantics;
        error.continuation = DiagnosticContinuation::BorrowConstraintOnly;
        ++marked;
      }
    require(marked == 1);
    if (fault == Fault::BorrowWithStructural)
      errors.push_back(problem("GTI-TEST", "structural control"));
  } else if (analysis &&
             (fault == Fault::Refuse || fault == Fault::RefuseAlone)) {
    ++attempts;
    refuseIn(implOf(*analysis));
    if (fault == Fault::RefuseAlone)
      std::erase_if(sessionOf(implOf(*analysis)).diagnostics,
                    [](const auto &each) { return !each.omittedRefusal; });
  } else if (analysis && fault != Fault::None) {
    attemptIn(*analysis);
  }
  bool layout = false;
  return unit->evaluate(request, steps, depth, layout);
}

bool explained(const std::vector<Diagnostic> &errors) {
  return errors.size() == 1 && errors.front().code == "GTI-S2029";
}
bool refusal(const std::vector<Diagnostic> &errors) {
  return errors.size() == 1 && errors.front().code == "GTI-S2124" &&
         errors.front().message.contains("no native form");
}

constexpr const char *passing = R"gti(export module library;
import std.syntax;
export #macro(proc) std::syntax::expr passes(std::syntax::tokens input) {
  return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
}
)gti";
constexpr const char *refusing = R"gti(
class Box<T> { public: mut T v = T(); constexpr Box() {} };
constexpr int broken() { Box<int> b = Box<int>(); return b.v; }
export #macro(proc) std::syntax::expr refuses(std::syntax::tokens input) {
  int n = broken();
  return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
}
)gti";
FrontendResult load(const std::string &library, const std::string &caller,
                    const std::string &main) {
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  const auto stdlib = root / "stdlib";
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("gti-omitted-refusal-" + std::to_string(std::random_device{}()));
  require(std::filesystem::create_directory(directory));
  std::ofstream(directory / "library.gti") << library;
  std::ofstream(directory / "caller.gti")
      << "export module caller;\nimport \"library.gti\";\n" + caller;
  std::ofstream(directory / "main.gti") << main;
  FrontendOptions options;
  options.stopAfter = FrontendPhase::Semantics;
  auto program =
      Frontend(options).analyze(directory / "main.gti", std::nullopt,
                                {stdlib / "prelude.gti"}, {}, {stdlib});
  std::filesystem::remove_all(directory);
  // The caller's body is held back like one of the standard library.
  const auto &graph = program.sourceGraph;
  for (SourceUnitId id = 1; const auto *unit = graph.findUnit(id); ++id)
    if (unit->path.filename() == "caller.gti")
      const_cast<SourceUnit *>(unit)->role = SourceUnitRole::StandardLibrary;
  return program;
}

SemanticVisitor visitorFor(const FrontendResult &program,
                           TrustedBodyAnalysis bodies) {
  return SemanticVisitor(TargetInfo::host(), &program.sourceGraph, false,
                         nullptr, &program.sources, RawPointerAuditMode::Off,
                         false, bodies);
}
} // namespace

GTI_UNIT_TEST_OWN_ENGINE(procedural_omitted_refusal) {
  installProceduralExecutor(execute, nullptr);
  const auto program = load(std::string(passing) + refusing, "",
                            R"gti(import "library.gti";
int main() {
  int first = refuses!({1});
  return passes!({2});
}
)gti");
  require(refused > 0);
  const auto check = [&](Fault injected, TrustedBodyAnalysis bodies,
                         bool comparison = false) {
    auto visitor = visitorFor(program, bodies);
    visitor.setComparisonSupplierRecording(comparison);
    analysis = &visitor;
    fault = injected;
    dropped = 0;
    require(!visitor.check(program.program));
    analysis = nullptr;
    return visitor.errors();
  };
  // The error explains the refusal and is reported alone.
  require(explained(check(Fault::None, TrustedBodyAnalysis::Complete)));
  // An observer of the running analysis does not see the refusal either.
  auto observed = visitorFor(program, TrustedBodyAnalysis::Complete);
  std::vector<Diagnostic> seen;
  fault = Fault::None;
  require(!observed.check(
      program.program,
      [&](std::span<const Diagnostic> each) {
        seen.insert(seen.end(), each.begin(), each.end());
      },
      [] {}));
  require(std::ranges::none_of(
      seen, [](const auto &each) { return each.code == "GTI-S2124"; }));
  // Without it the refusal is reported, so the analysis still fails.
  require(refusal(check(Fault::DropError, TrustedBodyAnalysis::Complete)));
  require(dropped == 1);
  for (const char *code : {"GTI-S2017", "GTI-S2045", "GTI-S2127"}) {
    borrowCode = code;
    const auto ordinary =
        check(Fault::BorrowOnly, TrustedBodyAnalysis::Complete);
    require(ordinary.size() == 1 && ordinary.front().code == code);
    auto marked = check(Fault::BorrowOnly, TrustedBodyAnalysis::Complete, true);
    require(marked.size() == 2);
    // Replay the borrow-only frontend filtering after semantic settlement.
    std::erase_if(marked, [](const Diagnostic &diagnostic) {
      return permitsBorrowComparisonContinuation(diagnostic);
    });
    require(refusal(marked));
    require(marked.front().severity == DiagnosticSeverity::Error &&
            !marked.front().omittedRefusal &&
            marked.front().continuation ==
                DiagnosticContinuation::RequiresStructure);
    const auto structural =
        check(Fault::BorrowWithStructural, TrustedBodyAnalysis::Complete, true);
    require(structural.size() == 2 &&
            std::ranges::none_of(structural, [](const Diagnostic &diagnostic) {
              return diagnostic.code == "GTI-S2124" ||
                     diagnostic.omittedRefusal;
            }));
  }
  fault = Fault::None;
  return 0;
}

GTI_UNIT_TEST_OWN_ENGINE(procedural_omitted_refusal_attempt) {
  installProceduralExecutor(execute, nullptr);
  const auto program =
      load(passing, "",
           "import \"library.gti\";\nint main() { return passes!({2}); }\n");
  finished = dynamic_cast<const FunctionDecl *>(
      program.program.declarations().back().get());
  const auto check = [&](Fault injected) {
    auto visitor = visitorFor(program, TrustedBodyAnalysis::Reachable);
    analysis = &visitor;
    fault = injected;
    const bool valid = visitor.check(program.program);
    analysis = nullptr;
    const auto errors = visitor.errors();
    require(attempts > 0 && valid == errors.empty());
    return errors;
  };
  // A discarded attempt takes its refusal along with its error.
  require(check(Fault::RepeatAttempt).empty());
  // An attempt kept for want of a body keeps both.
  const auto kept = check(Fault::KeepAttempt);
  require(kept.size() == 1 && kept.front().code == "GTI-TEST");

  // The same after the analysis, where a late body completes an instance.
  for (const bool repeat : {true, false}) {
    auto visitor = visitorFor(program, TrustedBodyAnalysis::Reachable);
    fault = Fault::None;
    require(visitor.check(program.program));
    auto &impl = implOf(visitor);
    const auto &context = sessionOf(impl).bodyContext;
    const FunctionDecl *needed = nullptr;
    for (const auto *body : context->unfinishedBodies())
      if (context->pending(body))
        needed = body;
    require(needed);
    if (!repeat)
      impl.lateDemandFailed = true; // no body can be completed any more
    int rounds = 0;
    (void)impl.withLateDemand([&] {
      if (++rounds == 1) {
        refuseIn(impl);
        context->need(*needed);
      }
      return SemanticInstanceAnalysis{};
    });
    require(repeat ? rounds == 2 && !omitted(impl) &&
                         sessionOf(impl).diagnostics.empty()
                   : rounds == 1 && omitted(impl) == 1 &&
                         sessionOf(impl).diagnostics.size() == 2);
    // Reading the diagnostics settles what no end of an analysis did.
    require(visitor.errors().size() == (repeat ? 0 : 1) && !omitted(impl));
  }
  return 0;
}

// Two places analyse a class's static assertions and then erase what they
// reported. A refusal left out there leaves with the error that explained it.
GTI_UNIT_TEST_OWN_ENGINE(procedural_omitted_refusal_assertions) {
  installProceduralExecutor(execute, nullptr);
  const auto program = load(passing, "", R"gti(import "library.gti";
class Guard<T> {
  static_assert(passes!({true}));
public:
  mut T v;
  constexpr Guard(T t) : v(t) {}
};
int main() { Guard<int> guard = Guard<int>(1); return guard.v; }
)gti");
  auto visitor = visitorFor(program, TrustedBodyAnalysis::Complete);
  fault = Fault::None;
  require(visitor.check(program.program));
  auto &impl = implOf(visitor);
  auto &session = sessionOf(impl);
  const ClassDecl *guard = nullptr;
  for (const auto &declaration : program.program.declarations())
    if (const auto *type = dynamic_cast<const ClassDecl *>(declaration.get());
        type && type->name().lexeme == "Guard")
      guard = type;
  require(guard);
  const auto id = visitor.model().findClassType(*guard)->id;

  // Only the outcome of the assertions is wanted.
  session.classAssertionOutcomes.clear();
  analysis = &visitor;
  fault = Fault::Refuse;
  attempts = 0;
  require((impl.*expose(OutcomeKey{}))(id, {SemanticType(SemanticType::Int32)},
                                       {}));
  analysis = nullptr;
  require(attempts == 1 && session.diagnostics.empty());

  // A rejected owner keeps only what its assertions reported.
  (impl.*expose(BeginKey{}))();
  refuseIn(impl);
  (impl.*expose(EndKey{}))(true);
  require(session.diagnostics.empty());
  impl.settleOmittedRefusals();
  require(visitor.errors().empty());
  return 0;
}

GTI_UNIT_TEST_OWN_ENGINE(procedural_omitted_refusal_preamble) {
  installProceduralExecutor(execute, nullptr);
  for (const bool reached : {true, false}) {
    const auto program =
        load(passing, "export int caller() { return passes!({2}); }\n",
             std::string("import \"caller.gti\";\nint main() { return ") +
                 (reached ? "caller()" : "0") + "; }\n");
    require(program.semanticValid);
    for (const Fault injected : {Fault::Refuse, Fault::RefuseAlone}) {
      auto declarations = program.program.declarations();
      declarations.pop_back(); // all but main
      auto builder = visitorFor(program, TrustedBodyAnalysis::Complete);
      analysis = &builder;
      fault = injected;
      attempts = 0;
      const auto preamble = builder.buildPreamble(Program(declarations));
      analysis = nullptr;
      // The body holds its findings back, so the preamble is usable.
      require(preamble && attempts == 1);
      auto visitor = visitorFor(program, TrustedBodyAnalysis::Reachable);
      visitor.adoptPreamble(preamble, declarations.size());
      require(visitor.check(program.program) == !reached);
      const auto &errors = visitor.errors();
      if (!reached) {
        require(errors.empty());
        // Reached after the analysis, the body reports what it held back.
        const FunctionDecl *caller = nullptr;
        for (const auto &declaration : declarations)
          if (const auto *body =
                  dynamic_cast<const FunctionDecl *>(declaration.get());
              body && body->name().lexeme == "caller")
            caller = body;
        require(caller);
        auto &impl = implOf(visitor);
        const FunctionDecl *const roots[] = {caller};
        require(impl.reachPreambleBodies(roots, false) && !omitted(impl) &&
                sessionOf(impl).diagnostics.size() == 1);
        require(injected == Fault::Refuse ? errors.front().code == "GTI-TEST"
                                          : refusal(errors));
      } else if (injected == Fault::Refuse)
        require(errors.size() == 1 && errors.front().code == "GTI-TEST");
      else
        require(refusal(errors));
    }
  }
  return 0;
}
