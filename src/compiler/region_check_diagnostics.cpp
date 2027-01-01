// Turn a judgment on the diagnostic program into compiler diagnostics while
// its source and body identities still belong to the same analysis.
#include "gti/region_check.h"

#include "diagnostic_registry.h"
#include "regions/body.h"

#include <algorithm>
#include <map>
#include <set>
#include <tuple>

namespace lang {
std::optional<SourceSpan> regionDeclaration(const HirProgram &hir,
                                            MirBodyAddress address) {
  const auto named = [](const auto *instance) -> std::optional<SourceSpan> {
    if (instance && instance->source)
      return tokenSpan(instance->source->name());
    return std::nullopt;
  };
  switch (address.kind) {
  case MirBodyKind::Function:
    return named(hir.findFunctionInstance(address.owner));
  case MirBodyKind::Constructor:
    return named(hir.findConstructorInstance(address.owner));
  case MirBodyKind::Destructor:
    return named(hir.findDestructorInstance(address.owner));
  case MirBodyKind::Lambda:
    if (const auto *lambda = hir.findLambda(address.owner);
        lambda && lambda->source)
      return tokenSpan(lambda->source->bracket());
    break;
  case MirBodyKind::FieldInitializers:
  case MirBodyKind::StaticFieldInitializers:
    if (address.owner && address.owner <= hir.classInstances().size())
      return named(&hir.classInstances()[address.owner - 1]);
    break;
  case MirBodyKind::ThreadLocalInitializer:
    for (const auto &storage : hir.threadLocalStorage())
      if (storage.symbol == address.owner && storage.source)
        return tokenSpan(storage.source->name());
    break;
  case MirBodyKind::Module:
  case MirBodyKind::HostedStartup:
    break;
  }
  return std::nullopt;
}

namespace {
using Key = std::pair<MirBodyKind, std::size_t>;

std::string conflictMessage(const RegionCheckError &error) {
  const auto kind = error.kind;
  if (kind == "borrowed-while-mutably-borrowed")
    return "Cannot read this value while a mutable borrow is still live.";
  if (kind == "written-while-borrowed")
    return "Cannot write to this value while it is still borrowed.";
  if (kind == "moved-while-borrowed")
    return "Cannot move this value while it is still borrowed.";
  if (kind == "destroyed-while-borrowed")
    return "The borrowed value would be destroyed before its last use.";
  if (kind == "mutably-borrowed-while-borrowed")
    return "Cannot borrow this value mutably while another borrow is still "
           "live.";
  if (kind == "lifetime-too-short")
    return "The borrowed value does not live long enough for this use.";
  if (kind == "not-static")
    return "This use requires a borrow with static lifetime.";
  if (kind == "relation-missing")
    return "Missing lifetime relation. " + error.message + ".";
  return "This operation conflicts with a live borrow.";
}

// A missing body is never an empty function. Inspect the actual program as
// well as the totals, so another body's duplicate verdict cannot fill a gap.
bool complete(const RegionCheckReport &report, const HirProgram &hir,
              const MirProgram &mir) {
  if (!report.hasMir || !mir.incompleteBodies().empty())
    return false;
  std::set<Key> judged;
  std::size_t count = 0;
  for (const auto &body : report.bodies) {
    // A constant with no MIR has its own Unsupported diagnostic below.
    if (body.address.kind == MirBodyKind::Function && !body.address.owner &&
        body.verdict == RegionVerdict::Unsupported) {
      ++count;
      continue;
    }
    if (!judged.emplace(body.address.kind, body.address.owner).second)
      return false;
  }
  // Runtime bindings and external declarations do not define a body here.
  // An omitted definition is different. It needs a checked producer, so
  // this source-only path cannot yet vouch for it.
  std::size_t empty = 0;
  std::size_t startup = 0;
  const auto isOmitted = [](const auto *instance) {
    return instance && instance->bodyOmitted;
  };
  for (const auto address : enumerateMirBodyAddresses(mir)) {
    const auto *body = findMirBody(mir, address);
    if (!body)
      return false;
    bool defines = true;
    bool initializes = false;
    switch (address.kind) {
    case MirBodyKind::HostedStartup:
      ++startup;
      ++count;
      continue;
    case MirBodyKind::Function:
      if (isOmitted(hir.findFunctionInstance(address.owner)))
        return false;
      defines = mir.findFunctionInstance(address.owner)->definitionKind ==
                MirDefinitionKind::Source;
      break;
    case MirBodyKind::Constructor: {
      if (isOmitted(hir.findConstructorInstance(address.owner)))
        return false;
      const auto *ctor = mir.findConstructorInstance(address.owner);
      defines = ctor->definitionKind == MirDefinitionKind::Source;
      initializes = defines && std::ranges::any_of(ctor->initializers,
                                                   regions::needsInstruction);
      break;
    }
    case MirBodyKind::Destructor:
      if (isOmitted(hir.findDestructorInstance(address.owner)))
        return false;
      defines = mir.findDestructorInstance(address.owner)->definitionKind ==
                MirDefinitionKind::Source;
      break;
    case MirBodyKind::Module:
    case MirBodyKind::FieldInitializers:
    case MirBodyKind::StaticFieldInitializers:
    case MirBodyKind::ThreadLocalInitializer:
    case MirBodyKind::Lambda:
      break;
    }
    if (!defines)
      continue;
    ++count;
    if (judged.erase({address.kind, address.owner}))
      continue;
    if (initializes || std::ranges::any_of(body->blocks, [](const auto &block) {
          return !block.instructions.empty() ||
                 block.terminator.value.has_value();
        }))
      return false;
    ++empty;
  }
  if (!judged.empty() || !count || count != report.programBodies)
    return false;
  for (const auto &address : report.unjudged)
    if (address.kind != MirBodyKind::HostedStartup ||
        !findMirBody(mir, address))
      return false;
  for (const auto &[reason, n] : report.skipped) {
    if (!n)
      continue;
    if (reason == "empty" && n == empty)
      empty = 0;
    else if (reason == "startup" && n == startup)
      startup = 0;
    else
      return false;
  }
  return !empty && !startup;
}
} // namespace

std::vector<Diagnostic>
regionCheckDiagnostics(const RegionCheckReport &report, const HirProgram &hir,
                       const MirProgram &mir, const SourceManager &sources,
                       std::string_view compilation, bool proofHints) {
  const SourceSpan entry{std::string(compilation), 0, 0, 1};
  if (const auto internal = regionInternalErrors(report); !internal.empty())
    return {makeDiagnostic("GTI-B0001", DiagnosticPhase::Backend, entry,
                           "Internal compiler error in the lifetime checker. " +
                               internal)};
  std::vector<Diagnostic> result;
  if (!complete(report, hir, mir))
    result.push_back(makeDiagnostic(DiagnosticId::RegionProofIncomplete, entry,
                                    {"the complete program"}));
  const auto column = [&](const std::optional<SourceSpan> &span) {
    return span && sources.find(span->source) ? sources.locate(*span).column
                                              : 0;
  };
  for (const auto &body : report.bodies) {
    if (body.verdict == RegionVerdict::Accepted && body.row.determined &&
        body.errors.empty() && body.unsupported.empty())
      continue;
    const auto site = body.missingConstant.value_or(
        regionDeclaration(hir, body.address).value_or(entry));
    const auto identify = [&] {
      return "region-proof " +
             formatRegionProofIdentity(body.address, compilation);
    };
    if (body.verdict != RegionVerdict::Rejected || body.errors.empty()) {
      auto diagnostic =
          makeDiagnostic(DiagnosticId::RegionProofIncomplete, site,
                         {body.name.empty() ? "this body" : body.name});
      if (!body.unsupported.empty())
        diagnostic.hints.push_back("The checker could not resolve " +
                                   body.unsupported.begin()->first + ".");
      if (proofHints && body.verdict == RegionVerdict::Unsupported)
        diagnostic.hints.push_back(identify() + " verdict=unsupported");
      result.push_back(std::move(diagnostic));
      continue;
    }
    // One error for each conflict and origin, as in formatRegionReport. A
    // cleanup may contain several accesses at that same pair of positions.
    using Site = std::tuple<std::string_view, std::string, int, std::size_t,
                            std::string, int, std::size_t>;
    std::map<Site, std::size_t> seen;
    std::vector<const RegionCheckError *> shortest;
    for (const RegionCheckError &error : body.errors) {
      const auto primary = error.source.value_or(site);
      Site where{error.kind,
                 primary.source,
                 primary.line,
                 column(error.source),
                 error.borrow ? error.borrow->source : "",
                 error.borrow ? error.borrow->line : 0,
                 column(error.borrow)};
      auto [it, first] = seen.emplace(std::move(where), shortest.size());
      if (first)
        shortest.push_back(&error);
      else if (error.path.size() < shortest[it->second]->path.size())
        shortest[it->second] = &error;
    }
    for (const RegionCheckError *chosen : shortest) {
      const RegionCheckError &error = *chosen;
      const auto primary = error.source.value_or(site);
      const auto borrowLine = error.borrow ? error.borrow->line : 0;
      const auto borrowColumn = column(error.borrow);
      const DiagnosticId id =
          error.kind == "relation-missing" ? DiagnosticId::LifetimeRelationship
          : error.kind == "lifetime-too-short" || error.kind == "not-static"
              ? DiagnosticId::RegionBorrowEscape
              : DiagnosticId::RegionBorrowConflict;
      auto diagnostic = makeDiagnostic(id, primary, {conflictMessage(error)});
      if (error.borrow && *error.borrow != primary)
        diagnostic.related.push_back(
            {*error.borrow,
             error.kind == "relation-missing" || error.kind == "not-static"
                 ? "The lifetime requirement originates here."
                 : "The borrow starts here."});
      for (const auto &step : error.path) {
        const std::string through =
            "The borrow flows through " + step.what + ".";
        if (step.source) {
          if (diagnostic.related.empty() ||
              diagnostic.related.back().span != *step.source ||
              diagnostic.related.back().message != through)
            diagnostic.related.push_back({*step.source, through});
        } else if (diagnostic.hints.empty() ||
                   diagnostic.hints.back() != through)
          diagnostic.hints.push_back(through);
      }
      if (proofHints)
        diagnostic.hints.push_back(
            identify() + " verdict=rejected kind=" + std::string(error.kind) +
            " borrow-line=" + std::to_string(borrowLine) +
            " borrow-column=" + std::to_string(borrowColumn) + " borrow-file=" +
            regionProofFile(error.borrow ? error.borrow->source : ""));
      result.push_back(std::move(diagnostic));
    }
  }
  return result;
}
} // namespace lang
