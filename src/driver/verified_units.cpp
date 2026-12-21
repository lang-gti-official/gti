#include "verified_units.h"
#include "gti/application_comparison.h"
#include "gti/frontend.h"
#include "gti/lexer.h"
#include "gti/staged_dependency_cache.h"

#include <algorithm>
#include <span>

namespace lang::driver::detail {
namespace {

constexpr std::size_t maxEntries = 65536;

bool hasDirectives(const std::string &source) {
  if (source.find('#') == std::string::npos)
    return false;
  Lexer lexer;
  const auto tokens = lexer.scan(source);
  return lexer.hadError() ||
         std::ranges::any_of(tokens, [](const Token &token) {
           return token.lexeme.starts_with('#');
         });
}

// Frame the exact bytes between ordinary function bodies. Only the parser
// identifies a replaceable region. Keep signatures, initializers, templates,
// dispatch, foreign definitions and compile-time code in the shared identity.
bool addDeclarations(IdentityBuilder &identity, std::string_view path,
                     std::string_view source,
                     std::span<const StmtPtr> declarations,
                     std::size_t &cursor) {
  for (const auto &statement : declarations) {
    if (const auto *space = stmtAs<NamespaceDecl>(statement.get())) {
      if (!addDeclarations(identity, path, source, space->declarations(),
                           cursor))
        return false;
      continue;
    }
    if (const auto *owner = stmtAs<ClassDecl>(statement.get())) {
      if ((owner->kind() == ClassKind::Class ||
           owner->kind() == ClassKind::Struct) &&
          owner->bases().empty() && owner->genericParameters().empty() &&
          !owner->isExactSpecialization() &&
          owner->genericArgumentPatterns().empty() &&
          !addDeclarations(identity, path, source, owner->members(), cursor))
        return false;
      continue;
    }
    const auto *function = stmtAs<FunctionDecl>(statement.get());
    if (!function || !separateApplicationBody(*function))
      continue;
    if (!validApplicationExtent(*function, path, source, cursor))
      return false;
    const auto &extent = function->body()->extent();
    identity.add("before-body", source.substr(cursor, extent->start - cursor));
    cursor = extent->end;
  }
  return true;
}

} // namespace

void VerifiedUnitQueries::schedule(FrontendResult &parsed) {
  // A widened edit or fallback runs the frontend again. Only the original
  // authenticated inputs survive. Even an early return must discard the
  // previous attempt's eligibility and unpublished results.
  current.clear();
  sourceOutline.clear();
  preferredSources = retriedSources = false;
  reused = 0;
  if (evaluations)
    *evaluations = {};
  if (!parsed.sourceValid || !parsed.syntaxValid ||
      !parsed.diagnostics.empty() || inputs.materials.units.size() > maxEntries)
    return;
  const auto &graph = parsed.sourceGraph;
  const auto declarations = std::span(parsed.program.declarations());
  auto projection = inputs.materials;
  std::vector<bool> whole(graph.sourceUnits().size() + 1);
  constexpr std::size_t digestSize = 64;
  std::string hashes;
  for (auto &record : projection.units) {
    const auto *unit = graph.findUnit(record.id);
    if (!unit || record.id >= inputs.localById.size() ||
        record.sha256.size() != digestSize)
      return;
    hashes += record.sha256;
    whole[record.id] = !unit->entry;
    if (!inputs.localById[record.id] || unit->prelude ||
        unit->compiledScalarInterface || unit->compiledTemplate)
      continue;
    const auto &path = inputs.pathsById[record.id];
    const auto *source = parsed.sources.find(path);
    if (!source || hasDirectives(*source) ||
        unit->declarationStart > declarations.size() ||
        unit->declarationCount > declarations.size() - unit->declarationStart)
      continue;
    IdentityBuilder identity;
    std::size_t cursor = 0;
    if (!addDeclarations(identity, path, *source,
                         declarations.subspan(unit->declarationStart,
                                              unit->declarationCount),
                         cursor) ||
        !cursor)
      continue;
    identity.add("after-bodies", std::string_view(*source).substr(cursor));
    whole[record.id] = false;
    record.sha256 = identity.finish();
    record.bytes = 0;
  }
  const auto outline = buildSourceMaterialsSha256(projection);
  sourceOutline = outline;
  current = outline + hashes;

  // Every importer of a changed unit is affected, transitively, even if its
  // own source did not change. Interface and implementation form one unit
  // for this purpose. Reachable bodies are always lowered in this build.
  std::vector<std::vector<SourceUnitId>> importers(graph.sourceUnits().size() +
                                                   1);
  for (const auto &edge : graph.dependencyEdges())
    importers[edge.target].push_back(edge.source);
  for (const auto &pair : graph.moduleImplementations()) {
    importers[pair.interfaceUnit].push_back(pair.implementationUnit);
    importers[pair.implementationUnit].push_back(pair.interfaceUnit);
  }
  // Keep every path back to editable application code out of the frozen
  // environment, including implementation peers and indirect imports.
  if (evaluations) {
    // For programs only, an imported local module can also qualify when
    // the outline includes all its bytes. Both proofs must exclude every
    // transitive importer of an unproven unit, including implementation peers.
    const auto closeImports = [&](std::vector<bool> &eligible) {
      std::vector<SourceUnitId> work;
      for (const auto &unit : graph.sourceUnits())
        if (!eligible[unit.id])
          work.push_back(unit.id);
      while (!work.empty()) {
        const auto id = work.back();
        work.pop_back();
        for (auto importer : importers[id])
          if (eligible[importer]) {
            eligible[importer] = false;
            work.push_back(importer);
          }
      }
    };
    std::vector<bool> fixed(importers.size());
    for (const auto &record : inputs.materials.units)
      fixed[record.id] = !inputs.localById[record.id];
    closeImports(fixed);
    closeImports(whole);
    evaluations->prepare(outline, std::move(fixed), previousEvaluations,
                         std::move(whole));
    if (previousObservedExpansions) {
      std::vector<bool> independent(importers.size());
      for (const auto &unit : graph.sourceUnits())
        independent[unit.id] = unit.stagedMacroCallsKnownAbsent;
      closeImports(independent);
      // Prelude declarations can be visible without an explicit import.
      if (std::ranges::any_of(graph.preludeRoots(), [&](SourceUnitId prelude) {
            return !independent[prelude];
          }))
        independent.clear();
      evaluations->prepareObservedExpansions(*previousObservedExpansions,
                                             std::move(independent));
    }
    std::vector<StagedDependencyCache::ProjectUnit> projectUnits(
        importers.size());
    for (const auto &record : inputs.materials.units)
      projectUnits[record.id].sourceDigest = record.sha256;
    for (const auto &edge : graph.dependencyEdges())
      projectUnits[edge.source].dependencies.push_back(edge.target);
    for (const auto &pair : graph.moduleImplementations()) {
      projectUnits[pair.interfaceUnit].dependencies.push_back(
          pair.implementationUnit);
      projectUnits[pair.implementationUnit].dependencies.push_back(
          pair.interfaceUnit);
    }
    evaluations->setProjectUnits(std::move(projectUnits));
  }
  if (previous.size() != current.size() || !previous.starts_with(outline))
    return;
  std::vector<bool> affected(importers.size());
  std::vector<SourceUnitId> pending;
  std::size_t offset = outline.size();
  for (const auto &record : inputs.materials.units) {
    if (previous.compare(offset, digestSize, record.sha256) != 0)
      pending.push_back(record.id);
    offset += digestSize;
  }
  while (!pending.empty()) {
    const auto id = pending.back();
    pending.pop_back();
    if (affected[id])
      continue;
    affected[id] = true;
    pending.insert(pending.end(), importers[id].begin(), importers[id].end());
  }
  for (const auto &unit : graph.sourceUnits()) {
    if (!affected[unit.id] && !unit.entry && !unit.verifiedPackageBodies &&
        !graph.isCompilerTrusted(unit.id) && unit.declarationCount) {
      parsed.sourceGraph.markVerifiedProjectBodies(unit.id);
      ++reused;
    }
  }
}

} // namespace lang::driver::detail
