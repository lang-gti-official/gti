// What stops a program whose MIR was changed by hand. Before, one walk over the
// loans refused nearly all of them. Now the lifetime check judges the code, and
// most records of a loan have no reader, so a changed one can be without any
// effect. What no test may allow is a change that is accepted and has one.
#pragma once

#include "../llvm_backend_test_support.h"
#include "../mir_proof_mark.h"
#include "gti/frontend.h"
#include "gti/mir_verifier.h"
#include "gti/region_check.h"
#include "gti/semantic_analyzer.h"

#include <algorithm>
#include <array>
#include <exception>
#include <iostream>
#include <map>
#include <memory>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace gti_test {

enum class ForgedGate {
  Structure, // The verifier of its structure refuses the program.
  Lifetimes, // The lifetime check does not accept it.
  Backend,   // No code is made from it.
  NoEffect,  // All accept it, and it is compiled to the very same code. A slot
             // that no instruction uses does not count.
  Effect,    // All accept it, and its code is another.
  NoControl, // The unchanged program is not accepted or not compiled.
};

[[nodiscard]] inline std::string_view nameOf(ForgedGate gate) {
  constexpr std::array<std::string_view, 6> names{
      "structure", "lifetimes", "backend", "no effect", "EFFECT", "NO CONTROL"};
  return names[static_cast<std::size_t>(gate)];
}

class ForgedMir {
public:
  explicit ForgedMir(const lang::FrontendResult &built)
      : built(built), schemes(built.mir.target(), &built.sourceGraph, false,
                              nullptr, &built.sources) {
    if (!accepted(built) || !schemes.check(built.program) ||
        !lang::verifyMirProgram(built.mir).valid() || !judged(built.mir))
      return;
    try {
      code = compiled(built.mir);
      control = true;
    } catch (const std::exception &error) {
      std::cerr << "control: " << error.what() << '\n';
    }
  }

  [[nodiscard]] ForgedGate gate(const lang::MirProgram &forged) {
    if (!lang::verifyMirProgram(forged).valid())
      return ForgedGate::Structure;
    if (!control)
      return ForgedGate::NoControl;
    if (!judged(forged))
      return ForgedGate::Lifetimes;
    try {
      const auto now = compiled(forged);
      if (now == code)
        return ForgedGate::NoEffect;
      showFirstDifference(now);
      return ForgedGate::Effect;
    } catch (const std::exception &) {
      return ForgedGate::Backend;
    }
  }

private:
  [[nodiscard]] bool judged(const lang::MirProgram &mir) {
    const auto report = lang::checkRegions(built.hir, mir, schemes);
    return !report.bodies.empty() &&
           std::ranges::all_of(report.bodies, [](const auto &body) {
             return body.verdict == lang::RegionVerdict::Accepted;
           });
  }

  // Without optimization and with all of it, as text.
  [[nodiscard]] std::array<std::string, 2>
  compiled(const lang::MirProgram &mir) const {
    std::array<std::string, 2> result;
    const auto source = needingNoProof(mir);
    for (const auto level :
         {lang::OptimizationLevel::O0, lang::OptimizationLevel::O3}) {
      const auto optimized = lang::OptimizationPipeline().run(
          {.hir = built.hir, .mir = source, .level = level});
      if (!optimized.valid())
        throw std::logic_error("the optimizer refused it");
      auto lowered = lang::LoweredProgramBuilder().build(
          built.program, built.semantics, built.hir, optimized.sourceMir(),
          optimized.mir, optimized.report.transformations, built.mir.target());
      if (!lowered.valid())
        throw std::logic_error(lowered.issues.empty()
                                   ? "not lowered"
                                   : lowered.issues.front().detail);
      lang::LlvmBackendOptions options;
      options.textualIr = true;
      result[level != lang::OptimizationLevel::O0] =
          lang::LlvmBackend(options)
              .generate(std::move(*lowered.program))
              .contents;
      result[level != lang::OptimizationLevel::O0] =
          withoutUnusedSlots(result[level != lang::OptimizationLevel::O0]);
    }
    return result;
  }

