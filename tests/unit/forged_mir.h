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
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gti_test {

enum class ForgedGate {
  Structure, // The verifier of its structure refuses the program.
  Lifetimes, // The lifetime check does not accept it.
  Backend,   // No code is made from it.
  NoEffect,  // All accept it, and it is compiled to the very same code. A slot
             // that no instruction uses does not count.
  Effect,    // All accept it, and its code is another.
  Unchanged, // The test changed nothing.
  NoControl, // The unchanged program is not accepted or not compiled.
};

[[nodiscard]] inline std::string_view nameOf(ForgedGate gate) {
  constexpr std::array<std::string_view, 7> names{
      "structure", "lifetimes",   "backend",   "no effect",
      "EFFECT",    "NOT CHANGED", "NO CONTROL"};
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
    control = true;
  }

  [[nodiscard]] ForgedGate gate(const lang::MirProgram &forged) {
    if (!lang::verifyMirProgram(forged).valid())
      return ForgedGate::Structure;
    if (!control)
      return ForgedGate::NoControl;
    if (!judged(forged))
      return ForgedGate::Lifetimes;
    // An empty set of roots stands for the whole program, as it is built.
    auto roots = changedBodies(forged);
    std::vector<Roots> programs;
    if (!roots.empty())
      programs.push_back(std::move(roots));
    else if (built.mir.functionInstances() == forged.functionInstances() &&
             !sharedPartsChanged(forged))
      return ForgedGate::Unchanged;
    if (programs.empty() || sharedPartsChanged(forged))
      programs.emplace_back();
    try {
      if (!real)
        real = lowered(built.mir);
    } catch (const std::exception &error) {
      std::cerr << "control: " << error.what() << '\n';
      return ForgedGate::NoControl;
    }
    std::unique_ptr<Lowered> changed;
    try {
      changed = lowered(forged);
    } catch (const std::exception &) {
      return ForgedGate::Backend;
    }
    for (const auto &chosen : programs)
      if (const auto gate = compare(*changed, chosen);
          gate != ForgedGate::NoEffect)
        return gate;
    return ForgedGate::NoEffect;
  }

private:
  using Roots = std::set<std::pair<lang::MirBodyKind, std::size_t>>;

  // Without optimization and with all of it. The lowered program stays valid
  // as long as the optimized one.
  struct Lowered {
    std::array<std::optional<lang::OptimizedProgram>, 2> optimized;
    std::array<std::optional<lang::LoweredProgram>, 2> programs;
  };

  [[nodiscard]] ForgedGate compare(const Lowered &changed, const Roots &roots) {
    if (!codes.contains(roots))
      try {
        codes[roots] = compiled(*real, roots);
      } catch (const std::exception &error) {
        std::cerr << "control: " << error.what() << '\n';
        return ForgedGate::NoControl;
      }
    std::array<std::string, 2> now;
    try {
      now = compiled(changed, roots);
    } catch (const std::exception &) {
      return ForgedGate::Backend;
    }
    auto before = codes[roots];
    if (now == before)
      return ForgedGate::NoEffect;
    for (auto *text : {&before[0], &before[1], &now[0], &now[1]})
      *text = withoutUnusedSlots(*text);
    if (now == before)
      return ForgedGate::NoEffect;
    showFirstDifference(before, now);
    return ForgedGate::Effect;
  }

  // What belongs to no function: classes, storage and the module's own code.
  [[nodiscard]] bool sharedPartsChanged(const lang::MirProgram &forged) const {
    return !(built.mir.classInstances() == forged.classInstances()) ||
           !(built.mir.threadLocalStorage() == forged.threadLocalStorage()) ||
           !(built.mir.programInitializationPlan() ==
             forged.programInitializationPlan()) ||
           !(*lang::findMirBody(built.mir,
                                {.kind = lang::MirBodyKind::Module}) ==
             *lang::findMirBody(forged, {.kind = lang::MirBodyKind::Module}));
  }

  // The bodies that were changed, and those that call one whose record was.
  // The backend leaves out what nothing reaches, so each has to be a root.
  [[nodiscard]] Roots changedBodies(const lang::MirProgram &forged) const {
    Roots changed;
    const auto compare = [&](lang::MirBodyKind kind, const auto &before,
                             const auto &after) {
      for (std::size_t index = 0; index < before.size(); ++index)
        if (!(before[index] == after.at(index)))
          changed.emplace(kind, before[index].id);
    };
    compare(lang::MirBodyKind::Function, built.mir.functionInstances(),
            forged.functionInstances());
    compare(lang::MirBodyKind::Constructor, built.mir.constructorInstances(),
            forged.constructorInstances());
    compare(lang::MirBodyKind::Destructor, built.mir.destructorInstances(),
            forged.destructorInstances());
    compare(lang::MirBodyKind::Lambda, built.mir.lambdaInstances(),
            forged.lambdaInstances());
    auto roots = changed;
    for (const auto address : lang::enumerateMirBodyAddresses(forged)) {
      const auto calls = [&](lang::MirBodyKind kind, const auto &target) {
        return target && changed.contains({kind, *target});
      };
      for (const auto &block : lang::findMirBody(forged, address)->blocks)
        for (const auto &one : block.instructions)
          if (calls(lang::MirBodyKind::Function, one.functionTarget) ||
              calls(lang::MirBodyKind::Constructor, one.constructorTarget) ||
              calls(lang::MirBodyKind::Lambda, one.lambdaTarget))
            roots.emplace(address.kind, address.owner);
    }
    // A member without a body has no code. Its callers have.
    std::erase_if(roots, [&](const auto &root) {
      const auto *function = root.first == lang::MirBodyKind::Function
                                 ? forged.findFunctionInstance(root.second)
                                 : nullptr;
      return function &&
             (function->pureVirtual ||
              function->definitionKind != lang::MirDefinitionKind::Source);
    });
    return roots;
  }

  [[nodiscard]] bool judged(const lang::MirProgram &mir) {
    const auto report = lang::checkRegions(built.hir, mir, schemes);
    return !report.bodies.empty() &&
           std::ranges::all_of(report.bodies, [](const auto &body) {
             return body.verdict == lang::RegionVerdict::Accepted;
           });
  }

  [[nodiscard]] std::unique_ptr<Lowered>
  lowered(const lang::MirProgram &mir) const {
    auto result = std::make_unique<Lowered>();
    const auto source = needingNoProof(mir);
    for (const std::size_t index : {0, 1}) {
      auto &optimized = result->optimized[index];
      optimized.emplace(lang::OptimizationPipeline().run(
          {.hir = built.hir,
           .mir = source,
           .level = index == 0 ? lang::OptimizationLevel::O0
                               : lang::OptimizationLevel::O3,
           .target = built.mir.target()}));
      if (!optimized->valid())
        throw std::logic_error("the optimizer refused it");
      auto program = lang::LoweredProgramBuilder().build(
          built.program, built.semantics, built.hir, optimized->sourceMir(),
          optimized->mir, optimized->report.transformations,
          built.mir.target());
      if (!program.valid())
        throw std::logic_error(program.issues.empty()
                                   ? "not lowered"
                                   : program.issues.front().detail);
      result->programs[index] = std::move(*program.program);
    }
    return result;
  }

  // The text of the code of the roots and of all that they reach.
  [[nodiscard]] std::array<std::string, 2> compiled(const Lowered &lowered,
                                                    const Roots &roots) const {
    std::array<std::string, 2> result;
    for (const std::size_t index : {0, 1}) {
      lang::LlvmBaseDefinitions base;
      lang::LlvmReplacement all;
      all.base = &base;
      all.bodies = roots;
      all.baseRunsTasks = !built.mir.threadTaskAdapters().empty();
      for (const auto &root : roots)
        base.bodies.emplace(root, "base." + std::to_string(base.bodies.size()));
      // The storage of the whole program stands in the other module.
      const auto stored = [&](lang::SymbolId symbol) {
        const auto id = std::to_string(symbol);
        all.storage.emplace(symbol, symbol);
        base.state.insert("__gti_native_v1_g" + id);
        for (const auto *part : {"value", "state", "registration"})
          base.state.insert("__gti_native_tls_" + id + "_" + part);
      };
      for (const auto &step : built.mir.programInitializationPlan().steps)
        stored(step.symbol);
      for (const auto &one : built.mir.threadLocalStorage())
        stored(one.symbol);
      for (const auto *name :
           {"__gti_native_cleanup_record_v1",
            "__gti_native_cleanup_artifact_v1",
            "__gti_native_managed_worker_v1", "__gti_native_worker_abandon_v1",
            "__gti_native_v1_async_report"})
        base.state.insert(name);
      lang::LlvmBackendOptions options;
      options.textualIr = true;
      if (!roots.empty())
        options.replacement = &all;
      result[index] =
          lang::LlvmBackend(options)
              .generate(lang::LoweredProgram(*lowered.programs[index]))
              .contents;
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
    // Visits each `%7`, and a `7:` at the start of a line, with the position,
    // the length and the digits. By hand, since the text has megabytes.
    const auto numbersOf = [](const std::string &line, auto visit) {
      const auto digits = [&](std::size_t from) {
        auto end = from;
        while (end < line.size() && line[end] >= '0' && line[end] <= '9')
          ++end;
        return end;
      };
      if (const auto end = digits(0); end != 0 && line[end] == ':')
        visit(std::size_t{0}, end + 1, line.substr(0, end));
      for (auto at = line.find('%'); at != std::string::npos;
           at = line.find('%', at + 1))
        if (const auto end = digits(at + 1); end != at + 1)
          visit(at, end - at, line.substr(at + 1, end - at - 1));
    };
    std::map<std::string, std::size_t> uses;
    for (const auto &line : function)
      numbersOf(line, [&](auto, auto, const auto &id) { ++uses[id]; });
    std::map<std::string, std::size_t> names;
    std::string result;
    for (const auto &line : function) {
      bool unused = false;
      if (line.find(" = alloca ") != std::string::npos)
        numbersOf(line, [&](std::size_t at, auto, const auto &id) {
          unused = unused || (at == 2 && uses[id] == 1);
        });
      if (unused)
        continue;
      std::size_t from = 0;
      numbersOf(line, [&](std::size_t at, std::size_t length, const auto &id) {
        result.append(line, from, at - from);
        result +=
            '%' + std::to_string(names.emplace(id, names.size()).first->second);
        from = at + length;
      });
      result.append(line, from);
      result += '\n';
    }
    return result;
  }

  [[nodiscard]] static bool accepted(const lang::FrontendResult &result) {
    return result.hirValid && result.failureMetadataValid && result.mirValid;
  }

  static void showFirstDifference(const std::array<std::string, 2> &code,
                                  const std::array<std::string, 2> &now) {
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
  std::unique_ptr<Lowered> real;
  std::map<Roots, std::array<std::string, 2>> codes;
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
  return gate != ForgedGate::Effect && gate != ForgedGate::Unchanged &&
         gate != ForgedGate::NoControl;
}

// Whether any operand or place of the body names the loan. The code stores a
// loan's address into a slot, and only these can read it.
[[nodiscard]] inline bool namesLoan(const lang::MirBody &body,
                                    lang::MirLoanId loan) {
  const auto named = [&](const lang::MirOperand &operand) {
    return operand.loan == loan;
  };
  const auto any = [&](const std::vector<lang::MirOperand> &operands) {
    return std::ranges::any_of(operands, named);
  };
  if (std::ranges::any_of(body.places, [&](const lang::MirPlace &place) {
        return place.root == lang::MirPlaceRootKind::Loan && place.loan == loan;
      }))
    return true;
  for (const auto &block : body.blocks) {
    for (const auto &instruction : block.instructions)
      if (!instruction.tombstone &&
          (any(instruction.operands) ||
           (instruction.receiver && named(*instruction.receiver))))
        return true;
    const auto &end = block.terminator;
    if ((end.value && named(*end.value)) || any(end.targetArguments) ||
        any(end.elseArguments) || end.returnLoan == loan)
      return true;
    for (const auto &target : end.switchTargets)
      if (any(target.arguments))
        return true;
  }
  return false;
}

// Whether the program is refused for a loan that is used and not made.
[[nodiscard]] inline bool refusedAsUnmade(const lang::MirProgram &forged) {
  const auto report = lang::verifyMirProgram(forged);
  return std::ranges::any_of(report.errors, [](const auto &error) {
    return error.message.find("is not made by exactly one instruction") !=
           std::string::npos;
  });
}

// Takes the loan from a call that makes a task. While nothing names the loan,
// the program can be accepted, since nothing can read the slot of its address.
// Compared by hand for the five accepted calls of these tests, without
// optimization: one `store ptr <task>, ptr <slot>` is missing, no instruction
// loaded from that slot, and the frame is 8 bytes smaller, so that later
// offsets differ. As soon as an operand names the loan, it must be refused.
[[nodiscard]] inline bool unmadeTaskLoanIsSafe(lang::MirProgram &forged,
                                               lang::MirBody &body,
                                               lang::MirInstruction &call) {
  const auto loan = *call.loan;
  call.loan.reset();
  if (namesLoan(body, loan))
    return refusedAsUnmade(forged);
  for (auto &block : body.blocks)
    for (auto &instruction : block.instructions)
      for (auto &operand : instruction.operands)
        if (!instruction.tombstone && call.result &&
            operand.value == *call.result) {
          operand.loan = loan;
          return refusedAsUnmade(forged);
        }
  return false;
}
} // namespace gti_test
