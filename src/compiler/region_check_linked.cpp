// Whether the RFC 0021 check accounts for every body that is linked. The check
// has an analysis of its own, so the two programs are compared by the names
// that stay the same across analyses, and not by instance number.
#include "gti/hir.h"
#include "gti/instance_identities.h"
#include "gti/mir_verifier.h"
#include "gti/region_check.h"
#include "gti/region_link_records.h"
#include "gti/semantic_model.h"
#include "mir_invocation_queries.h"
#include "regions/globals.h"
#include "regions/types.h"

#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/BLAKE3.h>

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <unordered_map>

namespace lang {
namespace {

bool hasCode(const MirBody &body) {
  return std::ranges::any_of(body.blocks, [](const MirBlock &block) {
    return block.terminator.value.has_value() ||
           std::ranges::any_of(block.instructions,
                               [](const auto &one) { return !one.tombstone; });
  });
}

// Whether another object, or another analysis, supplies the body.
bool omitted(const HirProgram &hir, MirBodyAddress address) {
  const auto is = [](const auto *row) { return row && row->bodyOmitted; };
  switch (address.kind) {
  case MirBodyKind::Function:
    return is(hir.findFunctionInstance(address.owner));
  case MirBodyKind::Constructor:
    return is(hir.findConstructorInstance(address.owner));
  case MirBodyKind::Destructor:
    return is(hir.findDestructorInstance(address.owner));
  case MirBodyKind::Lambda:
    return is(hir.findLambda(address.owner));
  default:
    return false;
  }
}

std::string at(const Token &token) {
  return std::string(token.lexeme) + " (" + std::string(token.source.text()) +
         ":" + std::to_string(token.position) + ")";
}

// One of several bodies that share a name. Which is which is not known, only
// how many there are.
std::string numbered(const std::string &name, std::size_t index) {
  return name + " #" + std::to_string(index);
}

// What the check says about a body that it did not accept: where, what, and by
// which steps.
std::string complaints(const RegionBodyReport &body) {
  if (body.verdict == RegionVerdict::Accepted)
    return "none";
  std::string all;
  const auto add = [&](std::string_view text) {
    all += std::to_string(text.size()) + ":" + std::string(text);
  };
  const auto place = [&](const std::optional<SourceSpan> &span) {
    if (span) {
      add(span->source);
      add(std::to_string(span->start) + "-" + std::to_string(span->end));
    }
    add(span ? "" : "nowhere");
  };
  for (const RegionCheckError &error : body.errors) {
    add(error.kind);
    add(error.message);
    place(error.source);
    place(error.borrow);
    for (const RegionCheckStep &step : error.path) {
      add(step.what);
      add(std::to_string(step.instruction));
      place(step.source);
    }
  }
  for (const auto &[reason, count] : body.unsupported)
    add(reason + " x" + std::to_string(count));
  return llvm::toHex(
      llvm::BLAKE3::hash<16>(llvm::ArrayRef<std::uint8_t>(
          reinterpret_cast<const std::uint8_t *>(all.data()), all.size())),
      true);
}

class BodyNames {
public:
  BodyNames(const HirProgram &hir, PersistentInstanceIdentities identities)
      : hir(hir), identities(std::move(identities)) {}

  // Class indexes only have meaning in the analysis which made them.
  // A repeated identity anywhere in that analysis is ambiguous.
  const std::vector<std::string> &classes() const { return identities.classes; }

  // What the body is written as; several bodies can share it.
  std::string declaration(MirBodyAddress address) const {
    const auto owner = address.owner;
    switch (address.kind) {
    case MirBodyKind::Module:
      return "the module's initializers";
    case MirBodyKind::FieldInitializers:
      return "fields of " + named(classOf(owner));
    case MirBodyKind::StaticFieldInitializers:
      return "static fields of " + named(classOf(owner));
    case MirBodyKind::Function:
      return named(hir.findFunctionInstance(owner));
    case MirBodyKind::Constructor:
      return "constructor " + named(hir.findConstructorInstance(owner));
    case MirBodyKind::Destructor:
      return "destructor " + named(hir.findDestructorInstance(owner));
    case MirBodyKind::Lambda:
      if (const auto *lambda = hir.findLambda(owner); lambda && lambda->source)
        return "closure " + at(lambda->source->bracket());
      return "closure";
    case MirBodyKind::ThreadLocalInitializer:
      for (const auto &storage : hir.threadLocalStorage())
        if (storage.symbol == owner && storage.source)
          return "thread_local " + at(storage.source->name());
      return "thread_local";
    case MirBodyKind::HostedStartup:
      return "startup";
    }
    return "body";
  }

  // Whether the source has the body. The compiler's own members do not, and
  // nothing tells one of them from another.
  bool written(MirBodyAddress address) const {
    return !declaration(address).ends_with(generated);
  }

