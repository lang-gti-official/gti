// A constant whose code was missing when it was asked for is no refusal of the
// lifetime check: the question is repeated with the code (RFC 0021).
#include "../../src/compiler/semantic_analyzer_impl.h"
#include "gti/frontend.h"
#include "gti/region_check.h"
#include "gti/semantic_analyzer.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <utility>

namespace {
using namespace lang;

// An explicit instantiation may name private members.
struct ImplKey {};
struct SessionKey {};
template <typename Key, auto Member> struct Expose {
  friend auto expose(Key) { return Member; }
};
auto expose(ImplKey);
auto expose(SessionKey);
template struct Expose<ImplKey, &SemanticVisitor::impl>;
auto &implOf(SemanticVisitor &visitor) { return *(visitor.*expose(ImplKey{})); }
using Impl = std::remove_reference_t<decltype(implOf(
    std::declval<SemanticVisitor &>()))>;
template struct Expose<SessionKey, &Impl::requestSession>;
auto &sessionOf(SemanticVisitor &visitor) {
  return implOf(visitor).*expose(SessionKey{});
}

const auto standard =
    std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
    "stdlib";

// Only the query for what `pass` returns runs the code of the concept. It asks
// twice, and `changed` changes the list while the result is in use.
std::string source(bool changed) {
  return std::string(R"gti(import std.iterator;
import std.list;
int main() {
  mut std::list<int> list = {2, 4};
  auto first = pass(list.begin());
  auto second = pass(list.begin());
  )gti") +
         (changed ? "list.clear();\n" : "") +
         R"gti(
  int sum = *first + *second;
  list.clear();
  return sum - 4;
}
Iterator pass<Iterator>(mut Iterator first) {
  if constexpr (std::input_iterator<Iterator>) {
    return std::move(first);
  } else {
    return std::move(first);
  }
}
)gti";
}

struct Files {
  std::filesystem::path directory;
  Files() {
    directory =
        std::filesystem::temp_directory_path() /
        ("gti-missing-bodies-" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(directory);
  }
  ~Files() {
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
  }
  FrontendResult analyze(FrontendOptions options, bool changed) const {
    std::ofstream(directory / "main.gti") << source(changed);
    options.stopAfter = FrontendPhase::Mir;
    return Frontend(options).analyze(directory / "main.gti", std::nullopt,
                                     {standard / "prelude.gti"}, {},
                                     {standard});
  }
};

int failures = 0;
void expect(bool ok, const std::string &what,
            const std::vector<Diagnostic> &diagnostics = {}) {
  if (ok)
    return;
  ++failures;
  std::cerr << "FAIL: " << what << '\n';
  for (const auto &diagnostic : diagnostics)
    std::cerr << "  " << diagnostic.code << " line " << diagnostic.primary.line
              << ": " << diagnostic.message << '\n';
}

SemanticVisitor visitorFor(const FrontendResult &program,
                           TrustedBodyAnalysis bodies, bool native) {
  SemanticVisitor visitor(TargetInfo::host(), &program.sourceGraph, false,
                          nullptr, &program.sources, RawPointerAuditMode::Off,
                          false, bodies);
  visitor.setNativeBorrowCheck(native);
  return visitor;
}

// The answer that the analysis kept about `pass`: what its result borrows. Two
// analyses number the fields differently, so they are numbered anew.
std::string answerOf(SemanticVisitor &visitor, const FrontendResult &program) {
  const auto &queries = sessionOf(visitor).completeReturnQueries;
  const auto *pass = dynamic_cast<const FunctionDecl *>(
      program.program.declarations().back().get());
  const auto *info = pass ? visitor.model().findFunction(*pass) : nullptr;
  if (!queries || !info)
    return {};
  std::string text;
  std::vector<SymbolId> seen;
  const auto fields = [&](const std::vector<SymbolId> &ids) {
    for (const SymbolId id : ids) {
      const auto found = std::ranges::find(seen, id);
      text += '.' + std::to_string(found - seen.begin());
      if (found == seen.end())
        seen.push_back(id);
    }
  };
  for (const auto &[key, entry] : queries->entries) {
    if (key.declaration != info->id || !entry || !entry->result)
      continue;
    text += std::to_string(entry->result->possibleAlternatives.size());
    for (const auto &origin : entry->result->dependencies) {
      text += " result";
      fields(origin.resultFields);
      text += " = " + std::to_string(static_cast<int>(origin.origin)) + ':' +
              std::to_string(origin.parameter) + ':' +
              std::to_string(static_cast<int>(origin.access));
      fields(origin.sourceFields);
    }
    text += '\n';
  }
  return text;
}
} // namespace

GTI_UNIT_TEST(region_constants_missing_body_repeats_query) {
  const Files files;
  const auto program = files.analyze({}, false);
  expect(program.semanticValid, "the program is valid", program.diagnostics);
  auto prefix = program.program.declarations();
  prefix.resize(prefix.size() - 2); // `main` and `pass`
  for (const bool native : {false, true}) {
    const std::string mode = native ? "enforcing: " : "default: ";
    auto cold = visitorFor(program, TrustedBodyAnalysis::Complete, native);
    expect(cold.check(program.program), mode + "cold", cold.errors());
    const auto answer = answerOf(cold, program);
    expect(answer.contains(" result."), mode + "no cold answer: " + answer);

    auto builder = visitorFor(program, TrustedBodyAnalysis::Complete, native);
    const auto preamble = builder.buildPreamble(Program(prefix));
    expect(preamble != nullptr, mode + "no preamble", builder.errors());
    auto warm = visitorFor(program, TrustedBodyAnalysis::Reachable, native);
    warm.adoptPreamble(preamble, prefix.size());
    expect(warm.check(program.program), mode + "adopted", warm.errors());
    // The first try leaves nothing: no message, refusal, need or open query,
    // and the answer that is kept is the one with the body.
    expect(warm.errors().empty(), mode + "a message is left", warm.errors());
    const auto &session = sessionOf(warm);
    expect(session.bodyContext->needSerial() != 0,
           mode + "no body was missing, so this shows nothing");
    expect(session.stagedConstants->refusals.empty(),
           mode + "a refusal is left");
    expect(warm.unmetBodyDemands().empty(), mode + "a need is left");
    expect(session.completeReturnQueries &&
               session.completeReturnQueries->depth == 0,
           mode + "a query is still open");
    expect(answerOf(warm, program) == answer,
           mode + "another answer with an adopted preamble than " + answer);
  }
  return failures;
}

