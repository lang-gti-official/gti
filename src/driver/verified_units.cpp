#include "verified_units.h"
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
    if (!function || !function->body() || function->isConstexpr() ||
        function->isVirtual() || function->isOverride() || function->isPure() ||
        function->isMacro() || function->isProceduralMacro() ||
        !function->genericParameters().empty() || function->definitionOwner() ||
        function->hasCLinkage() || function->operatorName() ||
        function->runtimeBinding() || function->name().generated ||
        function->name().expansion)
      continue;
    const auto &extent = function->body()->extent();
    if (!extent || extent->source != path || extent->start < cursor ||
        extent->start >= extent->end || extent->end > source.size() ||
        source[extent->start] != '{' || source[extent->end - 1] != '}')
      return false;
    identity.add("before-body", source.substr(cursor, extent->start - cursor));
    cursor = extent->end;
  }
  return true;
}

} // namespace

void VerifiedUnitQueries::schedule(FrontendResult &parsed) {
  if (!parsed.sourceValid || !parsed.syntaxValid ||
      !parsed.diagnostics.empty() || inputs.materials.units.size() > maxEntries)
    return;
  const auto &graph = parsed.sourceGraph;
  const auto declarations = std::span(parsed.program.declarations());
  auto projection = inputs.materials;
  constexpr std::size_t digestSize = 64;
  std::string hashes;
  for (auto &record : projection.units) {
    const auto *unit = graph.findUnit(record.id);
    if (!unit || record.id >= inputs.localById.size() ||
        record.sha256.size() != digestSize)
      return;
    hashes += record.sha256;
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
    record.sha256 = identity.finish();
    record.bytes = 0;
  }
  const auto outline = buildSourceMaterialsSha256(projection);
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
    std::vector<bool> fixed(importers.size());
    std::vector<SourceUnitId> work;
    for (const auto &record : inputs.materials.units) {
      if (inputs.localById[record.id])
        work.push_back(record.id);
      else
        fixed[record.id] = true;
    }
    while (!work.empty()) {
      const auto id = work.back();
      work.pop_back();
      for (auto importer : importers[id])
        if (fixed[importer]) {
          fixed[importer] = false;
          work.push_back(importer);
        }
    }
    evaluations->prepare(outline, std::move(fixed), previousEvaluations);
    previousEvaluations.clear();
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