  // The one instance, or empty if its identity is not known.
  std::string instance(MirBodyAddress address) const {
    const auto pick = [&](const std::vector<std::string> &rows) {
      return address.owner && address.owner <= rows.size() &&
                     !rows[address.owner - 1].empty()
                 ? std::to_string(static_cast<int>(address.kind)) + ":" +
                       rows[address.owner - 1]
                 : std::string();
    };
    switch (address.kind) {
    case MirBodyKind::Module:
    case MirBodyKind::ThreadLocalInitializer:
      return declaration(address); // There is one.
    case MirBodyKind::FieldInitializers:
    case MirBodyKind::StaticFieldInitializers:
      return pick(identities.classes);
    case MirBodyKind::Function:
      return pick(identities.functions);
    case MirBodyKind::Constructor:
      return pick(identities.constructors);
    case MirBodyKind::Destructor:
      return pick(identities.destructors);
    case MirBodyKind::Lambda:
      return pick(identities.lambdas);
    case MirBodyKind::HostedStartup:
      break;
    }
    return {};
  }

private:
  static constexpr std::string_view generated = "a generated member";
  const HirProgram &hir;
  PersistentInstanceIdentities identities;

  const HirClassInstance *classOf(std::size_t id) const {
    const auto &rows = hir.classInstances();
    return id && id <= rows.size() ? &rows[id - 1] : nullptr;
  }
  template <class Row> static std::string named(const Row *row) {
    if constexpr (requires { row->source->name(); }) {
      if (row && row->source)
        return at(row->source->name());
    } else {
      if (row && row->declaration)
        return at(row->declaration->name());
    }
    return std::string(generated);
  }
};

// Identity in a constant evaluation is local to the same semantic model.
// A name or a declaration alone conflates generic instances. Match every
// component that HirConstantInstances::Instance::sameBody compares.
class Evaluated {
public:
  Evaluated(const HirProgram &hir, const HirConstantInstances *constants)
      : hir(hir) {
    if (constants)
      for (const auto &one : constants->all())
        std::visit([&](const auto *source) { bySource.emplace(source, &one); },
                   one.source);
  }

  bool contains(MirBodyAddress address) const {
    if (bySource.empty())
      return false;
    const auto ownerOf = [&](std::size_t id) {
      return id && id <= hir.classInstances().size()
                 ? hir.classInstances()[id - 1].type
                 : SemanticType(SemanticType::Unknown);
    };
    const auto known = [&](const auto *row, SemanticType owner) {
      if (!row || !row->source)
        return false;
      const auto [first, last] = bySource.equal_range(row->source);
      if (first == last)
        return false;
      HirConstantInstances::Instance wanted{.source = row->source,
                                            .owner = owner};
      if constexpr (requires {
                      row->bodyOmitted;
                      row->typeArguments;
                      row->valueArguments;
                    }) {
        wanted.types = row->typeArguments;
        wanted.values = row->valueArguments;
      }
      return std::any_of(first, last, [&](const auto &pair) {
        return pair.second->sameBody(wanted);
      });
    };
    switch (address.kind) {
    case MirBodyKind::FieldInitializers:
      return address.owner && address.owner <= hir.classInstances().size() &&
             known(&hir.classInstances()[address.owner - 1],
                   ownerOf(address.owner));
    case MirBodyKind::Function: {
      const auto *row = hir.findFunctionInstance(address.owner);
      return row && known(row, ownerOf(row->owner.value_or(0)));
    }
    case MirBodyKind::Constructor: {
      const auto *row = hir.findConstructorInstance(address.owner);
      return row && known(row, ownerOf(row->owner));
    }
    case MirBodyKind::Destructor: {
      const auto *row = hir.findDestructorInstance(address.owner);
      return row && known(row, ownerOf(row->owner));
    }
    case MirBodyKind::Lambda:
    case MirBodyKind::StaticFieldInitializers:
    case MirBodyKind::ThreadLocalInitializer:
    case MirBodyKind::Module:
    case MirBodyKind::HostedStartup:
      return false;
    }
    return false;
  }

private:
  const HirProgram &hir;
  std::unordered_multimap<const void *, const HirConstantInstances::Instance *>
      bySource;
};

// Count only actual substitutions, never a function's parameter types or its
// name. Methods and special members also instantiate their enclosing class.
RegionCheckReport::Name::GenericArguments
argumentCoverage(const HirProgram &hir, MirBodyAddress address,
                 regions::TypeTable &types) {
  RegionCheckReport::Name::GenericArguments result;
  std::optional<HirClassInstanceId> owner;
  const std::vector<SemanticType> *arguments = nullptr;
  switch (address.kind) {
  case MirBodyKind::Function:
    if (const auto *row = hir.findFunctionInstance(address.owner)) {
      owner = row->owner;
      arguments = &row->typeArguments;
    } else
      result.complete = false;
    break;
  case MirBodyKind::Constructor:
    if (const auto *row = hir.findConstructorInstance(address.owner)) {
      owner = row->owner;
      arguments = &row->typeArguments;
    } else
      result.complete = false;
    break;
  case MirBodyKind::Destructor:
    if (const auto *row = hir.findDestructorInstance(address.owner))
      owner = row->owner;
    else
      result.complete = false;
    break;
  case MirBodyKind::FieldInitializers:
  case MirBodyKind::StaticFieldInitializers:
    owner = address.owner;
    break;
  case MirBodyKind::Lambda:
    // Captures and signature types are not generic argument substitutions.
    result.complete = false;
    break;
  default:
    break;
  }
  const auto count = [&](const std::vector<SemanticType> &arguments) {
    for (const auto &argument : arguments) {
      ++result.count;
      bool complete = true;
      types.setReport([&](std::string) { complete = false; });
      const auto slots = types.slots(argument);
      types.setReport({});
      result.complete = result.complete && complete;
      if (complete && slots != 0)
        ++result.withLifetimes;
    }
  };
  if (arguments)
    count(*arguments);
  if (owner) {
    const auto &classes = hir.classInstances();
    if (*owner != 0 && *owner <= classes.size() &&
        classes[*owner - 1].id == *owner)
      count(classes[*owner - 1].typeArguments);
    else
      result.complete = false;
  }
  return result;
}

// A query is about the entire set of direct implementations, including
// an empty set. Resolve identities before crossing an analysis boundary.
// Matching old members individually would miss a newly added implementation.
class ClassSnapshot {
public:
  ClassSnapshot(const HirProgram &hir, const MirProgram &mir,
                const std::vector<std::string> &names)
      : names(names) {
    const auto &classes = mir.classInstances();
    if (names.size() != classes.size() ||
        hir.classInstances().size() != classes.size()) {
      complete = false;
      return;
    }
    for (std::size_t i = 0; i < classes.size(); ++i) {
      const auto &row = classes[i];
      const auto &source = hir.classInstances()[i];
      if (row.id != i + 1 || source.id != row.id || source.type != row.type ||
          source.bases != row.bases || source.polymorphic != row.polymorphic ||
          source.abstract != row.abstract ||
          mir.findClassByType(row.type) !=
              classes.begin() + static_cast<std::ptrdiff_t>(i)) {
        complete = false;
        return;
      }
      if (!ids.emplace(names[i], row.id).second)
        ids[names[i]] = 0;
      if (row.polymorphic || row.abstract) {
        open.insert(row.id);
        derived.try_emplace(row.id);
      }
      for (const auto &base : row.bases) {
        if (!base.instance || base.instance > classes.size() ||
            classes[base.instance - 1].type != base.type ||
            !derived[base.instance].insert(row.id).second) {
          complete = false;
          return;
        }
      }
    }
  }

