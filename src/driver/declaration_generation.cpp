#include "gti/driver/declaration_generation.h"

#include "build_source_identity.h"
#include "gti/driver/project_facts.h"
#include "gti/frontend.h"
#include "gti/lexer.h"
#include "gti/source_loader.h"
#include "gti/support.h"

#include <algorithm>
#include <atomic>
#include <iterator>
#include <map>
#include <ranges>
#include <set>
#include <tuple>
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
                          const auto &entry, const FrontendOptions &options,
                          const StandardLibraryLayout &library,
                          const SourceOverlays &overlays,
                          PreparedProjectGeneration &prepared,
                          detail::IdentityBuilder &identity,
                          const std::filesystem::path &forbiddenOutputTree = {},
                          SourceSpan *interfaceSpan = nullptr) {
  if (entry.compileTimeSources.empty()) {
    prepared.diagnostics.push_back(registrationError(
        entry.manifest.declaration,
        "Unable to resolve build dependency '" + entry.manifest.dependency +
            "' for generator '" + entry.manifest.name + "'."));
    return;
  }
  // The synthetic caller belongs to the application package so an explicit
  // std.macro caller-package read sees its tracked inputs.
  const auto importSource = "import " + resolved.module + ";\n";
  SourceLoader loader;
  loader.setDeclarationGenerationInputs(true);
  loader.setForbiddenOutputTree(forbiddenOutputTree);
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
    for (auto diagnostic : loader.errors()) {
      if (diagnostic.primary.source == resolved.entry.string())
        diagnostic.primary = entry.manifest.declaration;
      prepared.diagnostics.push_back(std::move(diagnostic));
    }
    prepared.diagnostics.push_back(
        registrationError(entry.manifest.declaration,
                          "Cannot load the declared module for generator '" +
                              resolved.name + "'."));
    return;
  }
  if (interfaceSpan) {
    for (const auto &edge : graph.imports())
      if (edge.requester == graph.entryUnit() &&
          edge.spelling == resolved.module && edge.target)
        if (const auto unit = std::ranges::find(graph.sourceUnits(),
                                                *edge.target, &SourceUnit::id);
            unit != graph.sourceUnits().end())
          *interfaceSpan = unit->moduleDeclarationSpan.value_or(
              SourceSpan{unit->path.string()});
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
    identity.add("generator-source-path",
                 forbiddenOutputTree.empty()
                     ? unit.path.generic_string()
                     : unit.packageRelativePath.value_or(
                           unit.standardLibraryName.value_or(
                               unit.path.filename().generic_string())));
    identity.add("generator-source-text", *text);
    prepared.inputs.push_back(unit.path);
    prepared.sources.set(path, *text);
    if (!graph.isCompilerTrusted(unit.id))
      frozen.emplace(path, *text);
    for (const auto &file : unit.embeddedFiles) {
      identity.add("generator-embedded-path", forbiddenOutputTree.empty()
                                                  ? file.path.generic_string()
                                                  : file.spelling);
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

struct OutputProducer {
  ProjectTrackedOutput manifest;
  DeclarationGenerationRegistration invocation;
  std::string identity;
  SourceSpan source;
};

void findOutputMacro(std::span<const StmtPtr> declarations,
                     std::string_view name, const SourceGraph &graph,
                     SourceUnitId unit, const TargetInfo &target,
                     std::vector<SourceSpan> &matches) {
  for (const auto &statement : declarations) {
    if (const auto *space = stmtAs<NamespaceDecl>(statement.get())) {
      const auto prefix = std::string(space->name().lexeme) + "::";
      if (name.starts_with(prefix))
        findOutputMacro(space->declarations(), name.substr(prefix.size()),
                        graph, unit, target, matches);
    } else if (const auto *conditional =
                   stmtAs<ConditionalStmt>(statement.get())) {
      if (const auto *branch = conditional->activeBranch(target))
        findOutputMacro(*branch, name, graph, unit, target, matches);
    } else if (const auto *function = stmtAs<FunctionDecl>(statement.get());
               function && function->name().lexeme == name &&
               function->isProceduralMacro() &&
               graph.isExported(unit, function->name().position)) {
      matches.push_back(tokenSpan(function->name()));
    }
  }
}

void resolveOutputMacro(OutputProducer &producer,
                        const FrontendOptions &options,
                        const std::filesystem::path &outputRoot,
                        PreparedProjectGeneration &prepared) {
  const auto &invocation = producer.invocation;
  if (!invocation.loadGenerator)
    return;
  auto parsing = collectionOptions(options);
  parsing.environment = {};
  parsing.stopAfter = FrontendPhase::Parsing;
  parsing.forbiddenOutputTree = outputRoot;
  const auto parsed = invocation.loadGenerator(
      invocation.entry, "import " + invocation.module + ";\n", parsing);
  if (parsed.cancelled) {
    prepared.cancelled = true;
    return;
  }
  const auto &graph = parsed.sourceGraph;
  std::vector<SourceSpan> matches;
  const auto declarations =
      std::span<const StmtPtr>(parsed.program.declarations());
  for (const auto &edge : graph.imports()) {
    if (edge.requester != graph.entryUnit() ||
        edge.spelling != invocation.module || !edge.target)
      continue;
    const auto unit =
        std::ranges::find(graph.sourceUnits(), *edge.target, &SourceUnit::id);
    if (unit != graph.sourceUnits().end() &&
        unit->declarationStart <= declarations.size() &&
        unit->declarationCount <= declarations.size() - unit->declarationStart)
      findOutputMacro(
          declarations.subspan(unit->declarationStart, unit->declarationCount),
          invocation.generator, graph, unit->id, options.target, matches);
  }
  if (matches.size() == 1 && parsed.syntaxValid && parsed.sourceValid) {
    producer.source = std::move(matches.front());
    return;
  }
  auto diagnostic = registrationError(
      producer.manifest.declaration,
      "Expected one exported procedural macro named '" + invocation.generator +
          "' in module '" + invocation.module + "'.");
  if (!producer.source.source.empty())
    diagnostic.related.push_back(
        {producer.source, "The selected producer module is here."});
  prepared.diagnostics.push_back(std::move(diagnostic));
  for (auto parseError : parsed.diagnostics) {
    if (parseError.primary.source == invocation.entry.string())
      parseError.primary = producer.manifest.declaration;
    else
      parseError.related.push_back(
          {producer.manifest.declaration, "Registered here."});
    prepared.diagnostics.push_back(std::move(parseError));
  }
}

struct OutputRow {
  std::string_view role;
  const FunctionContractSnapshot *snapshot;
  const FunctionContract *contract;
};

void writeToken(std::string &source, std::string_view text) {
  source += " \"";
  for (const char c : text) {
    switch (c) {
    case '\n':
      source += "\\n";
      break;
    case '\r':
      source += "\\r";
      break;
    case '\t':
      source += "\\t";
      break;
    case '\0':
      source += "\\0";
      break;
    case '\\':
      source += "\\\\";
      break;
    case '"':
      source += "\\\"";
      break;
    default:
      source += c;
    }
  }
  source += '"';
}

std::string markerInteger(const OutputRow &row) {
  const auto &attributes = row.contract->attributes;
  const auto attribute = std::ranges::find(attributes, row.snapshot->marker,
                                           &FunctionContractAttribute::type);
  if (attribute == attributes.end())
    return {};
  const auto &value = attribute->value;
  const auto &scalar = value.elements.empty() ? value : value.elements.front();
  const auto *integer = std::get_if<ConstantInteger>(&scalar.scalar);
  if (!integer)
    return {};
  return (integer->negative ? "-" : "") + std::to_string(integer->magnitude);
}

std::optional<std::string_view> literalText(const ExprPtr &expression) {
  const auto *literal = exprAs<LiteralExpr>(expression.get());
  if (literal)
    if (const auto *text = std::get_if<std::string>(&literal->value()))
      return *text;
  return std::nullopt;
}

const Call *operation(const Expr &expression, std::string_view name) {
  const auto *call = exprAs<Call>(&expression);
  const auto *callee = call ? exprAs<Variable>(call->callee().get()) : nullptr;
  return callee && callee->name().lexeme == name && !call->macroBang() &&
                 call->typeArguments().empty()
             ? call
             : nullptr;
}

std::optional<std::string> readOutputFiles(const Expr &expression,
                                           const ProjectTrackedOutput &manifest,
                                           TrackedOutputSet &result,
                                           std::size_t &totalBytes) {
  std::set<std::string> missing(manifest.files.begin(), manifest.files.end());
  const auto read = [&](const Expr &item) -> std::optional<std::string> {
    if (const auto *reject = operation(item, "reject");
        reject && reject->arguments().size() == 1)
      if (const auto reason = literalText(reject->arguments().front()))
        return "Producer rejected the output request. " + std::string(*reason);
    const auto *file = operation(item, "file");
    if (!file || file->arguments().size() != 2)
      return "Expected file(name, bytes) or reject(message) in the output "
             "batch.";
    const auto name = literalText(file->arguments()[0]);
    const auto bytes = literalText(file->arguments()[1]);
    if (!name || !bytes)
      return "A producer file requires literal path and byte data.";
    if (!std::ranges::binary_search(manifest.files, *name, std::less<>{}))
      return "Producer returned undeclared output '" + std::string(*name) +
             "'.";
    if (!missing.erase(std::string(*name)))
      return "Producer returned duplicate output '" + std::string(*name) + "'.";
    if (bytes->size() > kMaxTrackedOutputBytes ||
        bytes->size() > kMaxTrackedOutputTotalBytes - totalBytes)
      return "Producer exceeded the tracked output byte limit.";
    totalBytes += bytes->size();
    result.files.push_back(
        {std::string(*name), manifest.name, std::string(*bytes)});
    return std::nullopt;
  };
  if (const auto *batch = operation(expression, "outputs")) {
    for (const auto &item : batch->arguments())
      if (const auto error = read(*item))
        return error;
  } else if (const auto error = read(expression)) {
    return error;
  }
  if (!missing.empty())
    return "Producer did not return declared output '" + *missing.begin() +
           "'.";
  return std::nullopt;
}

void outputDiagnostic(FrontendResult &result, const OutputProducer &producer,
                      std::string message, const SourceSpan &producerSource) {
  auto diagnostic =
      registrationError(producer.manifest.declaration, std::move(message));
  if (!producerSource.source.empty())
    diagnostic.related.push_back(
        {producerSource, "The output producer is declared here."});
  result.diagnostics.push_back(std::move(diagnostic));
  result.semanticValid = false;
}

struct OutputInvocation {
  std::string source;
  std::string publicSnapshot;
  std::size_t end = 0;
};

OutputInvocation
makeOutputInvocation(const OutputProducer &producer,
                     const FrontendOptions &options, std::string_view target,
                     std::string_view profile, std::span<const OutputRow> rows,
                     const std::map<ContractNominalType, std::string> &types,
                     const std::set<ContractNominalType> &markers) {
  OutputInvocation request;
  auto &input = request.source;
  input = "import " + producer.invocation.module +
          ";\nbool gti_tracked_output_invocation() { return " +
          producer.invocation.generator + "!({";
  writeToken(input, target);
  writeToken(input, options.environment.selected);
  writeToken(input, options.target.arch + "-" + options.target.vendor + "-" +
                        options.target.os);
  input += " {";
  for (const auto &flag : options.configurationFlags)
    writeToken(input, flag);
  input += " } {";
  for (const auto &file : producer.manifest.files)
    writeToken(input, file);
  input += " } {";
  detail::IdentityBuilder identity;
  identity.add("schema", "gti-tracked-public-snapshot-v1");
  const auto addNominal = [&](const ContractNominalType &type) {
    identity.add("package", type.package);
    identity.add("module", type.module);
    identity.add("name", type.name);
  };
  for (const auto &marker : markers) {
    identity.add("record", "marker");
    addNominal(marker);
  }
  for (std::size_t index = 0; index < rows.size(); ++index) {
    if (input.size() > options.limits.syntaxBytes)
      return {};
    const auto &row = rows[index];
    const auto &contract = *row.contract;
    const auto record = functionContractJson(contract);
    identity.add("record", "function");
    addNominal(row.snapshot->marker);
    identity.add("role", row.role);
    identity.add("function", record);
    input += " {" + std::to_string(index);
    writeToken(input, contract.owner.name);
    writeToken(input, contract.signature);
    writeToken(input, row.role);
    writeToken(input, record);
    const auto separator = contract.owner.name.rfind("::");
    writeToken(input,
               std::string_view(contract.owner.name)
                   .substr(separator == std::string::npos ? 0 : separator + 2));
    input += contract.async ? " true" : " false";
    writeToken(input, contract.resultSpelling);
    writeToken(input, markerInteger(row));
    input += " {";
    for (const auto &parameter : contract.parameters) {
      input += " {";
      writeToken(input, parameter.name);
      writeToken(input, parameter.typeSpelling);
      input += " }";
    }
    input += " } {";
    writeToken(input, row.snapshot->marker.package);
    writeToken(input, row.snapshot->marker.module);
    writeToken(input, row.snapshot->marker.name);
    input += " } }";
  }
  input += " } {";
  for (const auto &[type, shape] : types) {
    if (input.size() > options.limits.syntaxBytes)
      return {};
    identity.add("record", "type");
    addNominal(type);
    identity.add("shape", shape);
    input += " {";
    writeToken(input, type.package);
    writeToken(input, type.module);
    writeToken(input, type.name);
    writeToken(input, shape);
    input += " }";
  }
  input += " }";
  writeToken(input, profile);
  input += " })";
  request.end = input.size() - 1;
  input += "; }\n";
  if (input.size() > options.limits.syntaxBytes)
    return {};
  request.publicSnapshot = identity.finish();
  return request;
}

bool runOutputProducer(FrontendResult &result, const FrontendOptions &options,
                       const OutputProducer &producer, std::string_view target,
                       std::string_view profile,
                       const std::filesystem::path &outputRoot,
                       TrackedOutputSet &outputs, std::size_t &totalBytes) {
  const auto &manifest = producer.manifest;
  const PhaseTimeScope timing("gti-tracked-output-producer", manifest.name);
  const auto &invocation = producer.invocation;
  std::optional<FunctionContractSnapshot> local;
  std::vector<OutputRow> rows;
  std::map<ContractNominalType, std::string> types;
  std::set<ContractNominalType> markers;
  const auto append = [&](const FunctionContractSnapshot &snapshot,
                          std::string_view role) {
    markers.insert(snapshot.marker);
    for (const auto &type : snapshot.types)
      types.try_emplace(type.type, type.shape);
    for (const auto &contract : snapshot.functions)
      rows.push_back({role, &snapshot, &contract});
  };
  if (manifest.declarationGenerator) {
    const auto registration =
        std::ranges::find(options.generations, *manifest.declarationGenerator,
                          &DeclarationGenerationRegistration::name);
    if (registration == options.generations.end()) {
      outputDiagnostic(
          result, producer,
          "The declaration generator's checked contracts are unavailable.",
          producer.source);
      return false;
    }
    for (const auto &batch : registration->contracts) {
      const auto marker =
          std::ranges::find(registration->markers, batch.snapshot.marker,
                            &DeclarationGenerationMarker::type);
      if (marker != registration->markers.end() &&
          hasRole(marker->producerRoles, batch.role))
        append(batch.snapshot, batch.role);
    }
  } else if (!manifest.sourceModules.empty()) {
    auto checked = discoverFunctionContracts(
        result,
        {manifest.sourceModules, manifest.markerModule, manifest.markerName});
    for (auto &diagnostic : checked.diagnostics) {
      diagnostic.related.push_back(
          {manifest.declaration, "Selecting tracked output contracts here."});
      result.diagnostics.push_back(std::move(diagnostic));
    }
    if (!checked.snapshot) {
      result.semanticValid = false;
      return false;
    }
    local = std::move(checked.snapshot);
    append(*local, "");
  }
  std::ranges::sort(rows, [](const auto &a, const auto &b) {
    return std::tie(a.snapshot->marker, a.contract->identity, a.role) <
           std::tie(b.snapshot->marker, b.contract->identity, b.role);
  });
  const auto request = makeOutputInvocation(producer, options, target, profile,
                                            rows, types, markers);
  if (request.source.empty()) {
    outputDiagnostic(result, producer,
                     "The producer's checked inputs exceed syntax-bytes.",
                     producer.source);
    return false;
  }

  auto isolated = collectionOptions(options);
  isolated.declarationsOnly = false;
  // The selected environment is data in the request. The tool's own module
  // must always be available to the synthetic caller.
  isolated.environment = {};
  isolated.forbiddenOutputTree = outputRoot;
  const auto path = invocation.entry.lexically_normal().string();
  SourceSpan source = producer.source;
  bool consumed = false;
  std::optional<std::string> failure;
  isolated.consumeDeclarationGeneration = [&](const Call &call,
                                              const FunctionDecl &definition,
                                              const Expr &expression) {
    if (call.paren().position != request.end ||
        call.paren().source.text() != path)
      return false;
    source = tokenSpan(definition.name());
    consumed = true;
    failure = readOutputFiles(expression, manifest, outputs, totalBytes);
    return true;
  };
  auto generated =
      invocation.loadGenerator(invocation.entry, request.source, isolated);
  if (generated.cancelled) {
    result.cancelled = true;
    result.semanticValid = false;
    return false;
  }
  const bool valid = checked(generated);
  for (const auto &name : generated.sources.names())
    if (name != path && !result.sources.find(name))
      result.sources.set(name, *generated.sources.find(name));
  for (auto &diagnostic : generated.diagnostics) {
    if (diagnostic.primary.source == path)
      diagnostic.primary = manifest.declaration;
    else
      diagnostic.related.push_back(
          {manifest.declaration, "Invoking this tracked output producer."});
    for (auto &related : diagnostic.related)
      if (related.span.source == path)
        related.span = manifest.declaration;
    if (!source.source.empty() &&
        diagnostic.primary.source == manifest.declaration.source)
      diagnostic.related.push_back(
          {source, "The output producer is declared here."});
    std::erase_if(diagnostic.fixes,
                  [&](const FixIt &fix) { return fix.span.source == path; });
    result.diagnostics.push_back(std::move(diagnostic));
  }

  TrackedOutputProducerIdentity identity{manifest.name, producer.identity,
                                         request.publicSnapshot};
  std::map<std::string, std::string> tracked;
  const auto owners = generated.sourceGraph.sourceOwners();
  const auto addInput = [&](const std::filesystem::path &root,
                            std::string_view path, std::string digest) {
    const auto *owner = owners ? owners->ownerForPath(root / path) : nullptr;
    const auto label = owner ? owner->identity : std::string("toolchain");
    const auto [row, inserted] =
        tracked.try_emplace(label + ":" + std::string(path), digest);
    return inserted || row->second == digest;
  };
  bool consistent = true;
  for (const auto &unit : generated.sourceGraph.sourceUnits()) {
    if (!unit.entry && !generated.sourceGraph.isCompilerTrusted(unit.id))
      result.generationInputs.push_back(unit.path);
    for (const auto &file : unit.embeddedFiles) {
      result.generationInputs.push_back(file.path);
      if (!file.bytes)
        continue;
      Sha256 digest;
      digest.update(*file.bytes);
      const auto *owner = owners ? owners->ownerForPath(file.path) : nullptr;
      const auto base = owner ? owner->packageRoot : unit.path.parent_path();
      consistent &=
          addInput(base, file.path.lexically_relative(base).generic_string(),
                   digest.finishHex());
    }
  }
  if (const auto *snapshot = generated.sourceGraph.macroInputs()) {
    auto inputs = snapshot->hostInputs();
    for (const auto &read : inputs) {
      result.generationInputs.push_back(read.root / read.path);
      consistent &= addInput(read.root, read.path,
                             read.digest.empty() ? "absent" : read.digest);
    }
    result.generationMacroInputs.insert(result.generationMacroInputs.end(),
                                        inputs.begin(), inputs.end());
  }
  if (!valid) {
    if (!hasErrorDiagnostics(result.diagnostics))
      outputDiagnostic(result, producer,
                       "The output producer could not be checked.", source);
    result.semanticValid = false;
    return false;
  }
  if (!consistent) {
    outputDiagnostic(result, producer,
                     "A tracked producer input changed during evaluation.",
                     source);
    return false;
  }
  if (!consumed || failure) {
    outputDiagnostic(
        result, producer,
        failure.value_or(
            "The registered producer did not return a procedural result."),
        source);
    return false;
  }
  for (auto &[name, digest] : tracked)
    identity.inputs.push_back({name, std::move(digest)});
  outputs.producers.push_back(std::move(identity));
  return true;
}

void prepareTrackedOutputs(PreparedProjectGeneration &prepared,
                           const ProjectGenerationPlan &plan,
                           const FrontendOptions &options,
                           std::string_view target, std::string_view profile,
                           const StandardLibraryLayout &library,
                           const SourceOverlays &overlays,
                           detail::IdentityBuilder &identity) {
  std::vector<OutputProducer> producers;
  for (const auto &entry : plan.outputs) {
    const auto &manifest = entry.manifest;
    if (std::ranges::find(manifest.targets, target) == manifest.targets.end())
      continue;
    OutputProducer producer{
        .manifest = manifest,
        .invocation = {.name = manifest.name,
                       .module = manifest.module,
                       .generator = manifest.function,
                       .entry = plan.packageRoot /
                                (".gti-output-" + manifest.name + ".gti")}};
    detail::IdentityBuilder producerIdentity;
    producerIdentity.add("schema", "gti-tracked-output-producer-v1");
    producerIdentity.add("import", manifest.module);
    producerIdentity.add("function", manifest.function);
    loadGeneratorSources(producer.invocation, entry, options, library, overlays,
                         prepared, producerIdentity, plan.outputRoot,
                         &producer.source);
    resolveOutputMacro(producer, options, plan.outputRoot, prepared);
    producer.identity = manifest.module + "." + manifest.function + "@" +
                        producerIdentity.finish();
    identity.add("tracked-output", manifest.name);
    identity.add("tracked-output-source", producer.identity);
    identity.add("tracked-output-generator",
                 manifest.declarationGenerator.value_or(""));
    identity.add("tracked-output-marker-module", manifest.markerModule);
    identity.add("tracked-output-marker", manifest.markerName);
    for (const auto &module : manifest.sourceModules)
      identity.add("tracked-output-module", module);
    for (const auto &file : manifest.files)
      identity.add("tracked-output-file", file);
    producers.push_back(std::move(producer));
  }
  if (!producers.empty() && !prepared.cancelled &&
      !hasErrorDiagnostics(prepared.diagnostics))
    prepared.outputEvaluator = std::make_shared<const TrackedOutputEvaluator>(
        [producers = std::move(producers), target = std::string(target),
         profile = std::string(profile), root = plan.outputRoot](
            FrontendResult &result, const FrontendOptions &options) {
          TrackedOutputSet outputs;
          std::size_t totalBytes = 0;
          for (const auto &producer : producers)
            if (!runOutputProducer(result, options, producer, target, profile,
                                   root, outputs, totalBytes))
              return;
          auto inputs = result.generationMacroInputs;
          if (const auto *snapshot = result.sourceGraph.macroInputs()) {
            const auto other = snapshot->hostInputs();
            inputs.insert(inputs.end(), other.begin(), other.end());
          }
          std::ranges::sort(inputs);
          if (std::ranges::adjacent_find(
                  inputs, [](const auto &a, const auto &b) {
                    return a.root == b.root && a.path == b.path && a != b;
                  }) != inputs.end()) {
            outputDiagnostic(
                result, producers.front(),
                "A tracked input changed while checking this build.", {});
            return;
          }
          result.trackedOutputs = std::move(outputs);
          if (auto *snapshot = result.sourceGraph.macroInputs())
            snapshot->commit({result.generationMacroInputs.begin(),
                              result.generationMacroInputs.end()});
        });
}

} // namespace

bool ProjectGenerationPlan::appliesTo(std::string_view target) const {
  return appliesOutputsTo(target) ||
         std::ranges::any_of(registrations, [&](const auto &registration) {
           return std::ranges::find(registration.manifest.roles, target,
                                    &ProjectGeneratorRole::target) !=
                  registration.manifest.roles.end();
         });
}

bool ProjectGenerationPlan::appliesOutputsTo(std::string_view target) const {
  return std::ranges::any_of(outputs, [&](const auto &registration) {
    return std::ranges::find(registration.manifest.targets, target) !=
           registration.manifest.targets.end();
  });
}

std::shared_ptr<const ProjectGenerationPlan>
projectGenerationPlan(const ProjectWorkspace &workspace) {
  const auto &owner = workspace.selectedPackage();
  const auto &manifest = owner.manifest;
  if (manifest.declarationGenerators().empty() &&
      manifest.trackedOutputs().empty())
    return {};
  const auto buildRoots = workspace.buildProgramSourceRoots(owner);
  auto plan = std::make_shared<ProjectGenerationPlan>();
  plan->packageRoot = manifest.packageRoot();
  plan->outputRoot = workspace.root() / "build" / "gti";
  plan->packageName = manifest.package().name;
  for (const auto &registration : manifest.declarationGenerators())
    plan->registrations.push_back(
        {registration,
         generatorSourceRoots(buildRoots, registration.dependency)});
  for (const auto &registration : manifest.trackedOutputs())
    plan->outputs.push_back(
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
  prepareTrackedOutputs(prepared, plan, options, targetName, profileName,
                        library, overlays, identity);
  if (prepared.cancelled || hasErrorDiagnostics(prepared.diagnostics))
    return prepared;
  const bool hasDeclarationInputs =
      std::ranges::any_of(plan.registrations, [&](const auto &registration) {
        return std::ranges::find(registration.manifest.roles, targetName,
                                 &ProjectGeneratorRole::target) !=
               registration.manifest.roles.end();
      });
  if (!hasDeclarationInputs) {
    prepared.identity = identity.finish();
    return prepared;
  }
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