GTI_UNIT_TEST(region_constants_missing_body_preamble) {
  const Files files;
  for (const bool native : {false, true}) {
    FrontendOptions options;
    options.borrowCheck = {};
    options.borrowCheck.enforce = native;
    options.trustedBodies = TrustedBodyAnalysis::Reachable;
    options.cache = std::make_shared<FrontendCache>();
    options.preambleCache = std::make_shared<SemanticPreambleCache>();
    // As an editor does it: right, wrong, and right again.
    for (const bool changed : {false, true, false}) {
      const auto result = files.analyze(options, changed);
      const bool refused = std::ranges::any_of(
          result.diagnostics, [](const Diagnostic &diagnostic) {
            return diagnostic.code == "GTI-S2017";
          });
      const bool other = std::ranges::any_of(
          result.diagnostics, [](const Diagnostic &diagnostic) {
            return diagnostic.severity == DiagnosticSeverity::Error &&
                   diagnostic.code != "GTI-S2017";
          });
      expect(result.semanticValid == !changed && refused == changed && !other,
             std::string(native ? "enforcing" : "default") +
                 (changed ? ", wrong" : ", right"),
             result.diagnostics);
    }
    expect(options.preambleCache->stats().hits != 0, "no preamble was adopted");
  }
  return failures;
}

// If the repeat does not get the body either, the refusal is reported. It is
// neither dropped nor asked for again without end.
GTI_UNIT_TEST(region_constants_missing_body_stays) {
  const Files files;
  FrontendOptions options;
  options.borrowCheck = {};
  options.borrowCheck.enforce = true;
  options.trustedBodies = TrustedBodyAnalysis::Reachable;
  options.cache = std::make_shared<FrontendCache>();
  options.preambleCache = std::make_shared<SemanticPreambleCache>();
  options.deferPreambleBuild = true;
  const auto first = files.analyze(options, false);
  expect(first.semanticValid && first.deferredPreambleBuild, "no preamble",
         first.diagnostics);
  if (failures != 0)
    return failures;
  const auto preamble = first.deferredPreambleBuild->run({}, nullptr);
  options.deferPreambleBuild = false;
  FrontendWorkMetrics metrics;
  options.workMetrics = &metrics;
  const auto rounds = [&] {
    return std::exchange(metrics.semanticDemandRounds, 0);
  };
  expect(files.analyze(options, false).semanticValid && rounds() == 0,
         "the query did not complete the body itself");
  // From now on nothing can complete this body.
  auto &session = (*preamble->state).*expose(SessionKey{});
  expect(std::erase_if(session.preambleBodies,
                       [](const auto &body) {
                         return body.first->name().lexeme ==
                                "readable_dereference_declaration";
                       }) == 1,
         "the library has no such function");
  const auto last = files.analyze(options, false);
  const auto errors =
      std::ranges::count_if(last.diagnostics, [](const Diagnostic &diagnostic) {
        return diagnostic.severity == DiagnosticSeverity::Error;
      });
  const auto repeats = rounds();
  expect(!last.semanticValid && errors == 1 &&
             last.diagnostics.front().code == "GTI-S2145" && repeats == 1,
         "a refusal without its body, after " + std::to_string(repeats) +
             " repeats",
         last.diagnostics);
  return failures;
}

// The refusal says which body it lacked, so that the request can be repeated
// with it.
GTI_UNIT_TEST(region_constants_missing_body_is_named) {
  const Files files;
  const auto program = files.analyze({}, false);
  expect(program.semanticValid, "the program is valid", program.diagnostics);
  auto prefix = program.program.declarations();
  prefix.resize(prefix.size() - 2); // `main` and `pass`
  auto builder = visitorFor(program, TrustedBodyAnalysis::Complete, true);
  const auto preamble = builder.buildPreamble(Program(prefix));
  expect(preamble != nullptr, "no preamble", builder.errors());
  if (failures != 0)
    return failures;
  const std::string name = "readable_dereference_declaration";
  auto &session = (*preamble->state).*expose(SessionKey{});
  expect(std::erase_if(session.preambleBodies,
                       [&](const auto &body) {
                         return body.first->name().lexeme == name;
                       }) == 1,
         "the library has no such function");
  auto warm = visitorFor(program, TrustedBodyAnalysis::Reachable, true);
  warm.adoptPreamble(preamble, prefix.size());
  (void)warm.check(program.program);
  const auto missing = warm.bodiesMissingInConstants();
  expect(std::ranges::any_of(missing,
                             [&](const FunctionDecl *body) {
                               return body->name().lexeme == name;
                             }),
         "the refusal names " + std::to_string(missing.size()) +
             " other bodies");
  return failures;
}