  bool nameQueries(RegionClassQueries &seen) const {
    if (!complete || seen.incomplete || !seen.named.empty())
      return false;
    for (const auto &[base, children] : seen.local) {
      const auto actual = derived.find(base);
      if (!open.contains(base) || actual == derived.end() ||
          actual->second != children || !unique(base))
        return false;
      auto &found = seen.named[names[base - 1]];
      for (const auto child : children) {
        if (!unique(child))
          return false;
        found.insert(names[child - 1]);
      }
    }
    return true;
  }

  bool matches(const RegionClassQueries &seen) const {
    if (!complete || seen.incomplete || !seen.local.empty())
      return false;
    for (const auto &[base, children] : seen.named) {
      const auto id = ids.find(base);
      if (base.empty() || id == ids.end() || !open.contains(id->second))
        return false;
      const auto found = derived.find(id->second);
      if (found == derived.end() || found->second.size() != children.size())
        return false;
      for (const auto child : found->second)
        if (!unique(child) || !children.contains(names[child - 1]))
          return false;
    }
    return true;
  }

private:
  const std::vector<std::string> &names;
  bool complete = true;
  std::map<std::string, HirClassInstanceId> ids;
  std::set<HirClassInstanceId> open;
  RegionClassQueries::Instances derived;

  bool unique(HirClassInstanceId id) const {
    return id && id <= names.size() && !names[id - 1].empty() &&
           ids.at(names[id - 1]) == id;
  }
};

} // namespace

void settleRegionBodies(const HirProgram &hir, const MirProgram &mir,
                        RegionSchemeProvider &schemes,
                        RegionCheckReport &report,
                        bool collectGenericArguments) {
  const BodyNames names(hir, schemes.instanceIdentities(hir));
  const Evaluated evaluated(hir, schemes.constantInstances());
  std::optional<regions::TypeTable> argumentTypes;
  if (collectGenericArguments)
    argumentTypes.emplace(mir, schemes);
  if (!report.classQueries.empty()) {
    const ClassSnapshot snapshot(hir, mir, names.classes());
    for (auto &[key, observation] : report.classQueries) {
      if (!snapshot.nameQueries(observation)) {
        observation.incomplete = true;
        observation.named.clear();
      }
      observation.local.clear();
    }
  }
  std::set<std::pair<MirBodyKind, std::size_t>> judged;
  for (const RegionBodyReport &body : report.bodies)
    judged.emplace(body.address.kind, body.address.owner);
  for (const MirBodyAddress address : enumerateMirBodyAddresses(mir)) {
    using Coverage = RegionCheckReport::Name::Coverage;
    auto &entry = report.names[{address.kind, address.owner}];
    entry = {names.instance(address),
             names.written(address) ? names.declaration(address) : "",
             regionDeclaration(hir, address), evaluated.contains(address),
             omitted(hir, address)};
    if (argumentTypes)
      entry.genericArguments = argumentCoverage(hir, address, *argumentTypes);
    if (judged.contains({address.kind, address.owner})) {
      entry.coverage = Coverage::Judged;
      continue;
    }
    const MirBody *body = findMirBody(mir, address);
    const bool empty = body && !hasCode(*body) && !entry.omitted;
    (empty ? report.settled : report.unjudged).push_back(address);
    const auto external = [](const auto *instance) {
      return instance && instance->definitionKind != MirDefinitionKind::Source;
    };
    if (entry.omitted)
      entry.coverage = Coverage::Omitted;
    else if (address.kind == MirBodyKind::HostedStartup)
      entry.coverage = Coverage::Startup;
    else if ((address.kind == MirBodyKind::Function &&
              external(mir.findFunctionInstance(address.owner))) ||
             (address.kind == MirBodyKind::Constructor &&
              external(mir.findConstructorInstance(address.owner))) ||
             (address.kind == MirBodyKind::Destructor &&
              external(mir.findDestructorInstance(address.owner))))
      entry.coverage = Coverage::External;
    else if (empty)
      entry.coverage = Coverage::Empty;
  }
}

std::set<std::string> accountedRegionBodies(const RegionCheckReport *report) {
  std::set<std::string> found;
  if (!report)
    return found;
  // Bodies that share a name are accounted for only together.
  std::map<std::string, std::pair<std::size_t, bool>> shared;
  const auto add = [&](MirBodyAddress address, bool accounted) {
    const auto name = report->names.find({address.kind, address.owner});
    if (name == report->names.end())
      return;
    const auto &instance = name->second.instance;
    const auto &declaration = name->second.declaration;
    if (!instance.empty()) {
      if (accounted)
        found.insert(instance);
    } else if (!declaration.empty()) {
      auto &[count, all] =
          shared.try_emplace(declaration, 0, true).first->second;
      ++count;
      all = all && accounted;
    }
  };
  for (const RegionBodyReport &body : report->bodies)
    add(body.address, true);
  for (const MirBodyAddress address : report->settled)
    add(address, true);
  for (const MirBodyAddress address : report->unjudged)
    add(address, false);
  for (const auto &[name, bodies] : shared)
    for (std::size_t i = 1; bodies.second && i <= bodies.first; ++i)
      found.insert(numbered(name, i));
  return found;
}

std::string formatLinkedBodies(const FrontendResult &built,
                               const std::set<std::string> &accounted) {
  const BodyNames names(
      built.hir, persistentInstanceIdentities(built.semantics, built.hir));
  std::size_t bodies = 0, byDeclaration = 0;
  std::vector<std::string> missing;
  std::map<std::string, std::size_t> shared;
  for (const MirBodyAddress address : enumerateMirBodyAddresses(built.mir)) {
    const MirBody *body = findMirBody(built.mir, address);
    // The compiler writes the startup, which only calls `main`.
    if (address.kind == MirBodyKind::HostedStartup || !body ||
        (!hasCode(*body) && !omitted(built.hir, address)))
      continue;
    ++bodies;
    std::string name = names.instance(address);
    if (name.empty() && names.written(address)) {
      ++byDeclaration;
      name = names.declaration(address);
      name = numbered(name, ++shared[name]);
    }
    if (!accounted.contains(name))
      missing.push_back(names.declaration(address));
  }
  std::ostringstream out;
  out << "region-check linked: bodies=" << bodies
      << " by-declaration=" << byDeclaration
      << " unaccounted=" << missing.size() << '\n';
  for (const std::string &name : missing)
    out << "region-check NOT JUDGED: " << name << '\n';
  return out.str();
}

std::string recordRegionRows(FrontendResult &result,
                             const RegionCheckReport &report, bool part,
                             RegionRecordMode mode, bool trace) {
  result.regionLinkJudgments.reset();
  if (mode == RegionRecordMode::Disabled)
    return {};
  // An inspection may have succeeded before a later step failed. Even then
  // its observations are useful for comparison, never for a later build.
  const bool store =
      // Private native issuance already froze the final exact rows. An
      // observation report cannot replace them after publication.
      mode == RegionRecordMode::Store && !result.nativeRegionProof() &&
      report.hasMir && result.canGenerateCode() && !result.cancelled &&
      !result.hadSuppressedDiagnostics && result.inspectionGap.empty() &&
      !result.mirBorrowRejected &&
      std::ranges::none_of(result.diagnostics, [](const Diagnostic &d) {
        return d.severity == DiagnosticSeverity::Error;
      });
  const BodyNames names(
      result.hir, persistentInstanceIdentities(result.semantics, result.hir));
  if (store && !part)
    result.regionLinkJudgments.emplace();
  // Compare observed class lookups by stable identity only. These lines
  // are evidence for a later link check. They grant no saved verdict.
  std::optional<ClassSnapshot> snapshot;
  if (!report.classQueries.empty())
    snapshot.emplace(result.hir, result.mir, names.classes());
  // Match by persistent instance, never by declaration or by the order of
  // lowering. Count even bodies without a verdict on both sides. A duplicate
  // makes all uses of the name ambiguous, including the first.
  struct Match {
    const RegionBodyReport *judgment = nullptr;
    const RegionClassQueries *observations = nullptr;
    std::size_t sources = 0;
    std::size_t destinations = 0;
    bool ambiguous = false;
  };
  std::map<std::string, Match> matches;
  for (const auto &[address, name] : report.names)
    if (!name.instance.empty()) {
      auto &match = matches[name.instance];
      ++match.sources;
      if (const auto it = report.classQueries.find(address);
          it != report.classQueries.end())
        match.observations = &it->second;
    }
  for (const RegionBodyReport &body : report.bodies) {
    const auto name =
        report.names.find({body.address.kind, body.address.owner});
    if (name == report.names.end() || name->second.instance.empty())
      continue;
    auto &match = matches.at(name->second.instance);
    if (match.judgment)
      match.ambiguous = true;
    match.judgment = &body;
  }
  for (const auto *withoutJudgment : {&report.settled, &report.unjudged})
    for (const auto address : *withoutJudgment) {
      const auto name = report.names.find({address.kind, address.owner});
      if (name != report.names.end() && !name->second.instance.empty())
        matches.at(name->second.instance).ambiguous = true;
    }
  const auto addresses = enumerateMirBodyAddresses(result.mir);
  for (const MirBodyAddress address : addresses)
    if (const auto name = names.instance(address); !name.empty())
      ++matches[name].destinations;
  static constexpr std::string_view verdicts[] = {"accepted", "rejected",
                                                  "unsupported"};
  std::ostringstream out;
  for (const MirBodyAddress address : addresses) {
    const std::string name = names.instance(address);
    if (name.empty())
      continue;
    const auto &match = matches.at(name);
    if (match.destinations != 1)
      continue;
    // A part has only some of the module's initializers. An edit changes none
    // of them.
    if (part && address.kind == MirBodyKind::Module)
      continue;
    // A successful override comparison may have no executable body.
    // Observe its lookups separately, without manufacturing a body row.
    if (match.sources == 1 && match.observations) {
      const auto &observed = *match.observations;
      const bool incomplete = !snapshot || !snapshot->matches(observed);
      if (incomplete || !observed.named.empty()) {
        out << (part ? "region-check part classes: " : "region-check classes: ")
            << names.declaration(address) << " name=" << name
            << " snapshot=" << (part ? "partial" : "source") << " body="
            << (omitted(result.hir, address) ? "omitted"
                : match.judgment             ? "judged"
                                             : "signature-only");
        if (incomplete)
          out << " incomplete";
        else
          for (const auto &[base, children] : observed.named) {
            out << " base=" << base << " count=" << children.size();
            for (const auto &child : children)
              out << " derived=" << child;
          }
        out << '\n';
      }
    }
    if (omitted(result.hir, address)) {
      if (!trace)
        continue;
      const RegionRelations *row = result.mir.regionRelations(address);
      out << "region-check reused: " << names.declaration(address)
          << " row=" << encodeRegionRelations(row ? *row : RegionRelations{})
          << " name=" << name << '\n';
      continue;
    }
    if (match.sources != 1 || match.ambiguous || !match.judgment)
      continue;
    const RegionBodyReport &body = *match.judgment;
    if (store && body.verdict == RegionVerdict::Accepted &&
        body.errors.empty() && body.unsupported.empty() && !body.verification &&
        body.row.determined) {
      if (result.regionLinkJudgments)
        result.regionLinkJudgments->emplace(name, body.row);
      if (address.kind == MirBodyKind::Function ||
          address.kind == MirBodyKind::Constructor ||
          address.kind == MirBodyKind::Destructor ||
          address.kind == MirBodyKind::Lambda)
        result.mir.recordRegionRelations(address, body.row);
    }
    if (!trace)
      continue;
    out << (part ? "region-check part record: " : "region-check record: ")
        << verdicts[static_cast<std::size_t>(body.verdict)] << ' '
        << names.declaration(address)
        << " row=" << encodeRegionRelations(body.row)
        << " constraints=" << body.constraints << " errors=" << complaints(body)
        << " name=" << name << '\n';
  }
  return out.str();
}

std::optional<RegionRelations>
hostedStartupRegionComparison(const FrontendResult &built) {
  if (!built.canGenerateCode() || !built.mirValid || built.cancelled ||
      built.hadSuppressedDiagnostics || built.mirBorrowRejected ||
      !built.inspectionGap.empty() || !built.regionLinkJudgments ||
      !built.mir.hostedStartupPlan() || !built.mir.hostedStartup() ||
      !verifyMirProgram(built.mir).valid())
    return std::nullopt;
  const auto &plan = *built.mir.hostedStartupPlan();
  const auto &body = *built.mir.hostedStartup();
  if (!plan.entry || body.kind != MirBodyKind::HostedStartup ||
      plan.operations.empty())
    return std::nullopt;
  // Full MIR verification checks the plan against HIR-free startup
  // instructions, initialization steps, argument construction, failure routes,
  // cleanup and runtime boundary targets. Retain an explicit closed vocabulary
  // here too.
  std::string numbering = "hosted-startup-comparison-v1;";
  for (std::size_t i = 0; i < plan.operations.size(); ++i) {
    const auto &operation = plan.operations[i];
    if (operation.id != i + 1)
      return std::nullopt;
    switch (operation.kind) {
    case MirHostedStartupOperationKind::ValidateArgumentCount:
    case MirHostedStartupOperationKind::ConvertArgumentCount:
    case MirHostedStartupOperationKind::CallProgramInitialization:
    case MirHostedStartupOperationKind::ConstructArgumentVector:
    case MirHostedStartupOperationKind::InitializeArgumentIndex:
    case MirHostedStartupOperationKind::EnterArgumentLoop:
    case MirHostedStartupOperationKind::LoadArgumentIndex:
    case MirHostedStartupOperationKind::TestArgumentIndex:
    case MirHostedStartupOperationKind::BranchArgumentLoop:
    case MirHostedStartupOperationKind::ReadArgumentView:
    case MirHostedStartupOperationKind::PrepareStringConstructorArgument:
    case MirHostedStartupOperationKind::ConstructArgumentString:
    case MirHostedStartupOperationKind::PrepareAppendReceiver:
    case MirHostedStartupOperationKind::PrepareAppendArgumentMove:
    case MirHostedStartupOperationKind::CallAppend:
    case MirHostedStartupOperationKind::ComputeNextArgumentIndex:
    case MirHostedStartupOperationKind::AdvanceArgumentIndex:
    case MirHostedStartupOperationKind::ContinueArgumentLoop:
    case MirHostedStartupOperationKind::PrepareEntryCount:
    case MirHostedStartupOperationKind::PrepareEntryArgumentsMove:
    case MirHostedStartupOperationKind::CallEntry:
    case MirHostedStartupOperationKind::ReturnEntry:
    case MirHostedStartupOperationKind::RouteOperationFailure:
    case MirHostedStartupOperationKind::DropFailureCleanup:
    case MirHostedStartupOperationKind::RouteCleanupFailure:
    case MirHostedStartupOperationKind::EndFailureCleanup:
    case MirHostedStartupOperationKind::ContainFailure:
    case MirHostedStartupOperationKind::TerminateCleanupFailure:
    case MirHostedStartupOperationKind::BeginCThreadRuntime:
    case MirHostedStartupOperationKind::EndCThreadRuntime:
    case MirHostedStartupOperationKind::DrainThreadLocals:
    case MirHostedStartupOperationKind::BeginThreadLocals:
      break;
    default:
      return std::nullopt;
    }
    numbering += std::to_string(static_cast<unsigned>(operation.kind)) + ";";
  }
  std::set<MirHostedStartupOperationId> represented;
  for (const auto &block : body.blocks) {
    // The global invocation collector skips unreachable blocks. Until a
    // separate reachability receipt exists, do not silently drop their effects.
    if (!block.reachable && block.id != body.entry)
      return std::nullopt;
    const auto match = [&](MirHostedStartupOperationId id,
                           MirInstructionId instruction, bool terminator) {
      const auto *op = plan.findOperation(id);
      return op && op->block == block.id && op->instruction == instruction &&
             op->terminator == terminator && represented.insert(id).second;
    };
    for (const auto &instruction : block.instructions)
      if (instruction.tombstone ||
          !match(instruction.hostedStartupOperation, instruction.id, false))
        return std::nullopt;
    if (!match(block.terminator.hostedStartupOperation, 0, true))
      return std::nullopt;
  }
  if (represented.size() != plan.operations.size())
    return std::nullopt;
  const BodyNames names(
      built.hir, persistentInstanceIdentities(built.semantics, built.hir));
  mir_detail::MirInvocationQueries queries(built.mir);
  const auto invocations =
      regions::bodyGlobalInvocations(body, built.hir, built.mir, queries);
  // Check the actual invocation edges against the independently verified
  // plan. An omitted entry (or constructor) is not evidence of no effects.
  std::map<MirInstructionId, std::set<regions::CalleeKey>> calls;
  for (const auto &invocation : invocations)
    calls[invocation.instruction].insert(invocation.invokes.begin(),
                                         invocation.invokes.end());
  for (const auto &operation : plan.operations) {
    using Op = MirHostedStartupOperationKind;
    const auto reaches = [&](MirBodyKind kind, std::size_t owner) {
      const auto found = calls.find(operation.instruction);
      return found != calls.end() && found->second.contains({kind, owner});
    };
    switch (operation.kind) {
    case Op::CallEntry:
      if (!reaches(MirBodyKind::Function, plan.entry))
        return std::nullopt;
      break;
    case Op::CallProgramInitialization:
      if (!reaches(plan.programInitializationTarget.kind,
                   plan.programInitializationTarget.owner))
        return std::nullopt;
      break;
    case Op::ConstructArgumentVector:
    case Op::ConstructArgumentString:
      if (!reaches(MirBodyKind::Constructor,
                   operation.kind == Op::ConstructArgumentVector
                       ? plan.vectorConstructor
                       : plan.stringConstructor))
        return std::nullopt;
      break;
    case Op::CallAppend:
      if (!reaches(MirBodyKind::Function, plan.appendFunction))
        return std::nullopt;
      break;
    case Op::ContainFailure:
    case Op::TerminateCleanupFailure:
      // Terminal runtime reporting remains outside this GTI object proof.
      // It cannot resume the entry and still needs a runtime inventory.
      break;
    case Op::BeginCThreadRuntime:
    case Op::EndCThreadRuntime:
    case Op::DrainThreadLocals:
    case Op::BeginThreadLocals:
    case Op::DropFailureCleanup:
      // These need independent runtime/cleanup coverage, including hooks.
      return std::nullopt;
    default:
      break;
    }
  }
  RegionGlobalEffects effects{.known = true};
  const auto include = [&](const RegionGlobalEffects &from) {
    if (!from.known || !from.outputs.empty())
      return false;
    effects.accesses.readsAll |= from.accesses.readsAll;
    effects.accesses.writesAll |= from.accesses.writesAll;
    effects.accesses.readsForeign |= from.accesses.readsForeign;
    effects.accesses.writesForeign |= from.accesses.writesForeign;
    effects.accesses.reads.insert(effects.accesses.reads.end(),
                                  from.accesses.reads.begin(),
                                  from.accesses.reads.end());
    effects.accesses.writes.insert(effects.accesses.writes.end(),
                                   from.accesses.writes.begin(),
                                   from.accesses.writes.end());
    effects.obligations.insert(effects.obligations.end(),
                               from.obligations.begin(),
                               from.obligations.end());
    effects.invokesNativeCallbacks |= from.invokesNativeCallbacks;
    effects.invokesFunctionPointers |= from.invokesFunctionPointers;
    return true;
  };
  for (const auto &invocation : invocations) {
    if (!include(invocation.direct))
      return std::nullopt;
    for (const auto &target : invocation.invokes) {
      const MirBodyAddress address{.kind = target.first,
                                   .owner = target.second};
      const auto *called = findMirBody(built.mir, address);
      const auto name = names.instance(address);
      if (!called || omitted(built.hir, address) || name.empty() ||
          address.kind == MirBodyKind::HostedStartup)
        return std::nullopt;
      const auto found = built.regionLinkJudgments->find(name);
      if (found == built.regionLinkJudgments->end())
        return std::nullopt;
      const auto &row = found->second;
      // Do not erase argument obligations merely because the host has no
      // signature slots. Their call-slot proof is a separate prerequisite.
      if (!row.determined || !row.pairs.empty() || !include(row.globals))
        return std::nullopt;
      if (address.kind == MirBodyKind::Function ||
          address.kind == MirBodyKind::Constructor ||
          address.kind == MirBodyKind::Destructor) {
        const auto *published = built.mir.regionRelations(address);
        if (!published || *published != row)
          return std::nullopt;
      }
      numbering += std::to_string(name.size()) + ":" + name + row.positions;
    }
  }
  try {
    auto result = determinedRegionRelations(numbering, {});
    result.globals = canonicalRegionGlobalEffects(effects);
    return result;
  } catch (const std::invalid_argument &) {
    return std::nullopt;
  }
}

// A source-unit contribution only. Hosted startup and runtime bindings must be
// supplied by the runtime inventory at final link. Scan their MIR as well:
// a conversion in a body without a checked owner must invalidate the unit.
RegionLinkBodyNames regionLinkBodyNames(const FrontendResult &built) {
  const BodyNames names(
      built.hir, persistentInstanceIdentities(built.semantics, built.hir));
  RegionLinkBodyNames result;
  std::set<std::string> unique;
  for (const auto address : enumerateMirBodyAddresses(built.mir)) {
    const auto name = address.kind == MirBodyKind::HostedStartup
                          ? std::string("hosted-startup")
                          : names.instance(address);
    if (name.empty() || !unique.insert(name).second ||
        !result.emplace(std::pair(address.kind, address.owner), name).second)
      return {};
  }
  return result;
}

RegionLinkRecords regionLinkRecordsForUnit(const FrontendResult &built,
                                           std::string_view unit) {
  if (!built.canGenerateCode() || !built.mirValid || built.cancelled ||
      built.hadSuppressedDiagnostics || built.mirBorrowRejected ||
      !built.inspectionGap.empty() || unit.empty() ||
      unit.find('\0') != unit.npos)
    return {};
  if (!built.regionLinkJudgments)
    return {};
  const auto addresses = enumerateMirBodyAddresses(built.mir);
  const BodyNames names(
      built.hir, persistentInstanceIdentities(built.semantics, built.hir));
  std::map<regions::CalleeKey, std::string> owners;
  RegionLinkRecords records;
  auto &[inventory, rows] = records;
  inventory.emplace();
  for (const auto address : addresses) {
    const auto *body = findMirBody(built.mir, address);
    if (!body || omitted(built.hir, address))
      return {};
    const auto external = [](const auto *instance) {
      return instance && instance->definitionKind != MirDefinitionKind::Source;
    };
    if ((address.kind == MirBodyKind::Function &&
         external(built.mir.findFunctionInstance(address.owner))) ||
        (address.kind == MirBodyKind::Constructor &&
         external(built.mir.findConstructorInstance(address.owner))) ||
        (address.kind == MirBodyKind::Destructor &&
         external(built.mir.findDestructorInstance(address.owner))))
      continue;
    const bool startup = address.kind == MirBodyKind::HostedStartup;
    const auto name =
        startup ? std::string("hosted-startup") : names.instance(address);
    if (name.empty() ||
        !owners.emplace(regions::CalleeKey{address.kind, address.owner}, name)
             .second)
      return {};
    if (startup)
      continue;
    const auto found = built.regionLinkJudgments->find(name);
    if (found == built.regionLinkJudgments->end()) {
      // Empty structural initializer tables have no callable target or
      // conversion of their own. Never infer a function contract from silence.
      if ((address.kind == MirBodyKind::Module ||
           address.kind == MirBodyKind::FieldInitializers ||
           address.kind == MirBodyKind::StaticFieldInitializers) &&
          body->instructionCount() == 0 && !hasCode(*body))
        continue;
      return {};
    }
    const auto *row = &found->second;
    if (address.kind == MirBodyKind::Function ||
        address.kind == MirBodyKind::Constructor ||
        address.kind == MirBodyKind::Destructor) {
      const auto *published = built.mir.regionRelations(address);
      if (!published || *published != *row)
        return {};
    }
    if (!row->determined || !row->globals.known ||
        !inventory->positions.emplace(name, row->positions).second)
      return {};
    rows.emplace(name, *row);
  }
  if (rows.size() != built.regionLinkJudgments->size())
    return {};
  auto conversions =
      regions::collectMirRegionConversions(built.hir, built.mir, unit, owners);
  if (!conversions)
    return {};
  inventory->conversions = std::move(*conversions);
  try {
    (void)encodeRegionLinkRecords(inventory, rows);
  } catch (const std::invalid_argument &) {
    return {};
  }
  return records;
}

std::optional<std::string> settleRegionCheckSetting() {
  if (const char *const native = std::getenv("GTI_NATIVE_BORROW_CHECK")) {
    const std::string_view chosen = native;
    if (chosen != "0" && chosen != "1")
      return "unknown value '" + std::string(chosen) +
             "' of GTI_NATIVE_BORROW_CHECK; use 1 for the lifetime check of "
             "RFC 0021 or 0 for the earlier borrow checker";
  }
  const char *const set = std::getenv("GTI_REGION_CHECK");
  if (!set)
    return std::nullopt;
  const std::string_view value = set;
  static constexpr std::string_view words[] = {"all",       "beside-errors",
                                               "callbacks", "past-refusals",
                                               "records",   "second"};
  const auto known = [&] {
    std::string_view rest = value;
    while (true) {
      const std::size_t comma = rest.find(',');
      if (std::ranges::find(words, rest.substr(0, comma)) == std::end(words))
        return false;
      if (comma == std::string_view::npos)
        return true;
      rest.remove_prefix(comma + 1);
    }
  };
  if (value == "1" || known())
    return std::nullopt;
  if (value.empty() || value == "0" || value == "off") {
    ::unsetenv("GTI_REGION_CHECK");
    return std::nullopt;
  }
  return "unknown value '" + std::string(value) +
         "' of GTI_REGION_CHECK; use 1, or any of all, beside-errors, "
         "callbacks, past-refusals, records and second with commas between "
         "them, or 0 or "
         "off for "
         "no check";
}

void printUncompiledBuildScript(const BorrowCheckOptions &options,
                                const std::filesystem::path &script) {
  if (options.reports())
    std::cerr << "region-check NOT JUDGED: this command does not compile the "
                 "build script "
              << script.string() << '\n';
}

} // namespace lang
