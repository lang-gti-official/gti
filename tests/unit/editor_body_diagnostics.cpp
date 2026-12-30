// An isolated edited body produces the compiler's diagnostics and can decline a
// query.
#include "gti/frontend.h"
#include "unit_test.h"

#include <iostream>

GTI_UNIT_TEST(editor_body_diagnostics) {
  const std::string prefix =
      "namespace board { struct Cell { int value = 3; int read(int n) { ";
  const std::string suffix =
      "return this.value + n; } }; }\nint main() { return 0; }\n";
  const auto check = [](const std::string &source, bool retain = false) {
    lang::FrontendOptions options;
    options.retainBodyQueryContext = retain;
    return lang::Frontend(options).analyze("editor-body.gti", source);
  };
  const auto original =
      std::make_shared<lang::FrontendResult>(check(prefix + suffix, true));
  const auto query = lang::EditorBodyDiagnostics::takeFrom(original);
  if (!query) {
    std::cerr << "Expected a verified baseline for the class method.\n";
    return 1;
  }
  for (const std::string initializer :
       {"int sample = true; ", "int sample = 42; ", ""}) {
    const auto source = prefix + initializer + suffix;
    const auto answer = query->check(source);
    const auto full = check(source);
    if (!answer || *answer != full.diagnostics ||
        (initializer == "int sample = true; " && answer->empty())) {
      std::cerr << "Body diagnostics differ from the complete frontend for "
                << initializer << '\n';
      return 1;
    }
  }
  // Recovery can discard a malformed return. A later body edit owns the
  // resulting function-name diagnostic only when the whole set is reproduced.
  const auto broken =
      prefix +
      "return (this.value + n) = n; } }; }\nint main() { return 0; }\n";
  lang::FrontendOptions recovery;
  recovery.analyzeRecoveredProgram = true;
  auto observed =
      lang::Frontend(recovery).analyze("editor-body.gti", broken).diagnostics;
  if (observed.size() != 2 ||
      !query->reproducesRecovery(broken, observed, nullptr)) {
    std::cerr << "Expected to account for the parse and recovered body "
                 "diagnostics.\n";
    return 1;
  }
  observed.push_back(observed.back());
  if (query->reproducesRecovery(broken, observed, nullptr)) {
    std::cerr << "An additional diagnostic requires the complete check.\n";
    return 1;
  }
  // The field is before the method, so its spelling repair and related
  // declaration must agree with the full frontend, including exact ranges.
  const auto typo =
      prefix + "return this.valu + n; } }; }\nint main() { return 0; }\n";
  const auto field = query->check(typo);
  if (!field || field->empty() || field->front().related.empty() ||
      field->front().fixes.empty() || *field != check(typo).diagnostics) {
    std::cerr << "Field repair lost its checked declaration.\n";
    return 1;
  }
  const auto late = [](std::string name) {
    return "struct Cell { int read() { return this." + name +
           "; } int value = 3; }; int main() { return 0; }";
  };
  auto later = lang::EditorBodyDiagnostics::takeFrom(
      std::make_shared<lang::FrontendResult>(check(late("value"), true)));
  if (!later || later->check(late("valu"))) {
    std::cerr << "A later field's retained location could have shifted.\n";
    return 1;
  }
  // The other body's primary error shifts, as does the overload set
  // between the two bodies. Its retained candidate locations are stale.
  const auto unresolved = [](std::string expression) {
    return "int first() { return " + expression +
           "; } int apply(int i) { return i; } int apply(bool b) { return 1; } "
           "int main() { return apply(); }";
  };
  auto failed =
      std::make_shared<lang::FrontendResult>(check(unresolved("0"), true));
  auto recheck = lang::EditorBodyDiagnostics::takeFrom(failed);
  if (!recheck || failed->diagnostics.size() != 1 ||
      failed->diagnostics.front().related.empty() ||
      recheck->check(unresolved("0")) != failed->diagnostics) {
    std::cerr << "Expected a retained overload error with candidates.\n";
    return 1;
  }
  if (recheck->check(unresolved("10 + 2"))) {
    std::cerr << "Candidate declarations can move between two functions.\n";
    return 1;
  }
  std::atomic<bool> cancelled{true};
  if (query->check(prefix + "int sample = 1; " + suffix, &cancelled) ||
      query->check(prefix + "int sample = ; " + suffix) ||
      query->check(prefix + "int sample = 1; " + suffix +
                   "int extra() { return 2; }\n")) {
    std::cerr << "A cancelled, malformed or multi-declaration edit requires "
                 "the full frontend.\n";
    return 1;
  }
  // The early borrow answer comes from the earlier borrow checker. Where the
  // lifetime check decides, there is none, for an error and for its absence.
  // What does not concern borrows is still answered early.
  const std::string before = "int edited() { mut int n = 1; mut int& a = n; "
                             "mut int& b = a; ";
  const std::string valid =
      before + "b = 2; a = 3; return 0; } int main() { return 0; }";
  for (const bool native : {false, true}) {
    lang::FrontendOptions options;
    options.borrowCheck = {.enforce = native};
    options.retainBodyQueryContext = true;
    const auto baseline = lang::EditorBodyDiagnostics::takeFrom(
        std::make_shared<lang::FrontendResult>(
            lang::Frontend(options).analyze("editor-body.gti", valid)));
    if (!baseline) {
      std::cerr << "Expected a baseline from either borrow checker.\n";
      return 1;
    }
    bool proof = false;
    const auto refused = baseline->check(
        before + "a = 3; b = 2; return 0; } int main() { return 0; }", nullptr,
        &proof);
    if (refused.has_value() == native || proof == native ||
        (refused && refused->empty())) {
      std::cerr << "The wrong checker answered for a refused edit.\n";
      return 1;
    }
    const auto accepted = baseline->check(
        before + "b = 2; a = 4; return 0; } int main() { return 0; }", nullptr,
        &proof);
    if (accepted.has_value() == native || proof == native) {
      std::cerr << "The wrong checker answered for a valid edit.\n";
      return 1;
    }
    const auto typed = baseline->check(
        before + "b = 2; a = missing; return 0; } int main() { return 0; }",
        nullptr, &proof);
    if (!typed || typed->empty()) {
      std::cerr << "A type error needs no borrow checker.\n";
      return 1;
    }
  }
  return 0;
}
