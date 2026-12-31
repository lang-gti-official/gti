// Forges one fact that the compiler hands to the borrow check (RFC 0021), and
// asks for the reason that the check gives then.
#pragma once

#include "gti/frontend.h"
#include "gti/hir.h"
#include "gti/mir.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <string_view>

namespace region_forged {
using namespace lang;

// The schemes of the program, but for what a case changes.
struct Schemes : RegionSchemeProvider {
  explicit Schemes(RegionSchemeProvider &from) : from(from) {}

  std::function<void(const SchemeOwner &, RegionScheme &)> scheme;
  std::function<void(WrittenLocal &)> written;
  std::function<void(const SemanticType &, RegionTypes &)> instance;
  std::function<void(const SemanticType &, RegionTypes &)> fresh;
  std::function<void(RegionTypes &)> substituted;
  bool withoutStorage = false;
  bool withoutIntrinsics = false;

  std::optional<RegionStorageDeclaration>
  storageDeclaration(SymbolId id) const override {
    if (withoutStorage)
      return std::nullopt;
    return from.storageDeclaration(id);
  }
  std::optional<std::string> storageMemberIdentity(SymbolId id) const override {
    return from.storageMemberIdentity(id);
  }
  std::vector<GenericBody> genericBodies() const override {
    return from.genericBodies();
  }
  PersistentInstanceIdentities
  instanceIdentities(const HirProgram &program) const override {
    return from.instanceIdentities(program);
  }
  const RegionScheme &regionScheme(const SchemeOwner &owner) override {
    const RegionScheme &real = from.regionScheme(owner);
    if (!scheme)
      return real;
    const auto [found, added] =
        changed.try_emplace({static_cast<int>(owner.kind), owner.id}, real);
    if (added)
      scheme(owner, found->second);
    return found->second;
  }
  RegionTypes
  substituteRegionTypes(const std::vector<RegionType> &types,
                        const RegionSubstitution &substitution,
                        const std::unordered_set<SchemeRegion> &repeated,
                        const RegionSource &fresh) override {
    RegionTypes result =
        from.substituteRegionTypes(types, substitution, repeated, fresh);
    if (substituted)
      substituted(result);
    return result;
  }
  RegionTypes freshRegionType(const SemanticType &type,
                              const RegionSource &source) override {
    RegionTypes result = from.freshRegionType(type, source);
    if (fresh)
      fresh(type, result);
    return result;
  }
  RegionTypes instanceRegionType(const SemanticType &type,
                                 const RegionSource &fresh) override {
    RegionTypes result = from.instanceRegionType(type, fresh);
    if (instance)
      instance(type, result);
    return result;
  }
  const RegionScheme &lambdaScheme(const SemanticType &type) override {
    return from.lambdaScheme(type);
  }
  WrittenLocal writtenLocalType(const SchemeOwner &body,
                                const VariableDecl &local,
                                const RegionSource &fresh) override {
    WrittenLocal result = from.writtenLocalType(body, local, fresh);
    if (written)
      written(result);
    return result;
  }
  WrittenRegions writtenRegions(const SchemeOwner &body, const Expr &expression,
                                const RegionSource &fresh) override {
    return from.writtenRegions(body, expression, fresh);
  }
  std::vector<SchemeOwner> intrinsicDeclarations(IntrinsicKind kind) override {
    if (withoutIntrinsics)
      return {};
    return from.intrinsicDeclarations(kind);
  }
  const HirConstantInstances *constantInstances() const override {
    return from.constantInstances();
  }
  std::vector<const Stmt *> declarations() override {
    return from.declarations();
  }

private:
  RegionSchemeProvider &from;
  std::map<std::pair<int, std::size_t>, RegionScheme> changed;
};

struct Facts {
  const HirProgram &hir;
  MirProgram &mir;
  Schemes &schemes;
  // How many facts the case changed.
  int changes = 0;
};

inline bool unproven(const RegionCheckReport &report, std::string_view reason) {
  return std::ranges::any_of(report.bodies, [&](const RegionBodyReport &body) {
    return body.verdict == RegionVerdict::Unsupported &&
           std::ranges::any_of(body.unsupported, [&](const auto &one) {
             return one.first.contains(reason);
           });
  });
}

// Compiles `source` and hands its MIR to `inspect`, which counts failures.
using Inspect = std::function<int(RegionSchemeProvider &, const HirProgram &,
                                  const MirProgram &)>;
inline int inspected(const std::string &source, const Inspect &inspect) {
  FrontendOptions options;
  options.inspectionOnly = true;
  if (source.contains("import std.thread;")) {
    options.target = TargetInfo::host();
    options.target.executionProfile = ExecutionProfile::Concurrent;
    options.target.runtimeCapabilities.threads = true;
  }
  int failures = 1;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    failures = inspect(schemes, hir, mir);
  };
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  const auto result = Frontend(options).analyze(
      "unreached.gti", source, {library / "prelude.gti"}, {}, {library});
  for (const Diagnostic &diagnostic : result.diagnostics)
    std::cerr << diagnostic.code << ' ' << diagnostic.message << '\n';
  return failures;
}