  // Each loan can have a slot for its address. One more loan that nobody uses
  // adds a slot and shifts the numbers of all later values.
  [[nodiscard]] static std::string withoutUnusedSlots(const std::string &ir) {
    std::istringstream input(ir);
    std::string result, line;
    std::vector<std::string> function;
    bool inside = false;
    while (std::getline(input, line)) {
      inside = inside || line.starts_with("define ");
      if (!inside) {
        result += line + '\n';
        continue;
      }
      function.push_back(line);
      if (line != "}")
        continue;
      result += renumbered(function);
      function.clear();
      inside = false;
    }
    for (const auto &rest : function)
      result += rest + '\n';
    return result;
  }

  [[nodiscard]] static std::string
  renumbered(const std::vector<std::string> &function) {
    static const std::regex number(R"(%(\d+)|^(\d+):)");
    const auto numbersOf = [](const std::string &line, auto visit) {
      for (std::sregex_iterator at(line.begin(), line.end(), number), end;
           at != end; ++at)
        visit(*at, (*at)[1].matched ? (*at)[1].str() : (*at)[2].str());
    };
    std::map<std::string, std::size_t> uses;
    for (const auto &line : function)
      numbersOf(line, [&](const auto &, const auto &id) { ++uses[id]; });
    std::map<std::string, std::size_t> names;
    std::string result;
    for (const auto &line : function) {
      bool unused = false;
      if (line.find(" = alloca ") != std::string::npos)
        numbersOf(line, [&](const auto &match, const auto &id) {
          unused = unused || (match.position() == 2 && uses[id] == 1);
        });
      if (unused)
        continue;
      std::size_t from = 0;
      numbersOf(line, [&](const auto &match, const auto &id) {
        const auto at = static_cast<std::size_t>(match.position());
        result.append(line, from, at - from);
        result +=
            '%' + std::to_string(names.emplace(id, names.size()).first->second);
        from = at + static_cast<std::size_t>(match.length());
      });
      result.append(line, from);
      result += '\n';
    }
    return result;
  }

  [[nodiscard]] static bool accepted(const lang::FrontendResult &result) {
    return result.hirValid && result.failureMetadataValid && result.mirValid;
  }

  void showFirstDifference(const std::array<std::string, 2> &now) const {
    for (std::size_t level = 0; level < code.size(); ++level) {
      std::istringstream real(code[level]), forged(now[level]);
      std::string one, other;
      for (bool more = true; more;) {
        const bool first = static_cast<bool>(std::getline(real, one));
        const bool second = static_cast<bool>(std::getline(forged, other));
        more = first && second;
        if (first != second || (more && one != other)) {
          std::cerr << "  real:   " << (first ? one : "<end>")
                    << "\n  forged: " << (second ? other : "<end>") << '\n';
          break;
        }
      }
    }
  }

  const lang::FrontendResult &built;
  lang::SemanticVisitor schemes;
  std::array<std::string, 2> code;
  bool control = false;
};

// Whether the change cannot do harm: something refuses the program, or it
// compiles to the code of the program that was accepted.
[[nodiscard]] inline bool
refusedOrWithoutEffect(const lang::FrontendResult &built,
                       const lang::MirProgram &forged,
                       std::string_view what = {}) {
  static std::unique_ptr<ForgedMir> last;
  static std::size_t known = 0;
  static const lang::FrontendResult *from = nullptr;
  if (!last || from != &built || known != built.mir.semanticSnapshot()) {
    last = std::make_unique<ForgedMir>(built);
    from = &built;
    known = built.mir.semanticSnapshot();
  }
  const auto gate = last->gate(forged);
  std::cerr << "forged: " << nameOf(gate) << ' ' << what << '\n';
  return gate != ForgedGate::Effect && gate != ForgedGate::NoControl;
}
} // namespace gti_test
