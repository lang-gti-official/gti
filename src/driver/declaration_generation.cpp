#include "gti/driver/declaration_generation.h"

#include "build_source_identity.h"
#include "gti/driver/project_facts.h"
#include "gti/frontend.h"
#include "gti/source_loader.h"
#include "gti/support.h"

#include <algorithm>
#include <atomic>
#include <iterator>
#include <map>
#include <ranges>
#include <set>
#include <utility>

namespace lang::driver {
namespace {

using SourceOverlays = std::unordered_map<std::string, std::string>;

bool hasRole(const std::vector<std::string> &roles, std::string_view role) {
  return std::ranges::find(roles, role) != roles.end();
}

FunctionContractQuery
contractQuery(const ProjectDeclarationGenerator &generator,
              const ProjectGeneratorMarker &marker) {
  return {.modules = generator.sourceModules,
          .attributeModule = marker.module,
          .attributeName = marker.name};
}

using ProducerRule = std::pair<std::string, ContractNominalType>;

struct ProducerCandidate {
  SourceSpan declaration;
  std::string signature;
  std::set<ProducerRule> rules;
};

struct ProducerWorld {
  const FrontendResult *interface;
  std::string target;
  std::map<std::string, ProducerCandidate> candidates;
};

std::vector<PackageSourceRoot>
generatorSourceRoots(const std::vector<PackageSourceRoot> &buildRoots,
                     std::string_view alias) {
  const auto &caller = buildRoots.front();
  const auto dependency =
      std::ranges::find_if(caller.dependencies, [&](const auto &edge) {
        return edge.alias == alias;
      });
  if (dependency == caller.dependencies.end())
    return {};
  PackageSourceRoot owner{.identity = caller.identity,
                          .name = caller.name,
                          .packageRoot = caller.packageRoot,
                          .sourceRoot = caller.sourceRoot,
                          .dependencies = {*dependency},
                          .packageVersion = caller.packageVersion};
  std::set<std::string> visited;
  std::vector<std::string> pending{dependency->targetIdentity};
  while (!pending.empty()) {
    auto identity = std::move(pending.back());
    pending.pop_back();
    if (!visited.insert(identity).second)
      continue;
    const auto root =
        std::ranges::find(buildRoots, identity, &PackageSourceRoot::identity);
    if (root != buildRoots.end())
      for (const auto &edge : root->dependencies)
        pending.push_back(edge.targetIdentity);
  }
  std::vector<PackageSourceRoot> result{std::move(owner)};
  for (const auto &root : buildRoots | std::views::drop(1))
    if (visited.contains(root.identity))
      result.push_back(root);
  return result;
}

void appendSources(SourceManager &into, const SourceManager &from) {
  for (const auto &name : from.names())
    if (!into.find(name))
      into.set(name, *from.find(name));
}

FrontendOptions collectionOptions(const FrontendOptions &destination) {
  return {.target = destination.target,
          .configurationFlags = destination.configurationFlags,
          .declaredConfigurationFlags = destination.declaredConfigurationFlags,
          .environment = destination.environment,
          .limits = destination.limits,
          .declarationsOnly = true,
          .stopAfter = FrontendPhase::Semantics,
          .toolingOccurrences = false,
          .cancellation = destination.cancellation,
          .cache = destination.cache,
          .suggestIncludes = false};
}

bool checked(const FrontendResult &frontend) {
  return frontend.sourceValid && frontend.syntaxValid &&
         frontend.semanticValid && !hasErrorDiagnostics(frontend.diagnostics);
}

Diagnostic registrationError(SourceSpan source, std::string message) {
  return makeDiagnostic("GTI-B1005", DiagnosticPhase::Driver, std::move(source),
                        std::move(message));
}

void validateProducerRoles(const ProjectGenerationPlan &plan,
                           const std::vector<ProducerWorld> &worlds,
                           std::vector<Diagnostic> &diagnostics) {
  std::map<std::string, ProducerCandidate> candidates;
  std::map<std::string, std::vector<SourceSpan>> exclusions;
  std::map<std::string, std::set<ProducerRule>> retained;
  for (const auto &world : worlds) {
    for (const auto &[key, candidate] : world.candidates) {
      auto [existing, inserted] = candidates.try_emplace(key, candidate);
      if (!inserted)
        existing->second.rules.insert(candidate.rules.begin(),
                                      candidate.rules.end());
    }
    std::set<std::string> excluded;
    for (const auto &entry : plan.registrations) {
      const auto &registration = entry.manifest;
      const auto role = std::ranges::find(registration.roles, world.target,
                                          &ProjectGeneratorRole::target);
      if (role == registration.roles.end())
        continue;
      for (const auto &marker : registration.markers) {
        if (hasRole(marker.producers, role->role))
          continue;
        auto observed = discoverFunctionContracts(
            *world.interface, contractQuery(registration, marker));
        if (!observed.succeeded()) {
          for (auto &diagnostic : observed.diagnostics) {
            diagnostic.related.push_back(
                {marker.declaration,
                 "Required generator marker registration."});
            diagnostics.push_back(std::move(diagnostic));
          }
          continue;
        }
        for (const auto &function : observed.snapshot->functions) {
          if (!world.candidates.contains(function.identity))
            continue;
          auto &spans = exclusions[function.identity];
          if (std::ranges::find(spans, marker.declaration) == spans.end())
            spans.push_back(marker.declaration);
          excluded.insert(function.identity);
        }
      }
    }
    for (const auto &[key, candidate] : world.candidates)
      if (!excluded.contains(key)) {
        auto &rules = retained[key];
        rules.insert(candidate.rules.begin(), candidate.rules.end());
      }
  }
  for (const auto &[key, candidate] : candidates) {
    if (std::ranges::includes(retained[key], candidate.rules))
      continue;
    auto diagnostic = registrationError(
        candidate.declaration,
        "No producer role satisfies all registered markers on '" +
            candidate.signature + "'.");
    for (const auto &marker : exclusions[key])
      diagnostic.related.push_back(
          {marker, "Producer roles are selected here."});
    diagnostics.push_back(std::move(diagnostic));
  }
}

// Freeze generator source bytes when computing artifact identity. The same
// source overlays are used later for every invocation of this registration.
void loadGeneratorSources(DeclarationGenerationRegistration &resolved,
                          const ProjectGenerationPlan::Registration &entry,
                          const FrontendOptions &options,
                          const StandardLibraryLayout &library,
                          const SourceOverlays &overlays,
                          PreparedProjectGeneration &prepared,
                          detail::IdentityBuilder &identity) {
  if (entry.compileTimeSources.empty()) {
    prepared.diagnostics.push_back(registrationError(
        entry.manifest.declaration,
        "Unable to resolve build dependency '" + entry.manifest.dependency +
            "' for declaration generator '" + entry.manifest.name + "'."));
    return;
  }
  // The synthetic caller belongs to the application package so an explicit
  // std.macro caller-package read sees its tracked inputs.
  const auto importSource = "import " + resolved.module + ";\n";
  SourceLoader loader;
  loader.setDeclarationGenerationInputs(true);
  loader.setCompileLimits(options.limits, [&] {
    return options.cancellation &&
           options.cancellation->load(std::memory_order_relaxed);
  });
  auto graph = loader.load(
      resolved.entry, importSource, {library.prelude}, overlays, {library.root},
      std::nullopt, entry.compileTimeSources, options.target,
      options.configurationFlags, options.declaredConfigurationFlags);
  if (loader.hadError()) {
    appendSources(prepared.sources, loader.sources());
    prepared.diagnostics.insert(prepared.diagnostics.end(),
                                loader.errors().begin(), loader.errors().end());
    prepared.diagnostics.push_back(
        registrationError(entry.manifest.declaration,
                          "Cannot load the declared module for generator '" +
                              resolved.name + "'."));
    return;
  }
  SourceOverlays frozen;
  std::map<std::filesystem::path, std::shared_ptr<const std::string>> embedded;
  for (const auto &unit : graph.sourceUnits()) {
    if (unit.entry)
      continue;
    const auto path = unit.path.string();
    const auto *text = loader.sources().find(path);
    if (!text)
      continue;
    identity.add("generator-source-owner", unit.packageIdentity.value_or(""));
    identity.add("generator-source-path", unit.path.generic_string());
    identity.add("generator-source-text", *text);
    prepared.inputs.push_back(unit.path);
    prepared.sources.set(path, *text);
    if (!graph.isCompilerTrusted(unit.id))
      frozen.emplace(path, *text);
    for (const auto &file : unit.embeddedFiles) {
      identity.add("generator-embedded-path", file.path.generic_string());
      if (file.bytes)
        identity.add("generator-embedded-contents", *file.bytes);
      embedded.try_emplace(file.path, file.bytes);
      prepared.inputs.push_back(file.path);
    }
  }
  for (const auto &edge : graph.imports()) {
    identity.add("generator-import-requester", edge.requester);
    identity.add("generator-import-spelling", edge.spelling);
    identity.add("generator-import-target", edge.target.value_or(0));
  }
  resolved.loadGenerator =
      [library, roots = entry.compileTimeSources, frozen = std::move(frozen),
       embedded = std::move(embedded),
       declaration = entry.manifest.declaration](
          const std::filesystem::path &path, std::string_view source,
          const FrontendOptions &invocation) {
        auto result = Frontend(invocation)
                          .analyze(path, std::string(source), {library.prelude},
                                   frozen, {library.root}, roots);
        for (const auto &unit : result.sourceGraph.sourceUnits()) {
          for (const auto &file : unit.embeddedFiles) {
            const auto expected = embedded.find(file.path);
            if (expected == embedded.end() ||
                bool(expected->second) != bool(file.bytes) ||
                (file.bytes && *expected->second != *file.bytes)) {
              result.diagnostics.push_back(registrationError(
                  declaration, "A generator's embedded input changed during "
                               "declaration generation."));
              return result;
            }
          }
        }
        return result;
      };
}

void addInterfaceInputs(PreparedProjectGeneration &prepared,
                        const FrontendResult &result) {
  appendSources(prepared.sources, result.sources);
  for (const auto &unit : result.sourceGraph.sourceUnits()) {
    if (!result.sourceGraph.isCompilerTrusted(unit.id))
      prepared.inputs.push_back(unit.path);
    for (const auto &file : unit.embeddedFiles)
      prepared.inputs.push_back(file.path);
  }
  if (const auto *snapshot = result.sourceGraph.macroInputs()) {
    const auto inputs = snapshot->hostInputs();
    for (const auto &input : inputs)
      prepared.inputs.push_back(input.root / input.path);
    prepared.macroInputs.insert(prepared.macroInputs.end(), inputs.begin(),
                                inputs.end());
  }
}

} // namespace

bool ProjectGenerationPlan::appliesTo(std::string_view target) const {
  return std::ranges::any_of(registrations, [&](const auto &registration) {
    return std::ranges::find(registration.manifest.roles, target,
                             &ProjectGeneratorRole::target) !=
           registration.manifest.roles.end();
  });
}

std::shared_ptr<const ProjectGenerationPlan>
projectGenerationPlan(const ProjectWorkspace &workspace) {
  const auto &owner = workspace.selectedPackage();
  const auto &manifest = owner.manifest;
  if (manifest.declarationGenerators().empty())
    return {};
  const auto buildRoots = workspace.buildProgramSourceRoots(owner);
  auto plan = std::make_shared<ProjectGenerationPlan>();
  plan->packageRoot = manifest.packageRoot();
  plan->packageName = manifest.package().name;
  for (const auto &registration : manifest.declarationGenerators())
    plan->registrations.push_back(
        {registration,
         generatorSourceRoots(buildRoots, registration.dependency)});
  return plan;
}

PreparedProjectGeneration prepareProjectDeclarationGeneration(
    FrontendOptions &options, const ProjectGenerationPlan &plan,
    std::string_view targetName, std::string_view profileName,
    const std::filesystem::path &targetEntry,
    const std::vector<PackageSourceRoot> &destinationSources,
    const StandardLibraryLayout &library, const SourceOverlays &overlays) {
  PreparedProjectGeneration prepared;
  if (!plan.appliesTo(targetName))
    return prepared;
  const PhaseTimeScope preparation("gti-declaration-contracts", targetName);
  detail::IdentityBuilder identity;
  identity.add("schema", "project-declaration-generation-v1");
  const auto analyze = [&](const auto &entry, const auto &sources,
                           const FrontendOptions &collection) {
    return Frontend(collection)
        .analyze(entry, std::nullopt, {library.prelude}, overlays,
                 {library.root}, sources);
  };
  auto destination =
      analyze(targetEntry, destinationSources, collectionOptions(options));
  prepared.cancelled = destination.cancelled;
  if (prepared.cancelled)
    return prepared;
  addInterfaceInputs(prepared, destination);
  if (!checked(destination)) {
    prepared.diagnostics = std::move(destination.diagnostics);
    for (auto &diagnostic : prepared.diagnostics) {
      if (diagnostic.severity != DiagnosticSeverity::Error)
        continue;
      for (const auto &entry : plan.registrations)
        if (std::ranges::find(entry.manifest.roles, targetName,
                              &ProjectGeneratorRole::target) !=
            entry.manifest.roles.end())
          diagnostic.related.push_back({entry.manifest.declaration,
                                        "Collecting the inputs of generator '" +
                                            entry.manifest.name + "'."});
      diagnostic.hints.push_back("Required interfaces must resolve before "
                                 "declaration generators run.");
    }
    return prepared;
  }

  std::map<std::pair<std::string, std::string>, FrontendResult> peers;
  const auto peer =
      [&](const ProjectGeneratorRole &role) -> const FrontendResult * {
    if (role.target == targetName)
      return &destination;
    const auto key = std::pair{role.target, role.environment.value_or("")};
    if (const auto cached = peers.find(key); cached != peers.end())
      return &cached->second;
    const ProjectSelection selection{
        .environment = role.environment,
        .target = role.environment ? std::nullopt : std::optional(role.target)};
    auto project =
        resolveProjectFacts(plan.packageRoot, plan.packageName, {}, selection);
    if (!project.succeeded()) {
      appendSources(prepared.sources, project.sources);
      prepared.diagnostics.insert(
          prepared.diagnostics.end(),
          std::make_move_iterator(project.diagnostics.begin()),
          std::make_move_iterator(project.diagnostics.end()));
      return nullptr;
    }
    const auto &facts = *project.facts;
    const auto *target = facts.findTarget(role.target);
    const auto config = facts.analysisConfiguration(
        profileName, options.target, RuntimeProfile::Hosted, role.target);
    if (!config || !target)
      return nullptr;
    identity.add("peer-target", role.target);
    identity.add("peer-environment", role.environment.value_or(""));
    identity.add("peer-project-model", facts.modelIdentity());
    for (const auto &flag : config->configurationFlags())
      identity.add("peer-configuration-flag", flag);
    auto collection = collectionOptions(options);
    collection.environment = target->environment;
    collection.target = config->target();
    collection.configurationFlags = config->configurationFlags();
    collection.declaredConfigurationFlags =
        config->declaredConfigurationFlags();
    auto frontend =
        analyze(target->root, facts.packageSourceRoots(), collection);
    prepared.cancelled |= frontend.cancelled;
    if (frontend.cancelled)
      return nullptr;
    addInterfaceInputs(prepared, frontend);
    return &peers.emplace(key, std::move(frontend)).first->second;
  };

  std::vector<DeclarationGenerationRegistration> registrations;
  std::vector<ProducerWorld> worlds;
  std::map<std::string, SourceSpan> requiredProviders;
  for (const auto &entry : plan.registrations) {
    const auto &registration = entry.manifest;
    const auto role = std::ranges::find(registration.roles, targetName,
                                        &ProjectGeneratorRole::target);
    if (role == registration.roles.end())
      continue;
    DeclarationGenerationRegistration resolved{
        .name = registration.name,
        .role = role->role,
        .module = registration.module,
        .generator = registration.function,
        .entry =
            plan.packageRoot / (".gti-generator-" + registration.name + ".gti"),
        .modules = registration.sourceModules};
    identity.add("registration", resolved.name);
    identity.add("destination-role", resolved.role);
    identity.add("generator-import", resolved.module);
    identity.add("generator-function", resolved.generator);
    for (const auto &module : resolved.modules)
      identity.add("selected-module", module);
    for (const auto &marker : registration.markers) {
      identity.add("marker-import", marker.module);
      identity.add("marker-name", marker.name);
      for (const auto &producer : marker.producers)
        identity.add("producer-role", producer);
      for (const auto &provider : marker.providers)
        identity.add("provider-role", provider);
      const auto query = contractQuery(registration, marker);
      const auto discover = [&](const FrontendResult &interface) {
        auto observation = discoverFunctionContracts(interface, query);
        for (auto &diagnostic : observation.diagnostics) {
          diagnostic.related.push_back(
              {marker.declaration, "Required generator marker registration."});
          prepared.diagnostics.push_back(std::move(diagnostic));
        }
        return std::move(observation.snapshot);
      };
      auto local = discover(destination);
      if (!local)
        continue;
      resolved.markers.push_back(
          {local->marker, marker.producers, marker.providers});
      using Observation = std::pair<const FunctionContract *, std::string_view>;
      std::map<std::string, std::vector<Observation>> observed;
      const auto first = resolved.contracts.size();
      for (const auto &candidate : registration.roles) {
        const auto *interface = peer(candidate);
        if (prepared.cancelled)
          return prepared;
        if (!interface || !checked(*interface)) {
          if (interface) {
            for (auto diagnostic : interface->diagnostics) {
              if (diagnostic.severity != DiagnosticSeverity::Error)
                continue;
              diagnostic.related.push_back(
                  {registration.declaration,
                   "Collecting contracts for generator '" + registration.name +
                       "' in role '" + candidate.role + "'."});
              diagnostic.hints.push_back("Required interfaces must resolve "
                                         "before declaration generators run.");
              prepared.diagnostics.push_back(std::move(diagnostic));
            }
          } else {
            prepared.diagnostics.push_back(registrationError(
                registration.declaration,
                "Cannot resolve peer target '" + candidate.target +
                    "' for generator '" + registration.name + "'."));
          }
          continue;
        }
        auto snapshot =
            interface == &destination ? std::move(local) : discover(*interface);
        if (!snapshot)
          continue;
        if (snapshot->marker != resolved.markers.back().type) {
          prepared.diagnostics.push_back(registrationError(
              marker.declaration,
              "Marker '" + marker.name +
                  "' resolves to a different declaration in role '" +
                  candidate.role + "'."));
          continue;
        }
        const bool producer = hasRole(marker.producers, candidate.role);
        if (producer && interface != &destination) {
          auto diagnostics = validateFunctionContracts(destination, *snapshot);
          prepared.diagnostics.insert(
              prepared.diagnostics.end(),
              std::make_move_iterator(diagnostics.begin()),
              std::make_move_iterator(diagnostics.end()));
        }
        identity.add("contract-role", candidate.role);
        identity.add("contract-key", snapshot->key);
        if (producer && !snapshot->functions.empty()) {
          auto found =
              std::ranges::find(worlds, interface, &ProducerWorld::interface);
          auto &world = found == worlds.end()
                            ? worlds.emplace_back(
                                  ProducerWorld{interface, candidate.target})
                            : *found;
          for (const auto &function : snapshot->functions) {
            auto &selected =
                world.candidates
                    .try_emplace(function.identity, function.source,
                                 function.signature)
                    .first->second;
            selected.rules.emplace(registration.name, snapshot->marker);
          }
        }
        for (const auto &function : snapshot->functions)
          identity.add("contract-source-signature", function.signatureSource);
        resolved.contracts.push_back({candidate.role, std::move(*snapshot)});
      }
      for (std::size_t index = first; index < resolved.contracts.size();
           ++index)
        for (const auto &function :
             resolved.contracts[index].snapshot.functions)
          observed[function.identity].emplace_back(
              &function, resolved.contracts[index].role);
      for (const auto &[key, declarations] : observed) {
        const auto producer =
            std::ranges::find_if(declarations, [&](const auto &declaration) {
              return hasRole(marker.producers, declaration.second);
            });
        const auto *function = declarations.front().first;
        if (producer == declarations.end()) {
          auto diagnostic = registrationError(
              function->source, "No producer role retains declaration '" +
                                    function->signature + "' for generator '" +
                                    registration.name + "'.");
          diagnostic.related.push_back(
              {marker.declaration, "Producer roles are selected here."});
          prepared.diagnostics.push_back(std::move(diagnostic));
          continue;
        }
        if (declarations.size() > 1) {
          const auto checked = functionContractJson(*producer->first);
          for (const auto &[other, otherRole] : declarations) {
            if (other == producer->first ||
                functionContractJson(*other) == checked)
              continue;
            auto diagnostic = registrationError(
                other->source, "Role '" + std::string(otherRole) +
                                   "' changes the checked contract for '" +
                                   producer->first->signature + "'.");
            diagnostic.related.push_back(
                {producer->first->source, "Producer role '" +
                                              std::string(producer->second) +
                                              "' declares it here."});
            prepared.diagnostics.push_back(std::move(diagnostic));
          }
        }
        if (hasRole(marker.providers, resolved.role)) {
          if (const auto [previous, unique] =
                  requiredProviders.try_emplace(key, marker.declaration);
              !unique) {
            auto diagnostic = registrationError(
                marker.declaration,
                "Two registrations promise an implementation for '" +
                    function->signature + "' in role '" + resolved.role + "'.");
            diagnostic.related.push_back(
                {previous->second, "Previous provider registration."});
            prepared.diagnostics.push_back(std::move(diagnostic));
          }
        }
      }
    }
    loadGeneratorSources(resolved, entry, options, library, overlays, prepared,
                         identity);
    registrations.push_back(std::move(resolved));
  }
  if (!hasErrorDiagnostics(prepared.diagnostics))
    validateProducerRoles(plan, worlds, prepared.diagnostics);
  std::ranges::sort(prepared.inputs);
  prepared.inputs.erase(
      std::unique(prepared.inputs.begin(), prepared.inputs.end()),
      prepared.inputs.end());
  std::ranges::sort(prepared.macroInputs);
  prepared.macroInputs.erase(
      std::unique(prepared.macroInputs.begin(), prepared.macroInputs.end()),
      prepared.macroInputs.end());
  const auto changed = std::ranges::adjacent_find(
      prepared.macroInputs, [](const auto &left, const auto &right) {
        return left.root == right.root && left.path == right.path;
      });
  if (changed != prepared.macroInputs.end())
    prepared.diagnostics.push_back(
        registrationError({(changed->root / changed->path).string()},
                          "A tracked input changed while collecting peer "
                          "declaration contracts."));
  if (!hasErrorDiagnostics(prepared.diagnostics)) {
    options.generations = std::move(registrations);
    prepared.identity = identity.finish();
  }
  return prepared;
}

} // namespace lang::driver