inline bool accepted(const RegionCheckReport &report) {
  return !report.bodies.empty() &&
         std::ranges::all_of(report.bodies, [](const RegionBodyReport &body) {
           return body.verdict == RegionVerdict::Accepted;
         });
}

// `source` is accepted as it is, and has no verdict for `reason` once `change`
// has changed a fact.
inline int forged(std::string_view reason, const std::string &source,
                  const std::function<void(Facts &)> &change) {
  return inspected(source, [&](RegionSchemeProvider &schemes,
                               const HirProgram &hir, const MirProgram &mir) {
    int failures = 0;
    const auto expect = [&](bool value, std::string_view what,
                            const RegionCheckReport &report) {
      if (value)
        return;
      ++failures;
      std::cerr << reason << ": " << what << '\n'
                << formatRegionReport(report, true);
    };
    const RegionCheckReport real = checkRegions(hir, mir, schemes);
    expect(accepted(real), "the real program is not accepted", real);
    MirProgram changed = mir;
    Schemes own(schemes);
    Facts facts{hir, changed, own};
    change(facts);
    const RegionCheckReport report = checkRegions(hir, changed, own);
    expect(facts.changes != 0, "nothing was changed", {});
    expect(unproven(report, reason), "the change was not noticed", report);
    return failures;
  });
}

// The compiler answers the check many times about the lifetimes of a type, and
// the same question always alike. Whichever question gets an answer that
// `change` spoils, the program has no verdict for `reason`.
inline int eachAnswer(std::string_view reason, const std::string &source,
                      const std::function<bool(RegionTypes &)> &change) {
  return inspected(source, [&](RegionSchemeProvider &schemes,
                               const HirProgram &hir, const MirProgram &mir) {
    int failures = accepted(checkRegions(hir, mir, schemes)) ? 0 : 1;
    using Question = std::pair<std::string_view, std::vector<SemanticType>>;
    std::vector<Question> questions;
    std::size_t target = 0;
    do {
      Schemes own(schemes);
      const auto spoil = [&](std::string_view kind, RegionTypes &result) {
        Question question{kind, {}};
        for (const RegionType &type : result.types)
          question.second.push_back(type.erased);
        RegionTypes other = result;
        if (!change(other))
          return;
        const auto known = std::ranges::find(questions, question);
        const auto index = known - questions.begin();
        if (known == questions.end())
          questions.push_back(std::move(question));
        if (static_cast<std::size_t>(index) == target)
          result = std::move(other);
      };
      own.instance = [&](const SemanticType &, RegionTypes &result) {
        spoil("instance", result);
      };
      own.fresh = [&](const SemanticType &, RegionTypes &result) {
        spoil("fresh", result);
      };
      own.substituted = [&](RegionTypes &result) {
        spoil("substituted", result);
      };
      if (!unproven(checkRegions(hir, mir, own), reason)) {
        ++failures;
        std::cerr << reason << ": spoiled answer " << target
                  << " was not noticed\n";
      }
    } while (++target < questions.size());
    std::cerr << reason << ": " << questions.size() << " questions\n";
    return failures;
  });
}

