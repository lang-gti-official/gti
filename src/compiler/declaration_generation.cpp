#include "gti/frontend.h"

#include "diagnostic_registry.h"
#include "gti/ast_clone.h"
#include "gti/lexer.h"
#include "gti/support.h"
#include "gti/syntax_capture.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <map>
#include <set>

namespace lang {
namespace {

struct GenerationTiming {
  const char *phase;
  bool trace = std::getenv("GTI_TRACE_DECLARATION_GENERATION") != nullptr;
  std::chrono::steady_clock::time_point start =
      trace ? std::chrono::steady_clock::now()
            : std::chrono::steady_clock::time_point{};

  ~GenerationTiming() {
    if (trace) {
      const auto elapsed = std::chrono::steady_clock::now() - start;
      std::fprintf(
          stderr, "declaration-generation %s_us=%lld\n", phase,
          static_cast<long long>(
              std::chrono::duration_cast<std::chrono::microseconds>(elapsed)
                  .count()));
    }
  }
};

using RemovedDeclarations =
    std::map<std::string, std::map<std::size_t, std::vector<std::string>>>;

bool includes(std::span<const std::string> names, std::string_view target) {
  return std::ranges::find(names, target) != names.end();
}

Diagnostic generationError(SourceSpan at, std::string message) {
  return makeDiagnostic(DiagnosticId::DeclarationGeneration, std::move(at),
                        {std::move(message)});
}

void copyMetadata(Stmt &statement, const Stmt &original) {
  if (original.extent())
    statement.setExtent(*original.extent());
  if (original.documentationMarkdown())
    statement.setDocumentationMarkdown(*original.documentationMarkdown());
  if (original.exportKeyword())
    statement.setExportKeyword(*original.exportKeyword());
  if (original.environmentAttribute())
    statement.setEnvironmentAttribute(*original.environmentAttribute());
  statement.setInterfaceLambdaCount(original.interfaceLambdaCount());
}

bool selectOriginals(StmtList &declarations, const RemovedDeclarations &removed,
                     SourceUnit &unit, const TargetInfo &target) {
  bool changed = false;
  for (auto &statement : declarations) {
    if (const auto *function = stmtAs<FunctionDecl>(statement.get())) {
      const auto file = removed.find(function->name().source.text());
      if (file == removed.end())
        continue;
      const auto exclusion = file->second.find(function->name().position);
      if (exclusion == file->second.end())
        continue;
      const auto name = tokenSpan(function->name());
      if (statement->extent())
        unit.inactiveSpans.push_back(*statement->extent());
      const auto row = std::ranges::find(unit.environmentDeclarations, name,
                                         &EnvironmentDeclaration::declaration);
      if (row != unit.environmentDeclarations.end()) {
        row->available = false;
        row->roles = exclusion->second;
        row->restriction = name;
      }
      changed = true;
      statement.reset();
      continue;
    }
    if (const auto *space = stmtAs<NamespaceDecl>(statement.get())) {
      StmtList children = space->declarations();
      if (selectOriginals(children, removed, unit, target)) {
        auto replacement =
            std::make_shared<NamespaceDecl>(space->name(), std::move(children));
        copyMetadata(*replacement, *space);
        statement = std::move(replacement);
        changed = true;
      }
    } else if (const auto *conditional =
                   stmtAs<ConditionalStmt>(statement.get())) {
      const auto *active = conditional->activeBranch(target);
      if (!active)
        continue;
      StmtList children = *active;
      if (selectOriginals(children, removed, unit, target)) {
        std::vector<ConditionalBranch> branches;
        for (const auto &branch : conditional->branches()) {
          branches.push_back(
              {branch.condition
                   ? std::optional{cloneCompileCondition(*branch.condition)}
                   : std::nullopt,
               &branch.statements == active ? std::move(children)
                                            : branch.statements});
        }
        auto replacement = std::make_shared<ConditionalStmt>(
            conditional->directive(), std::move(branches));
        copyMetadata(*replacement, *conditional);
        statement = std::move(replacement);
        changed = true;
      }
    }
  }
  std::erase(declarations, nullptr);
  return changed;
}

struct ContractInput {
  const FunctionContract *function;
  const FunctionContractSnapshot *snapshot;
  bool required;
};

struct ModuleInputs {
  SourceUnitId unit = 0;
  std::map<std::string, ContractInput> contracts;
};

struct Operation {
  enum class Kind { Add, Provide, Reject };
  Kind kind;
  std::optional<std::size_t> contract;
  std::string text;
};

const LiteralExpr *literal(const ExprPtr &expression) {
  return exprAs<LiteralExpr>(expression.get());
}

std::optional<std::string> stringArgument(const ExprPtr &expression) {
  const auto *arg = literal(expression);
  if (arg)
    if (const auto *text = std::get_if<std::string>(&arg->value()))
      return *text;
  return std::nullopt;
}

std::optional<std::size_t> indexArgument(const ExprPtr &expression) {
  const auto *arg = literal(expression);
  const auto *index = arg ? std::get_if<std::uint64_t>(&arg->value()) : nullptr;
  if (!index || *index > std::numeric_limits<std::size_t>::max())
    return std::nullopt;
  return static_cast<std::size_t>(*index);
}

const Call *plainCall(const Expr &expr) {
  const auto *call = exprAs<Call>(&expr);
  return call && call->typeArguments().empty() && !call->macroBang() &&
                 exprAs<Variable>(call->callee().get())
             ? call
             : nullptr;
}

std::string_view callName(const Call &call) {
  return exprAs<Variable>(call.callee().get())->name().lexeme;
}

std::optional<Operation> readOperation(const Expr &expr) {
  const auto *call = plainCall(expr);
  if (!call)
    return std::nullopt;
  Operation operation;
  if (callName(*call) == "add")
    operation.kind = Operation::Kind::Add;
  else if (callName(*call) == "provide")
    operation.kind = Operation::Kind::Provide;
  else if (callName(*call) == "reject")
    operation.kind = Operation::Kind::Reject;
  else
    return std::nullopt;
  const auto &args = call->arguments();
  if (args.empty() || args.size() > 2 ||
      (operation.kind == Operation::Kind::Provide && args.size() != 2))
    return std::nullopt;
  if (args.size() == 2) {
    operation.contract = indexArgument(args.front());
    if (!operation.contract)
      return std::nullopt;
  }
  auto text = stringArgument(args.back());
  if (!text)
    return std::nullopt;
  operation.text = std::move(*text);
  return operation;
}

std::optional<std::vector<Operation>> readBatch(const Expr &expression) {
  const auto *call = plainCall(expression);
  if (!call)
    return std::nullopt;
  std::vector<Operation> result;
  if (callName(*call) == "generation") {
    for (const auto &argument : call->arguments()) {
      auto operation = readOperation(*argument);
      if (!operation)
        return std::nullopt;
      result.push_back(std::move(*operation));
    }
  } else {
    auto operation = readOperation(expression);
    if (!operation)
      return std::nullopt;
    result.push_back(std::move(*operation));
  }
  return result;
}

void writeLiteral(std::string &out, std::string_view text) {
  out += '"';
  for (char character : text) {
    switch (character) {
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    case '\0':
      out += "\\0";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '"':
      out += "\\\"";
      break;
    default:
      out += character;
    }
  }
  out += '"';
}

std::string_view leafName(std::string_view name) {
  const auto separator = name.rfind("::");
  return separator == std::string_view::npos ? name
                                             : name.substr(separator + 2);
}

std::string firstMarkerInteger(const FunctionContract &contract,
                               const ContractNominalType &marker) {
  const auto attribute = std::ranges::find(contract.attributes, marker,
                                           &FunctionContractAttribute::type);
  if (attribute == contract.attributes.end())
    return {};
  const auto &value = attribute->value;
  const auto &first = value.elements.empty() ? value : value.elements.front();
  const auto *integer = std::get_if<ConstantInteger>(&first.scalar);
  if (!integer)
    return {};
  return (integer->negative ? "-" : "") + std::to_string(integer->magnitude);
}

struct Invocation {
  std::string source;
  std::size_t end = 0;
  std::vector<std::pair<std::size_t, std::size_t>> rowRanges;
};

Invocation makeInvocation(const DeclarationGenerationRegistration &registration,
                          std::string_view module,
                          std::span<const ContractInput> inputs,
                          std::size_t maximumBytes) {
  Invocation invocation;
  auto &source = invocation.source;
  source = "import " + registration.module +
           ";\nbool gti_generation_invocation() { return " +
           registration.generator + "!({";
  writeLiteral(source, registration.role);
  source += ' ';
  writeLiteral(source, module);
  for (std::size_t index = 0; index < inputs.size(); ++index) {
    const auto &input = inputs[index];
    const auto &contract = *input.function;
    const auto start = source.size();
    source += " {" + std::to_string(index) + " ";
    writeLiteral(source, contract.owner.name);
    source += ' ';
    writeLiteral(source, contract.signature);
    source += input.required ? " true " : " false ";
    writeLiteral(source, functionContractJson(contract));
    source += ' ';
    writeLiteral(source, leafName(contract.owner.name));
    source += contract.async ? " true " : " false ";
    writeLiteral(source, contract.resultSpelling);
    source += ' ';
    writeLiteral(source, firstMarkerInteger(contract, input.snapshot->marker));
    source += " {";
    for (const auto &parameter : contract.parameters) {
      source += " {";
      writeLiteral(source, parameter.name);
      source += ' ';
      writeLiteral(source, parameter.typeSpelling);
      source += '}';
    }
    source += "}} /* " + input.snapshot->key + " */";
    invocation.rowRanges.emplace_back(start, source.size());
    if (source.size() > maximumBytes)
      return {};
  }
  source += "})";
  invocation.end = source.size() - 1;
  source += "; }\n";
  return invocation;
}

SourceSpan moduleSpan(const SourceUnit &unit) {
  return unit.moduleDeclaration ? tokenSpan(*unit.moduleDeclaration)
                                : SourceSpan{unit.path.string(), 0, 1, 1};
}

void addTrace(Diagnostic &diagnostic, const GeneratedDeclaration &generated) {
  const std::string message = "Generated by '" + generated.generator +
                              "' for role '" + generated.role + "'.";
  const auto duplicate = std::ranges::find_if(
      diagnostic.related, [&](const RelatedDiagnostic &related) {
        return related.span == generated.generatorDeclaration &&
               related.message == message;
      });
  if (duplicate == diagnostic.related.end())
    diagnostic.related.push_back({generated.generatorDeclaration, message});
}

bool within(const SourceSpan &span, const SourceSpan &extent) {
  return span.source == extent.source && extent.start <= span.start &&
         span.start < extent.end;
}

void mapLocations(Diagnostic &diagnostic,
                  std::span<const GeneratedDeclaration> generated) {
  std::set<const GeneratedDeclaration *> traces;
  const auto relocate = [&](SourceSpan &span) {
    for (const auto &declaration : generated) {
      if (!within(span, declaration.generated))
        continue;
      traces.insert(&declaration);
      span = declaration.producer;
      return true;
    }
    return false;
  };
  if (relocate(diagnostic.primary))
    diagnostic.missingIncludeName.clear();
  for (auto &related : diagnostic.related)
    relocate(related.span);
  std::erase_if(diagnostic.fixes, [&](const FixIt &fix) {
    return std::ranges::any_of(generated, [&](const auto &declaration) {
      return within(fix.span, declaration.generated);
    });
  });
  for (const auto *trace : traces)
    addTrace(diagnostic, *trace);
}

struct FunctionSyntax {
  const FunctionDecl *function = nullptr;
  std::string qualifiedName;
  bool exported = false;
};

// One ordinary free function with optional namespace wrappers.
FunctionSyntax generatedFunction(const StmtList &statements,
                                 std::string_view prefix = {},
                                 bool exported = false) {
  if (statements.size() != 1)
    return {};
  const auto &statement = *statements.front();
  if (statement.environmentAttribute())
    return {};
  exported = exported || statement.exportKeyword().has_value();
  if (const auto *space = stmtAs<NamespaceDecl>(&statement))
    return generatedFunction(
        space->declarations(),
        std::string(prefix) + space->name().lexeme + "::", exported);
  const auto *fn = stmtAs<FunctionDecl>(&statement);
  if (!fn || !fn->body() || fn->isMacro() || fn->definitionOwner() ||
      fn->hasCLinkage() || fn->runtimeBinding() || fn->operatorName() ||
      fn->name().lexeme == "main" || fn->isStatic() ||
      !fn->declarationAttributes().empty() || fn->nativeCArray() ||
      fn->nativeLinkName() || fn->hasFunctionAttribute("test"))
    return {};
  return {fn, std::string(prefix) + fn->name().lexeme, exported};
}

std::string qualifiedProvider(const FunctionContract &contract,
                              std::string body) {
  if (contract.signatureSource.empty())
    return {};
  std::string source;
  std::string_view name = contract.owner.name;
  std::size_t depth = 0;
  for (;;) {
    const auto separator = name.find("::");
    if (separator == std::string_view::npos)
      break;
    source += "namespace ";
    source += name.substr(0, separator);
    source += " { ";
    name.remove_prefix(separator + 2);
    ++depth;
  }
  source += contract.signatureSource;
  source += ' ';
  source += body;
  for (std::size_t i = 0; i < depth; ++i)
    source += " }";
  return source;
}

struct ModuleOutput {
  StmtList declarations;
  std::vector<SourceSpan> exports;
  std::vector<SourceSpan> namespaces;
  LifetimeNames lifetimeNames;
  std::string source;
  int line = 1;
};

bool appendOperation(const FrontendOptions &options, const Operation &operation,
                     const ContractInput *contract, ModuleOutput &output,
                     GeneratedDeclaration &provenance,
                     std::vector<Diagnostic> &diagnostics) {
  std::string source = operation.text;
  const bool provider = operation.kind == Operation::Kind::Provide;
  const auto reject = [&](std::string message) {
    auto report = generationError(provenance.producer, std::move(message));
    addTrace(report, provenance);
    diagnostics.push_back(std::move(report));
    return false;
  };

  if (provider) {
    Lexer bodyLexer;
    auto bodyTokens = bodyLexer.scan(source, provenance.generated.source);
    if (bodyLexer.hadError() || bodyTokens.empty() ||
        bodyTokens.front().kind != TokenKind::LEFT_BRACE)
      return reject("A provider must return exactly one function body.");
    const auto braces = balancedSyntax(bodyTokens, 0);
    if (!braces.complete || braces.end + 2 != bodyTokens.size())
      return reject("A provider must return exactly one function body.");
    source = qualifiedProvider(*contract->function, std::move(source));
    if (source.empty())
      return reject("The selected producer signature cannot be provided by "
                    "the declaration generation profile.");
  }

  Lexer lexer;
  lexer.setErrorLimit(options.limits.errorLimit);
  auto tokens = lexer.scan(source, provenance.generated.source);
  if (std::ranges::any_of(tokens, [](const Token &token) {
        return (syntaxDirective(token.kind) &&
                token.kind != TokenKind::EXPORT) ||
               token.kind == TokenKind::EMBED_BYTES;
      }))
    return reject("Generated declarations cannot contain imports, directives "
                  "or embedded files.");
  if (tokens.size() > options.limits.syntaxTokens ||
      source.size() > options.limits.syntaxBytes)
    return reject(
        "The generated declaration exceeds the configured syntax limit.");

  output.source += '\n';
  ++output.line;
  const auto start = output.source.size();
  provenance.text = source;
  provenance.generated.start = start;
  provenance.generated.end = start + source.size();
  provenance.generated.line = output.line;
  for (auto &token : tokens) {
    token.position += start;
    token.line += output.line - 1;
    token.sourceLength = static_cast<std::uint32_t>(token.lexeme.size());
    token.generated = true;
  }
  auto lexerDiagnostics = lexer.errors();
  for (auto &diagnostic : lexerDiagnostics) {
    diagnostic.primary.start += start;
    diagnostic.primary.end += start;
    diagnostic.primary.line += output.line - 1;
  }
  output.source += source;
  output.line += static_cast<int>(std::ranges::count(source, '\n'));

  Parser parser(std::move(tokens), output.source);
  parser.setErrorLimit(options.limits.errorLimit);
  Program parsed = parser.parse();
  for (auto list : {std::span<const Diagnostic>(lexerDiagnostics),
                    std::span<const Diagnostic>(parser.errors())}) {
    for (auto diagnostic : list) {
      mapLocations(diagnostic, std::span(&provenance, 1));
      if (diagnostic.primary.source == provenance.generated.source &&
          diagnostic.primary.start >= provenance.generated.end) {
        diagnostic.primary = provenance.producer;
        addTrace(diagnostic, provenance);
      }
      diagnostics.push_back(std::move(diagnostic));
    }
  }
  if (lexer.hadError() || parser.hadError())
    return false;
  const auto syntax = generatedFunction(parsed.declarations());
  if (!syntax.function)
    return reject("Each generation operation must produce one ordinary free "
                  "function definition without declaration markers.");
  if (provider && (!syntax.exported ||
                   syntax.qualifiedName != contract->function->owner.name))
    return reject("A provider must preserve the qualified name of its "
                  "exported producer declaration.");

  provenance.name = syntax.qualifiedName;
  provenance.declaration = tokenSpan(syntax.function->name());
  if (syntax.exported) {
    if (syntax.function->extent())
      output.exports.push_back(*syntax.function->extent());
    const StmtList *current = &parsed.declarations();
    while (const auto *space = stmtAs<NamespaceDecl>(current->front().get())) {
      output.namespaces.push_back(tokenSpan(space->name()));
      current = &space->declarations();
    }
  }
  const auto &names = parser.lifetimeNames();
  output.lifetimeNames.binders.insert(output.lifetimeNames.binders.end(),
                                      names.binders.begin(),
                                      names.binders.end());
  output.lifetimeNames.uses.insert(output.lifetimeNames.uses.end(),
                                   names.uses.begin(), names.uses.end());
  output.lifetimeNames.unknown.insert(output.lifetimeNames.unknown.end(),
                                      names.unknown.begin(),
                                      names.unknown.end());
  output.declarations.push_back(parsed.declarations().front());
  return true;
}

struct Batch {
  std::vector<Operation> operations;
  SourceSpan generator;
};

bool cancelled(const FrontendOptions &options) {
  return options.cancellation &&
         options.cancellation->load(std::memory_order_relaxed);
}

std::optional<Batch>
runGenerator(const DeclarationGenerationRegistration &registration,
             const FrontendOptions &options, const SourceUnit &unit,
             const SourceModule &module, std::span<const ContractInput> inputs,
             FrontendResult &destination) {
  const PhaseTimeScope phase("gti-declaration-generator", registration.name);
  const GenerationTiming timing{"invoke"};
  const auto anchor = moduleSpan(unit);
  const auto invocation = makeInvocation(registration, module.name, inputs,
                                         options.limits.syntaxBytes);
  if (invocation.source.empty()) {
    auto diagnostic = generationError(
        anchor, "The generator's checked contract inputs exceed syntax-bytes.");
    diagnostic.hints.push_back(
        compileLimitHint(compileLimitInfo(&CompileLimits::syntaxBytes),
                         options.limits.syntaxBytes));
    destination.diagnostics.push_back(std::move(diagnostic));
    return std::nullopt;
  }
  auto &diagnostics = destination.diagnostics;
  if (!registration.loadGenerator) {
    diagnostics.push_back(generationError(
        anchor, "Declaration generator '" + registration.name +
                    "' has no isolated compile-time dependency."));
    return std::nullopt;
  }
  std::optional<Batch> batch;
  SourceSpan generatorSpan;
  bool consumed = false;
  const auto path = registration.entry.lexically_normal().string();
  FrontendOptions staged;
  staged.target = options.target;
  staged.configurationFlags = options.configurationFlags;
  staged.declaredConfigurationFlags = options.declaredConfigurationFlags;
  staged.limits = options.limits;
  staged.reuseConstantEvaluations = options.reuseConstantEvaluations;
  staged.stopAfter = FrontendPhase::Semantics;
  staged.toolingOccurrences = false;
  staged.cancellation = options.cancellation;
  staged.mirLoweringJobs = options.mirLoweringJobs;
  if (options.mirVerificationCache) {
    // Dense source-unit IDs in dependency expansion tables belong to the
    // destination graph. The isolated generator may share only the store
    // whose rows are authenticated against its own source inputs.
    staged.mirVerificationCache = std::make_shared<MirVerificationCache>();
    staged.mirVerificationCache->setStagedMacroStore(
        options.mirVerificationCache->sharedStagedMacroStore());
    staged.mirVerificationCache->speculative =
        options.mirVerificationCache->speculative;
  }
  staged.cache = options.cache;
  staged.preambleCache = options.preambleCache;
  staged.suggestIncludes = false;
  staged.consumeDeclarationGeneration = [&](const Call &call,
                                            const FunctionDecl &definition,
                                            const Expr &expression) {
    if (call.paren().position != invocation.end ||
        call.paren().source.text() != path)
      return false;
    consumed = true;
    generatorSpan = tokenSpan(definition.name());
    if (auto operations = readBatch(expression))
      batch = Batch{std::move(*operations), generatorSpan};
    return true;
  };
  auto generated =
      registration.loadGenerator(registration.entry, invocation.source, staged);
  if (generated.cancelled || cancelled(options)) {
    destination.cancelled = true;
    return std::nullopt;
  }

  const auto &graph = generated.sourceGraph;
  const auto retainSource = [&](std::string_view name) {
    if (name != path && !destination.sources.find(name))
      if (const auto *source = generated.sources.find(name))
        destination.sources.set(std::string(name), *source);
  };
  for (const auto &source : graph.sourceUnits()) {
    if (!source.entry && !graph.isCompilerTrusted(source.id)) {
      destination.generationInputs.push_back(source.path);
      retainSource(source.path.string());
    }
    for (const auto &file : source.embeddedFiles)
      destination.generationInputs.push_back(file.path);
  }
  if (const auto *snapshot = graph.macroInputs()) {
    for (auto input : snapshot->hostInputs()) {
      destination.generationInputs.push_back(input.root / input.path);
      destination.generationMacroInputs.push_back(std::move(input));
    }
  }
  const bool explained = hasErrorDiagnostics(generated.diagnostics);
  const bool valid = generated.sourceValid && generated.syntaxValid &&
                     generated.semanticValid && !explained;
  for (auto &diagnostic : generated.diagnostics) {
    const auto relocate = [&](SourceSpan &location) {
      if (location.source != path) {
        retainSource(location.source);
        return;
      }
      const auto found =
          std::ranges::find_if(invocation.rowRanges, [&](const auto &range) {
            return range.first <= location.start &&
                   location.start < range.second;
          });
      location =
          found == invocation.rowRanges.end()
              ? anchor
              : inputs[found - invocation.rowRanges.begin()].function->source;
    };
    relocate(diagnostic.primary);
    for (auto &related : diagnostic.related)
      relocate(related.span);
    std::erase_if(diagnostic.fixes,
                  [&](const FixIt &fix) { return fix.span.source == path; });
    diagnostic.related.push_back({anchor, "While generating declarations in '" +
                                              module.name + "' for role '" +
                                              registration.role + "'."});
    diagnostics.push_back(std::move(diagnostic));
  }
  if (!valid) {
    if (!explained)
      diagnostics.push_back(
          generationError(anchor, "The generator analysis failed."));
    return std::nullopt;
  }
  if (!batch) {
    auto diagnostic = generationError(
        anchor,
        consumed
            ? "Expected generation(...), add(...), provide(...) or reject(...) "
              "as the declaration generator result."
            : "The registered generator did not produce a procedural result.");
    if (consumed)
      diagnostic.related.push_back(
          {generatorSpan, "The registered generator is declared here."});
    diagnostics.push_back(std::move(diagnostic));
  }
  return batch;
}

const DeclarationGenerationMarker *
findMarker(const DeclarationGenerationRegistration &registration,
           const ContractNominalType &marker) {
  const auto found = std::ranges::find(registration.markers, marker,
                                       &DeclarationGenerationMarker::type);
  return found == registration.markers.end() ? nullptr : &*found;
}

} // namespace

bool Frontend::prepareDeclarationGeneration(FrontendResult &result) const {
  if (options.generations.empty())
    return true;
  const PhaseTimeScope phase("gti-declaration-generation");
  const GenerationTiming timing{"total"};
  const auto &graph = result.sourceGraph;
  const auto *entry = graph.findUnit(graph.entryUnit());
  const auto anchor = entry ? moduleSpan(*entry) : SourceSpan{};
  auto &diagnostics = result.diagnostics;

  using ModuleKey = std::pair<std::string, std::string>;
  std::map<ModuleKey, const SourceModule *> modules;
  for (const auto &module : graph.sourceModules())
    modules.try_emplace(ModuleKey{module.ownerIdentity, module.name}, &module);

  std::vector<std::map<ModuleKey, ModuleInputs>> registrations;
  RemovedDeclarations removed;
  std::map<ModuleKey, std::set<std::string_view>> excludedNames;
  for (const auto &unit : graph.sourceUnits()) {
    const auto *module = graph.findModule(unit.moduleId);
    if (!module)
      continue;
    for (const auto &declaration : unit.environmentDeclarations)
      if (declaration.function && !declaration.available)
        excludedNames[{module->ownerIdentity, module->name}].insert(
            declaration.name);
  }
  for (const auto &registration : options.generations) {
    auto &selection = registrations.emplace_back();
    for (const auto &peer : registration.contracts) {
      const auto &snapshot = peer.snapshot;
      const auto *marker = findMarker(registration, snapshot.marker);
      if (!marker || !currentFunctionContractSnapshot(snapshot)) {
        diagnostics.push_back(generationError(
            anchor,
            "Declaration generator '" + registration.name +
                "' received a stale or unregistered contract snapshot."));
        continue;
      }
      for (const auto &owner : snapshot.modules) {
        const ModuleKey key{owner.package, owner.module};
        const auto module = modules.find(key);
        if (module != modules.end())
          selection.try_emplace(key,
                                ModuleInputs{module->second->interfaceUnit});
      }
      for (const auto &contract : snapshot.functions) {
        if (!includes(marker->producerRoles, registration.role)) {
          for (const auto &site : contract.originalDeclarations)
            removed[site.source].try_emplace(site.start, marker->producerRoles);
          removed[contract.source.source].try_emplace(contract.source.start,
                                                      marker->producerRoles);
          excludedNames[{contract.owner.package, contract.owner.module}].insert(
              contract.owner.name);
        }
        if (!includes(marker->producerRoles, peer.role))
          continue;
        if (!contract.hasSourceImplementation) {
          diagnostics.push_back(generationError(
              contract.source, "A producer role must retain the source "
                               "implementation of '" +
                                   contract.signature + "'."));
          continue;
        }
        const bool required =
            includes(marker->providerRoles, registration.role);
        const auto selected =
            selection.find({contract.owner.package, contract.owner.module});
        if (selected == selection.end()) {
          if (required)
            diagnostics.push_back(generationError(
                contract.source, "The provider's interface '" +
                                     contract.owner.module +
                                     "' is unavailable in this destination."));
          continue;
        }
        const auto [existing, inserted] =
            selected->second.contracts.try_emplace(
                contract.identity,
                ContractInput{&contract, &snapshot, required});
        if (!inserted && (existing->second.required != required ||
                          functionContractJson(*existing->second.function) !=
                              functionContractJson(contract))) {
          auto diagnostic = generationError(
              contract.source, "Producer plans disagree on checked contract '" +
                                   contract.signature + "'.");
          diagnostic.related.push_back({existing->second.function->source,
                                        "The other producer is here."});
          diagnostics.push_back(std::move(diagnostic));
        }
      }
    }
  }
  if (hasErrorDiagnostics(diagnostics))
    return false;

  std::map<SourceUnitId, ModuleOutput> outputs;
  std::vector<GeneratedDeclaration> declarations;
  std::set<std::string> providers;
  for (std::size_t index = 0; index < registrations.size(); ++index) {
    const auto &registration = options.generations[index];
    const auto &selection = registrations[index];
    for (const auto &[key, selected] : selection) {
      if (cancelled(options)) {
        result.cancelled = true;
        return false;
      }
      const auto *module = modules.at(key);
      const auto *unit = graph.findUnit(selected.unit);
      if (!unit)
        continue;
      std::vector<ContractInput> inputs;
      for (const auto &[_, contract] : selected.contracts)
        inputs.push_back(contract);
      auto batch =
          runGenerator(registration, options, *unit, *module, inputs, result);
      if (!batch) {
        if (result.cancelled)
          return false;
        continue;
      }
      auto [output, first] = outputs.try_emplace(selected.unit);
      if (first) {
        const auto *written = result.sources.find(unit->path.string());
        if (written)
          output->second.source = *written;
        output->second.line =
            1 +
            static_cast<int>(std::ranges::count(output->second.source, '\n'));
      }
      std::set<std::size_t> provided;
      for (const auto &operation : batch->operations) {
        const ContractInput *contract = nullptr;
        GeneratedDeclaration provenance{.generator = registration.name,
                                        .role = registration.role,
                                        .generated = {unit->path.string()},
                                        .producer = moduleSpan(*unit),
                                        .generatorDeclaration =
                                            batch->generator};
        const auto error = [&](std::string message) {
          auto diagnostic =
              generationError(provenance.producer, std::move(message));
          addTrace(diagnostic, provenance);
          diagnostics.push_back(std::move(diagnostic));
        };
        if (operation.contract) {
          if (*operation.contract >= inputs.size()) {
            error("Declaration generation refers to a contract outside its "
                  "input batch.");
            continue;
          }
          contract = &inputs[*operation.contract];
          provenance.producer = contract->function->source;
        }
        if (operation.kind == Operation::Kind::Reject) {
          error(operation.text);
          continue;
        }
        if (operation.kind == Operation::Kind::Provide) {
          if (!contract->required) {
            error("The registration does not allow a provider for '" +
                  contract->function->signature + "' in this role.");
            continue;
          }
          if (!providers.insert(contract->function->identity).second) {
            error("Duplicate generated provider for '" +
                  contract->function->signature + "'.");
            continue;
          }
          provided.insert(*operation.contract);
          provenance.contract = *contract->function;
          provenance.snapshotKey = contract->snapshot->key;
        }
        if (!appendOperation(options, operation, contract, output->second,
                             provenance, diagnostics))
          continue;
        const auto excluded = excludedNames.find(key);
        if (operation.kind == Operation::Kind::Add &&
            excluded != excludedNames.end() &&
            excluded->second.contains(provenance.name)) {
          error("An added declaration cannot substitute for the unavailable "
                "function '" +
                provenance.name +
                "'. A registered provider "
                "is required.");
          continue;
        }
        declarations.push_back(std::move(provenance));
      }
      for (std::size_t row = 0; row < inputs.size(); ++row) {
        const auto &input = inputs[row];
        if (input.required && !provided.contains(row)) {
          GeneratedDeclaration provenance{.generator = registration.name,
                                          .role = registration.role,
                                          .generatorDeclaration =
                                              batch->generator};
          auto diagnostic =
              generationError(input.function->source,
                              "Missing promised generated provider for '" +
                                  input.function->signature + "'.");
          addTrace(diagnostic, provenance);
          diagnostics.push_back(std::move(diagnostic));
        }
      }
    }
  }
  std::ranges::sort(result.generationInputs);
  const auto inputsEnd = std::ranges::unique(result.generationInputs);
  result.generationInputs.erase(inputsEnd.begin(), inputsEnd.end());
  std::ranges::sort(result.generationMacroInputs);
  const auto macroEnd = std::ranges::unique(result.generationMacroInputs);
  result.generationMacroInputs.erase(macroEnd.begin(), macroEnd.end());
  const auto changed = std::ranges::adjacent_find(
      result.generationMacroInputs, [](const auto &left, const auto &right) {
        return left.root == right.root && left.path == right.path;
      });
  if (changed != result.generationMacroInputs.end())
    diagnostics.push_back(generationError(
        anchor,
        "A tracked generator input changed during declaration generation."));
  if (hasErrorDiagnostics(diagnostics))
    return false;
  if (auto *snapshot = result.sourceGraph.macroInputs())
    snapshot->commit(
        std::set<MacroHostInput>(result.generationMacroInputs.begin(),
                                 result.generationMacroInputs.end()));

  StmtList expanded;
  const auto &written = result.program.declarations();
  for (const auto id : graph.compilationOrder()) {
    auto *unit = result.sourceGraph.findUnit(id);
    if (!unit)
      continue;
    const auto first =
        written.begin() + static_cast<std::ptrdiff_t>(unit->declarationStart);
    StmtList local(first,
                   first + static_cast<std::ptrdiff_t>(unit->declarationCount));
    if (!removed.empty() &&
        selectOriginals(local, removed, *unit, options.target))
      std::ranges::sort(unit->inactiveSpans, {}, &SourceSpan::start);
    unit->declarationStart = expanded.size();
    const auto output = outputs.find(id);
    if (output != outputs.end() && !output->second.declarations.empty()) {
      auto &generated = output->second;
      local.insert(local.end(),
                   std::make_move_iterator(generated.declarations.begin()),
                   std::make_move_iterator(generated.declarations.end()));
      unit->exportedDeclarations.insert(unit->exportedDeclarations.end(),
                                        generated.exports.begin(),
                                        generated.exports.end());
      unit->exportedNamespaces.insert(unit->exportedNamespaces.end(),
                                      generated.namespaces.begin(),
                                      generated.namespaces.end());
      if (!generated.lifetimeNames.empty()) {
        LifetimeNames names =
            unit->lifetimeNames ? *unit->lifetimeNames : LifetimeNames{};
        names.binders.insert(names.binders.end(),
                             generated.lifetimeNames.binders.begin(),
                             generated.lifetimeNames.binders.end());
        names.uses.insert(names.uses.end(),
                          generated.lifetimeNames.uses.begin(),
                          generated.lifetimeNames.uses.end());
        names.unknown.insert(names.unknown.end(),
                             generated.lifetimeNames.unknown.begin(),
                             generated.lifetimeNames.unknown.end());
        unit->lifetimeNames =
            std::make_shared<const LifetimeNames>(std::move(names));
      }
      result.sources.set(unit->path.string(), std::move(generated.source));
      unit->stagedMacroCallsKnownAbsent = false;
    }
    unit->declarationCount = local.size();
    expanded.insert(expanded.end(), std::make_move_iterator(local.begin()),
                    std::make_move_iterator(local.end()));
  }
  result.program = Program(std::move(expanded));
  result.generatedDeclarations = std::move(declarations);
  return true;
}

bool Frontend::validateDeclarationGeneration(FrontendResult &result,
                                             const SemanticModel &model) const {
  if (result.generatedDeclarations.empty())
    return true;
  std::map<std::string_view, const FunctionContractSnapshot *> snapshots;
  for (const auto &registration : options.generations)
    for (const auto &peer : registration.contracts)
      snapshots.try_emplace(peer.snapshot.key, &peer.snapshot);

  using DeclarationSite = std::pair<SourceUnitId, std::size_t>;
  std::map<DeclarationSite, const FunctionInfo *> functions;
  std::map<std::pair<ModuleId, std::string_view>, std::size_t> declarations;
  std::set<ModuleId> modules;
  for (const auto &generated : result.generatedDeclarations) {
    const auto unit =
        result.sourceGraph.sourceUnitForPath(generated.declaration.source);
    modules.insert(result.sourceGraph.moduleForUnit(unit));
  }
  for (const auto *declaration : model.declarations()) {
    const auto *function = stmtAs<FunctionDecl>(declaration);
    const auto *info = function ? model.findFunction(*function) : nullptr;
    if (!info)
      continue;
    const auto module = result.sourceGraph.moduleForUnit(info->sourceUnit);
    if (!modules.contains(module))
      continue;
    functions.try_emplace(
        DeclarationSite{info->sourceUnit, function->name().position}, info);
    if (info->definition) {
      const auto &name = info->definition->name();
      const auto unit =
          result.sourceGraph.sourceUnitForPath(name.source.text());
      functions.try_emplace(DeclarationSite{unit, name.position}, info);
    }
    ++declarations[{module, info->qualifiedName}];
  }
  bool valid = true;
  for (const auto &generated : result.generatedDeclarations) {
    const auto unit =
        result.sourceGraph.sourceUnitForPath(generated.declaration.source);
    const auto found = functions.find({unit, generated.declaration.start});
    if (found == functions.end()) {
      result.diagnostics.push_back(generationError(
          generated.declaration, "Generated function was not registered."));
      valid = false;
      continue;
    }
    const auto *info = found->second;
    const auto *function = info->declaration;
    if (tokenSpan(function->name()) != generated.declaration ||
        info->bodyDeclaration() != function) {
      result.diagnostics.push_back(generationError(
          generated.declaration,
          "Generated function collides with an active declaration."));
      valid = false;
      continue;
    }
    if (generated.contract) {
      const auto *snapshot = snapshots.at(generated.snapshotKey);
      auto diagnostics = validateGeneratedFunctionContract(
          result, model, *function, *generated.contract, snapshot->types);
      valid = valid && !hasErrorDiagnostics(diagnostics);
      result.diagnostics.insert(result.diagnostics.end(),
                                std::make_move_iterator(diagnostics.begin()),
                                std::make_move_iterator(diagnostics.end()));
      continue;
    }
    if (result.sourceGraph.isExported(unit, generated.declaration.start))
      continue;
    const auto module = result.sourceGraph.moduleForUnit(unit);
    if (declarations[{module, info->qualifiedName}] != 1) {
      result.diagnostics.push_back(
          generationError(generated.declaration,
                          "An unexported helper must have a fresh name. '" +
                              generated.name + "' is already declared."));
      valid = false;
    }
  }
  return valid;
}

void Frontend::mapDeclarationGenerationDiagnostics(FrontendResult &result) {
  if (result.generatedDeclarations.empty())
    return;
  for (auto &diagnostic : result.diagnostics)
    mapLocations(diagnostic, result.generatedDeclarations);
}

} // namespace lang