inline void eachBody(Facts &facts,
                     const std::function<void(MirBody &)> &visit) {
  for (const auto &one : facts.mir.functionInstances())
    visit(const_cast<MirBody &>(one.body));
  for (const auto &one : facts.mir.constructorInstances())
    visit(const_cast<MirBody &>(one.body));
}

inline void
eachInstruction(Facts &facts,
                const std::function<void(MirBody &, MirInstruction &)> &visit) {
  eachBody(facts, [&](MirBody &body) {
    for (MirBlock &block : body.blocks)
      for (MirInstruction &instruction : block.instructions)
        if (!instruction.tombstone)
          visit(body, instruction);
  });
}

// The type of a value has to be changed where it is made and where it is
// listed.
inline void retype(MirBody &body, MirInstruction &instruction,
                   const SemanticType &type) {
  instruction.info.type = type;
  for (MirValue &value : body.values)
    if (value.id == instruction.result)
      value.info.type = type;
}

// A class of the program, by a part of its name.
inline const MirClassInstance *classOf(const Facts &facts,
                                       std::string_view name) {
  for (const HirClassInstance &one : facts.hir.classInstances())
    if (one.source && one.source->name().lexeme == name)
      return facts.mir.findClassInstance(one.id);
  return nullptr;
}

inline const std::string view = R"(
class View<lifetime a> { public: int&<a> n; View(int&<a> n) : n(n) {} };
)";
using Change = std::function<bool(MirBody &, MirInstruction &)>;

// Changes every instruction of `kind` where `change` finds something to change.
inline std::function<void(Facts &)> each(MirInstructionKind kind,
                                         Change change) {
  return [=](Facts &facts) {
    eachInstruction(facts, [&](MirBody &body, MirInstruction &one) {
      if (one.kind == kind && change(body, one))
        ++facts.changes;
    });
  };
}
inline std::function<void(Facts &)>
eachPlace(const std::function<bool(MirPlace &)> &change) {
  return [=](Facts &facts) {
    eachBody(facts, [&](MirBody &body) {
      for (MirPlace &place : body.places)
        if (change(place))
          ++facts.changes;
    });
  };
}
inline std::function<void(Facts &)>
eachEnd(const std::function<bool(MirBody &, MirTerminator &)> &change) {
  return [=](Facts &facts) {
    eachBody(facts, [&](MirBody &body) {
      for (MirBlock &block : body.blocks)
        if (block.reachable && change(body, block.terminator))
          ++facts.changes;
    });
  };
}
// Changes the scheme of each declaration of `kind`.
inline std::function<void(Facts &)>
eachScheme(SchemeOwner::Kind kind,
           const std::function<bool(RegionScheme &)> &change) {
  return [=](Facts &facts) {
    facts.schemes.scheme = [&facts, kind, change](const SchemeOwner &owner,
                                                  RegionScheme &scheme) {
      if (owner.kind == kind && change(scheme))
        ++facts.changes;
    };
    (void)checkRegions(facts.hir, facts.mir, facts.schemes);
  };
}

inline const std::string borrowed = view + R"(
int&<a> pick<lifetime a>(View<a> v) { return v.n; }
int main() {
  int k = 0;
  mut int j = 0;
  mut View<_> one{k};
  View<_> two{k};
  one = two;
  if (j == 0) { j += 1; }
  return pick(one) + j - 1;
}
)";
inline const std::string thread = R"(
import std.thread;
int main() {
  auto other = [](int x) -> void {};
  other(1);
  auto one = std::thread::start([]() -> void {});
  if (!one) { return 1; }
  [[discard]] std::move(one).value().join();
  return 0;
}
)";

inline void eachTask(Facts &facts,
                     const std::function<void(MirThreadTaskAdapter &)> &visit) {
  for (const MirThreadTaskAdapter &one : facts.mir.threadTaskAdapters()) {
    visit(const_cast<MirThreadTaskAdapter &>(one));
    ++facts.changes;
  }
}
} // namespace region_forged
