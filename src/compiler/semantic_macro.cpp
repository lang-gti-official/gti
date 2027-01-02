#include "gti/mir_verification_cache.h"
#include "gti/parser.h"
#include "gti/staged_dependency_cache.h"
#include "mir_staged_program_codec.h"
#include "semantic_analyzer_impl.h"
#include "staged_dependency_results.h"
#include "verified_macro_unit.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <type_traits>
#include <utility>

// The single typed statement-expansion engine, selected by #macro syntax.

namespace lang {

auto SemanticVisitor::Impl::discoverMacroInput(
    const std::optional<Symbol> &symbol, const Call &call) const
    -> MacroInputDiscovery {
  using Status = MacroInputDiscovery::Status;
  if (!symbol || symbol->type != SemanticType::Function)
    return {};
  for (const auto &candidate : symbol->overloads) {
    const auto *decl = candidate.declaration;
    if (decl && decl->isProceduralMacro()) {
      if (symbol->overloads.size() != 1)
        return {Status::Conflict, decl, {}};
      const auto input = semanticModel.proceduralInputKind(*decl);
      if (!input)
        return {Status::InvalidSignature, decl, {}};
      // Use the written invocation's unit even for a generated callee with
      // a definition-owned lookup context.
      const auto provider = sourceUnitFor(decl->name());
      if (provider == sourceUnitFor(call.paren()))
        return {Status::SameUnit, decl, {}};
      const auto *path = exprAs<QualifiedName>(call.callee().get());
      const auto *variable = exprAs<Variable>(call.callee().get());
      const Token &name = path       ? path->name().last()
                          : variable ? variable->name()
                                     : call.paren();
      const auto *context = macroContext(name);
      const auto requester =
          context ? context->sourceUnit : sourceUnitFor(name);
      const auto offset = name.generated && context && context->definition
                              ? context->definitionOffset
                              : name.position;
      const auto visible = [&](SourceUnitId unit, std::size_t position) {
        return unit == requester
                   ? position < offset
                   : !sourceGraph ||
                         sourceGraph->isVisibleBefore(requester, unit, offset);
      };
      if (!visible(provider, decl->name().position))
        return {Status::NotYetVisible, decl, {}};
      if (path && requester == currentSourceUnit) {
        const auto &segments = path->name().segments;
        const NamePath qualifier(
            std::vector<Token>(segments.begin(), segments.end() - 1));
        for (const auto &segment :
             resolveNamespaceSegments(qualifier, currentNamespace)) {
          if (const auto *alias = findNamespaceAlias(segment.declaration);
              alias && !visible(alias->sourceUnit, alias->declaration.position))
            return {Status::NotYetVisible, decl, {}};
        }
      }
      return {Status::Resolved, decl, input};
    }
  }
  return {};
}

auto SemanticVisitor::Impl::analyzeCapturedCall(const Call &call) -> bool {
  // Resolution selects one syntax alternative before argument analysis.
  // Procedural definitions receive raw tokens; typed definitions use the
  // parser's expressions, preserving substitution and ordinary lexical scope.
  // A partial marked callee still uses the normal name-completion machinery;
  // failed macro lookup must not swallow an editor's completion request.
  if (const auto *name = exprAs<Variable>(call.callee().get());
      name && name->name().completion) {
    visitVariableExpr(*name);
    return true;
  }
  if (const auto *name = exprAs<QualifiedName>(call.callee().get());
      name && name->name().last().completion) {
    visitQualifiedNameExpr(*name);
    return true;
  }
  const auto symbol = resolveExpressionSymbol(call.callee());
  const auto selected = discoverMacroInput(symbol, call);
  using Status = MacroInputDiscovery::Status;
  const auto *procedural = selected.declaration;
  if (selected.status == Status::Resolved) {
    semanticModel.recordMacroDeclaration(call, *procedural);
  }
  const bool braced = call.paren().kind == TokenKind::RIGHT_BRACE;
  if (procedural) {
    currentType = SemanticType::Unknown;
    std::string message;
    if (selected.status == Status::Conflict)
      message = "A procedural macro name cannot have overloads or mix with "
                "functions or typed macros.";
    else if (selected.status == Status::NotYetVisible)
      message = "The procedural macro and its namespace aliases must be "
                "visible before invocation.";
    else if (selected.status == Status::InvalidSignature)
      message =
          "The selected procedural macro has no supported input signature.";
    else if (!call.typeArguments().empty() || !call.capturedArguments())
      message = "A procedural macro invocation requires name! {...} or "
                "name!({...}) without explicit type arguments.";
    else {
      const auto &tokens = call.capturedArguments()->tokens;
      const std::size_t groupStart = braced ? 0 : 1;
      const auto group = balancedSyntax(tokens, groupStart);
      if (!group.complete || tokens[groupStart].kind != TokenKind::LEFT_BRACE ||
          group.end + 1 + groupStart != tokens.size())
        message = "A procedural macro invocation requires exactly one braced "
                  "syntax group.";
      else if (std::any_of(tokens.begin(), tokens.end(), [](const auto &token) {
                 return syntaxDirective(token.kind);
               }))
        message = "Directives are forbidden in procedural macro input.";
      else if (selected.status == Status::SameUnit)
        message = "The initial procedural macro profile requires an imported "
                  "definition.";
      else if (tokens[groupStart].proceduralSource !=
               (selected.input == ProceduralInputKind::Source))
        message = "The procedural input grammar does not match the resolved "
                  "signature.";
      else
        return executeProceduralMacro(call, *procedural, groupStart);
    }
    diagnostics.push_back(
        makeDiagnostic(DiagnosticId::MacroExpansion, call.paren(), {message}));
    diagnostics.back().related.push_back(
        {tokenSpan(procedural->name()),
         "The procedural macro is declared here."});
    return true;
  }
  if (!call.capturedArguments())
    return false;
  const auto &capture = call.capturedArguments()->tokens;
  const auto opening = braced ? 0u : 1u;
  if (opening < capture.size() && capture[opening].proceduralSource) {
    diagnostics.push_back(
        makeDiagnostic(DiagnosticId::MacroExpansion, capture[opening],
                       {"The source macro is unavailable in this scope or "
                        "build configuration."}));
    currentType = SemanticType::Unknown;
    return true;
  }
  if (symbol && symbol->type == SemanticType::Function &&
      std::any_of(symbol->overloads.begin(), symbol->overloads.end(),
                  [](const auto &candidate) {
                    return candidate.record().macroExpansion;
                  })) {
    if (braced) {
      diagnostics.push_back(makeDiagnostic(
          DiagnosticId::MacroExpansion,
          call.capturedArguments()->tokens.front(),
          {"A typed macro requires a parenthesized argument list after '!'."}));
      currentType = SemanticType::Unknown;
      return true;
    }
    if (call.macroArgumentErrors().empty())
      return false;
    diagnostics.insert(diagnostics.end(), call.macroArgumentErrors().begin(),
                       call.macroArgumentErrors().end());
    currentType = SemanticType::Unknown;
    return true;
  }
  currentType = SemanticType::Unknown;
  diagnostics.push_back(makeDiagnostic(
      DiagnosticId::MacroExpansion, call.paren(),
      {"The name before '!' must resolve to a typed or procedural macro."}));
  return true;
}

// RFC 0018 warns once per macro and path about reading the build output
// tree. Compare against the diagnostics this analysis kept, not a separate
// record, so a speculative pass whose diagnostics were discarded cannot
// suppress the warning a later pass reports.
[[nodiscard]] static bool
repeatsBuildOutputWarning(const std::vector<Diagnostic> &diagnostics,
                          std::size_t end, const Diagnostic &warning) {
  return warning.code ==
             diagnosticDescriptor(DiagnosticId::MacroReadsBuildOutput).code &&
         std::any_of(diagnostics.begin(),
                     diagnostics.begin() + static_cast<std::ptrdiff_t>(end),
                     [&](const Diagnostic &earlier) {
                       return earlier.code == warning.code &&
                              earlier.message == warning.message;
                     });
}

// Execute only the selected imported declaration. Generated expressions then
// re-enter the caller's ordinary semantic and ownership flow through an alias.
auto SemanticVisitor::Impl::executeProceduralMacro(
    const Call &call, const FunctionDecl &definition, std::size_t groupStart)
    -> bool {
  const auto *function = semanticModel.findFunction(definition);
  const auto reject = [&](std::string message) {
    diagnostics.push_back(makeDiagnostic(DiagnosticId::MacroExpansion,
                                         call.paren(), {std::move(message)}));
    diagnostics.back().related.push_back(
        {tokenSpan(definition.name()),
         "The procedural macro is declared here."});
    currentType = SemanticType::Unknown;
  };
  // Signature discovery revisits the enclosing statement in an isolated
  // worker. Expanding again would assign fresh hygiene domains and a new
  // lambda identity. Only the exact suspended invocation can supply syntax.
  // Analyze it in the worker so no speculative bindings or loans escape.
  if (requestSession.lambdaQuery && function) {
    for (auto *owner = macroLookupBase; owner; owner = owner->macroLookupBase) {
      for (const auto &active : owner->proceduralActive) {
        if (active.invocation != &call ||
            active.request.first != function->id || !active.expression)
          continue;
        const auto start = diagnostics.size();
        currentType = analyze(*active.expression);
        if (hasErrorDiagnostics(std::span(diagnostics).subspan(start))) {
          currentType = SemanticType::Unknown;
          return true;
        }
        semanticModel.recordExpressionAlias(call, active.expression);
        if (const auto *info = semanticModel.findExpression(*active.expression))
          semanticModel.record(call, *info);
        return true;
      }
    }
  }
  noteConstexprAvailabilityObserved();
  const auto complete = [&] {
    if (function && sourceGraph &&
        sourceGraph->sameModule(sourceUnitFor(call.paren()),
                                function->sourceUnit)) {
      if (bodiesInProgress.contains(&definition)) {
        reject("Circular dependency between procedural macro definitions in "
               "this module.");
        return false;
      }
      if (!visitedFunctionDeclarations.contains(&definition)) {
        const auto before = diagnostics.size();
        ensureBodyAnalyzed(*function);
        function = semanticModel.findFunction(definition);
        if (hasErrorDiagnostics(std::span(diagnostics).subspan(before))) {
          currentType = SemanticType::Unknown;
          return false;
        }
      }
    }
    (void)requireBody(&definition);
    if (function && constexprDefinitionsAnalyzed.contains(&definition))
      return true;
    reject("The procedural definition must complete semantic analysis before "
           "expansion.");
    return false;
  };
  // The body of a deferred definition is only needed to run it.
  const auto &bodies = requestSession.bodyContext;
  const bool deferred =
      function && bodies && bodies->state(&definition) == BodyState::Deferred;
  if (!deferred && !complete())
    return true;
  if (macroExpansionDepth == 0) {
    macroExpandedBodies = 0;
    proceduralSyntaxBudget = std::make_shared<SyntaxBudget>();
    proceduralWork = requestSession.constexprWork
                         ? requestSession.constexprWork
                         : std::make_shared<ConstexprWorkBudget>();
  }
  if (!proceduralWork)
    proceduralWork = std::make_shared<ConstexprWorkBudget>();
  if (!proceduralSyntaxBudget)
    proceduralSyntaxBudget = std::make_shared<SyntaxBudget>();
  if (macroExpansionDepth >= compileLimits.macroDepth ||
      macroExpandedBodies >= compileLimits.macroExpansions) {
    reject("Procedural expansion exceeds the configured macro-depth or "
           "macro-expansions limit.");
    return true;
  }
  const auto &capture = *call.capturedArguments();
  // Only the braced group is observable by the macro. Spacing introduced
  // around its enclosing invocation parentheses cannot defeat cycle identity.
  const auto begin = capture.textRanges[groupStart].first;
  const auto end =
      capture.textRanges[capture.tokens.size() - 1 - groupStart].second;
  const auto activeRequest =
      std::pair{function->id, capture.text.substr(begin, end - begin)};
  if (std::ranges::find(proceduralActive, activeRequest,
                        &ActiveProceduralExpansion::request) !=
      proceduralActive.end()) {
    reject(
        "A recursive procedural expansion requires its own unfinished result.");
    return true;
  }
  struct ExpansionScope {
    Impl &owner;
    ~ExpansionScope() {
      --owner.macroExpansionDepth;
      owner.proceduralActive.pop_back();
    }
  } expansionScope{*this};
  ++macroExpansionDepth;
  ++macroExpandedBodies;
  proceduralActive.push_back({activeRequest, &call, {}});
  MacroLookupContext caller{.namespaceScope = currentNamespace,
                            .sourceUnit = currentSourceUnit,
                            .ownerClass = currentClass,
                            .staticMember = currentStaticMemberFunction,
                            .declarationOrder = currentDeclarationOrder};
  if (const auto *parent = macroContext(expressionToken(call)))
    caller = *parent;
  if (caller.lexicalLambdaDepth != lambdaDepth) {
    caller.localScopeBegin = 0;
    caller.localScopeEnd.reset();
  }
  caller.lexicalLambdaDepth = lambdaDepth;
  caller.localScopeEnd =
      std::min(caller.localScopeEnd.value_or(scopes.size()), scopes.size());
  const auto &site = expressionToken(call);
  caller.origin = ExpansionSite{
      {LambdaSite::MacroArgument, sourceUnitFor(site), site.position},
      site.expansion};
  const auto callerContext = ++nextExpansion;
  macroLookup.emplace(callerContext, std::move(caller));
  const auto definitionContext = ++nextExpansion;
  macroLookup.emplace(
      definitionContext,
      MacroLookupContext{
          .namespaceScope = function->namespaceScope,
          .sourceUnit = function->sourceUnit,
          .definition = true,
          .definitionOffset = definition.name().position,
          .localScopeBegin = scopes.size(),
          .lexicalLambdaDepth = lambdaDepth,
          .declarationOrder = declarationOrders.contains(&definition)
                                  ? declarationOrders.at(&definition)
                                  : currentDeclarationOrder,
          .evaluationOrder = currentDeclarationOrder,
          .invocation = expressionToken(call),
          .origin = ExpansionSite{
              {LambdaSite::MacroBody, sourceUnitFor(site), site.position},
              site.expansion}});
  try {
    std::vector<std::uint32_t> freshContexts;
    const auto makeArena = [&] {
      return SyntaxArena(
          definitionContext, callerContext,
          [&] {
            const auto fresh = ++nextExpansion;
            macroLookup.emplace(fresh, macroLookup.at(definitionContext));
            macroLookup.at(fresh).localBindingIdentity = fresh;
            freshContexts.push_back(fresh);
            return fresh;
          },
          {.nodes = compileLimits.syntaxNodes,
           .bytes = compileLimits.syntaxBytes,
           .tokens = compileLimits.syntaxTokens,
           .depth = compileLimits.syntaxDepth},
          [&] {
            throwIfCancelled();
            return false;
          },
          {{tokenSpan(call.paren()),
            "While expanding this procedural invocation."},
           {tokenSpan(definition.name()),
            "The procedural definition is here."}},
          proceduralSyntaxBudget,
          [&](std::size_t work) {
            if (work > compileLimits.constexprSteps -
                           std::min(proceduralWork->steps,
                                    compileLimits.constexprSteps))
              throw SyntaxLimitError(
                  &CompileLimits::constexprSteps,
                  "Procedural constexpr-steps limit exceeded.");
            proceduralWork->steps += work;
          });
    };
    const auto captureInput = [&](SyntaxArena &arena) {
      const auto captured = arena.capture(*call.capturedArguments());
      return groupStart == 0 ? captured : arena.group(captured, groupStart);
    };
    auto arena = makeArena();
    const auto input = captureInput(arena);
    // std.macro roots (RFC 0018): the caller is the package of the unit that
    // contains the outermost written invocation, which is the unit under
    // analysis even when another macro generated this call; the definition
    // is the package of the macro's own unit.
    MacroInputAccess fileInputs;
    if (auto *snapshot = sourceGraph ? sourceGraph->macroInputs() : nullptr) {
      const auto *callerUnit = sourceGraph->findUnit(currentSourceUnit);
      const auto *definitionUnit = sourceGraph->findUnit(function->sourceUnit);
      if (callerUnit && definitionUnit) {
        fileInputs.snapshot = snapshot;
        fileInputs.caller = snapshot->packageFor(callerUnit->path);
        fileInputs.definition = snapshot->packageFor(definitionUnit->path);
      }
    }
    MirProceduralRequest request{.arena = arena,
                                 .input = input,
                                 .cancelled =
                                     [&] {
                                       throwIfCancelled();
                                       return false;
                                     },
                                 .inputs = &fileInputs};
    std::optional<std::unordered_set<SourceUnitId>> producerUnits;
    for (std::size_t i = 0; i < request.types.size(); ++i) {
      const auto kind = static_cast<CompilerTypeKind>(
          static_cast<std::size_t>(CompilerTypeKind::SyntaxTokens) + i);
      const auto found = compilerTypeClasses.find(kind);
      // std.macro's handles are declared only when some unit imports it.
      if (found == compilerTypeClasses.end() &&
          kind >= CompilerTypeKind::MacroPackage)
        continue;
      if (found == compilerTypeClasses.end()) {
        reject("The trusted syntax capability declarations are unavailable.");
        return true;
      }
      const auto type = openClassType(found->second);
      if (kind >= CompilerTypeKind::MacroPackage && sourceGraph &&
          sourceGraph->findUnit(function->sourceUnit)) {
        // Optional file handles from an unrelated caller cannot occur in
        // the producer. Keep any reachable service, including transitive
        // private imports and implementation partners. Unknown ownership
        // leaves the original type in place.
        if (const auto *info = semanticModel.findClassType(type.classId);
            info && sourceGraph->findUnit(info->sourceUnit)) {
          if (!producerUnits)
            producerUnits =
                sourceGraph->proceduralDependencies(function->sourceUnit);
          if (!producerUnits->contains(info->sourceUnit))
            continue;
        }
      }
      request.types[i] = type;
    }
    // Identity is conservative: exact text/origins, incoming hygiene, lexical
    // declarations and generic substitutions. The immutable analysis itself
    // supplies definition/helper/module, compiler/profile and target identity.
    std::string key;
    const auto part = [&](std::string_view value) {
      key += std::to_string(value.size()) + ":";
      key += value;
    };
    const auto grammar =
        capture.tokens[groupStart].proceduralSource ? "source" : "tokens";
    part(grammar);
    part(std::to_string(function->id));
    part(std::to_string(currentSourceUnit));
    part(std::to_string(currentClass.value_or(0)));
    part(std::to_string(currentDeclarationOrder));
    part(compileLimitsIdentity(compileLimits));
    for (const auto &name : currentNamespace)
      part(name);
    part(call.capturedArguments()->text);
    for (const auto &token : call.capturedArguments()->tokens) {
      throwIfCancelled();
      part(token.source.text());
      part(std::to_string(token.position));
      part(std::to_string(token.line));
      part(std::to_string(token.sourceLength));
      part(std::to_string(token.expansion));
      part(token.generated ? "generated" : "written");
      part(std::to_string(static_cast<unsigned>(token.kind)));
      part(token.lexeme);
    }
    for (const auto &scope : scopes) {
      std::vector<std::string> bindings;
      for (const auto &[name, symbol] : scope)
        bindings.push_back(name + ":" + symbol.declaration.source.text() + ":" +
                           std::to_string(symbol.declaration.position) + ":" +
                           std::to_string(symbol.declaration.expansion) + ":" +
                           std::to_string(reinterpret_cast<std::uintptr_t>(
                               symbol.variableDeclaration)) +
                           ":" +
                           std::to_string(reinterpret_cast<std::uintptr_t>(
                               symbol.parameterDeclaration)));
      std::sort(bindings.begin(), bindings.end());
      part("scope");
      for (const auto &binding : bindings)
        part(binding);
    }
    const GenericSubstitution genericContext{
        .types = instanceTypeSubstitution, .values = instanceValueSubstitution};
    // A procedural body observes its definition, the limits and the argument
    // tokens: their kinds, spellings, adjacency and opaque spans. Arguments
    // written contiguously in one source therefore produce the same result
    // wherever they appear, at locations displaced with them. Generated or
    // already expanded arguments keep only their exact identity.
    const auto &written = *call.capturedArguments();
    const auto &first = written.tokens.front();
    std::string portableKey;
    std::size_t argumentOffset = 0;
    bool portable = written.textRanges.size() == written.tokens.size() &&
                    written.start == first.position;
    for (std::size_t i = 0; portable && i < written.tokens.size(); ++i) {
      const auto &token = written.tokens[i];
      portable = !token.generated && token.expansion == 0 &&
                 token.source == first.source &&
                 token.position >= written.start &&
                 written.textRanges[i].first == token.position - written.start;
    }
    if (portable) {
      const auto portablePart = [&](std::string_view value) {
        portableKey += std::to_string(value.size()) + ":";
        portableKey += value;
      };
      portablePart(grammar);
      portablePart(std::to_string(function->id));
      argumentOffset = portableKey.size();
      portablePart(compileLimitsIdentity(compileLimits));
      // std::macro::caller() differs between packages, so equal arguments
      // written in another package are a different request.
      portablePart(fileInputs.caller ? fileInputs.caller->identity : "");
      portablePart(written.text);
      for (const auto &token : written.tokens) {
        throwIfCancelled();
        portablePart(std::to_string(token.position - written.start));
        portablePart(std::to_string(token.line - first.line));
        portablePart(std::to_string(token.sourceLength));
        portablePart(std::to_string(static_cast<unsigned>(token.kind)));
        portablePart(token.lexeme);
      }
    }
    // Either engine's results are kept and reused alike. Whatever outlives
    // the process is keyed on the engine that made it (proceduralEngine).
    const bool allowReplay =
        reuseConstantEvaluations && !std::getenv("GTI_MACRO_DISABLE_REPLAY");
    auto local = std::find_if(
        proceduralExpansions.begin(), proceduralExpansions.end(),
        [&](const auto &entry) {
          return allowReplay && entry.key == key &&
                 entry.genericContext.types == genericContext.types &&
                 entry.genericContext.values == genericContext.values;
        });
    // Displacement of this invocation from the one a portable result was
    // produced for. An exact reuse stays where it is.
    bool relocated = false;
    if (local == proceduralExpansions.end() && allowReplay && portable) {
      if (const auto found = proceduralPortableExpansions.find(portableKey);
          found != proceduralPortableExpansions.end()) {
        local = proceduralExpansions.begin() +
                static_cast<std::ptrdiff_t>(found->second);
        relocated = true;
      }
    }
    // Generated tokens and nested expansions cannot reuse a saved result.
    // They can still run a fixed dependency's program: the input arena,
    // lookup, scopes, budgets and hygiene all come from this invocation.
    const auto &effects = requestSession.programConcreteEffects;
    auto cache =
        adoptedPreamble && applicationBodies && applicationBodies->macros
            ? applicationBodies->macros
        : proceduralVerificationCache
            ? proceduralVerificationCache->stagedDependencies
            : nullptr;
    // Program ownership survives even when every invocation must run.
    // It provides no syntax and cannot satisfy an expansion lookup.
    const bool programEligible =
        reuseConstantEvaluations && !proceduralWork->stagingDepth &&
        !definition.name().generated && !definition.name().expansion &&
        (!effects || effects->invalidInstances.empty());
    const bool reusable = programEligible && allowReplay;
    // Only an outermost invocation (depth 1) with a budget of its own (no
    // stagingDepth) looks in a table of an earlier build or of a package, or
    // adds to one. An inner invocation shares its outer one's step budget; it
    // can only repeat a result of this analysis (local above).
    const bool eligible = reusable && portable && macroExpansionDepth == 1;
    // Inside a compiled library the producer has checked this exact
    // invocation. Require both source files to be owned by the same table.
    // Dense declaration and unit IDs can differ in the consuming program.
    bool packaged = false;
    if (eligible && proceduralVerificationCache && sourceGraph &&
        !proceduralVerificationCache->packageExpansions.empty()) {
      const auto &packages = proceduralVerificationCache->packageExpansions;
      const auto owner = packages.find(function->sourceUnit);
      const auto callerUnit = packages.find(currentSourceUnit);
      if (owner != packages.end() && callerUnit != packages.end() &&
          owner->second && owner->second == callerUnit->second &&
          sourceGraph->sourceUnitForPath(first.source.text()) ==
              currentSourceUnit &&
          sourceGraph->sourceUnitForPath(definition.name().source.text()) ==
              function->sourceUnit) {
        cache = owner->second;
        packaged = true;
      }
    }
    const bool independent = reusable && !packaged && cache;
    const bool independentlyObserved =
        independent && cache->independentExpansion(function->sourceUnit);
    std::string dependencyKey;
    std::optional<ProceduralCachedExpansion> restored;
    const auto *reused =
        local == proceduralExpansions.end() ? nullptr : &*local;
    const bool fixedDefinition =
        independent && eligible && cache->fixed(function->sourceUnit);
    const auto projectInput =
        !reused && independent && eligible && !fixedDefinition
            ? cache->projectMacroInput(function->sourceUnit)
            : std::string_view{};
    if (!reused && (packaged || fixedDefinition || !projectInput.empty())) {
      if (packaged) {
        const auto add = [&](std::string_view value) {
          dependencyKey += std::to_string(value.size()) + ":";
          dependencyKey += value;
        };
        add(grammar);
        add(definition.name().source.text());
        add(std::to_string(definition.name().position));
        add(first.source.text());
        add(std::to_string(written.start));
        add(std::string_view(portableKey).substr(argumentOffset));
      } else {
        dependencyKey = projectInput.empty() ? "macro:" : "project-macro:";
        dependencyKey += std::to_string(function->sourceUnit) + ":" +
                         std::to_string(definition.name().position) + ":";
        dependencyKey.append(projectInput);
        dependencyKey += portableKey;
      }
      auto saved = independentlyObserved
                       ? cache->findObservedExpansion(dependencyKey)
                       : std::string_view{};
      const bool fromObservedTable = !saved.empty();
      if (!fromObservedTable)
        saved = cache->find(dependencyKey);
      if (auto decoded = decodeStagedExpansion(saved);
          decoded && (!fromObservedTable || !decoded->observations.empty())) {
        auto syntax =
            std::make_shared<SyntaxCapture>(std::move(decoded->syntax));
        Parser parser(syntax);
        auto expression = parser.parseExpression();
        if (expression && !parser.hadError() &&
            (decoded->observations.empty() ||
             (fromObservedTable && fileInputs.snapshot &&
              fileInputs.snapshot->replay(decoded->observations)))) {
          restored.emplace(ProceduralCachedExpansion{
              .sealed = {std::move(expression), std::move(syntax), {}},
              .caller = decoded->caller,
              .definition = decoded->definition,
              .fresh = std::move(decoded->fresh),
              .storage = decoded->storage,
              .steps = decoded->steps,
              .nativeObjectLayout = decoded->nativeObjectLayout,
              .source = decoded->source,
              .sourceBegin = decoded->start,
              .sourceEnd = decoded->start + written.text.size(),
              .sourceLine = decoded->line,
              .observations = std::move(decoded->observations)});
          reused = &*restored;
          relocated = true;
          if (packaged) {
            ++proceduralVerificationCache->packageExpansionHits;
          } else {
            if (fromObservedTable)
              cache->retainObservedExpansion(dependencyKey, saved);
            else
              cache->retain(dependencyKey, saved);
            ++cache->expansions;
          }
        }
      }
    }
    struct ProducedExpansion {
      SyntaxBudget storage;
      std::size_t steps, retainedBytes;
      bool nativeObjectLayout, hasWarnings;
      std::vector<Diagnostic> localWarnings;
    };
    const auto fitsLocally = [&](std::size_t retainedBytes) {
      constexpr std::size_t localLimit = 8 * 1024 * 1024;
      return proceduralExpansions.size() < 256 &&
             retainedBytes <=
                 localLimit - std::min(proceduralCacheBytes, localLimit);
    };
    std::optional<ProducedExpansion> produced;
    std::optional<SealedSyntaxExpression> sealed;
    std::string programKey;
    if (programEligible && !packaged && cache &&
        cache->fixedForProgram(function->sourceUnit) &&
        !requestSession.layoutAssertionWork && proceduralVerificationCache &&
        proceduralVerificationCache->stagedDependencies == cache) {
      programKey = StagedDependencyCache::programPrefix +
                   std::to_string(function->sourceUnit) + ":" +
                   std::to_string(definition.name().position) + ":" +
                   std::to_string(function->id) + ":" + grammar + ":" +
                   compileLimitsIdentity(compileLimits);
      if (reused && !cache->find(programKey).empty())
        cache->retain(programKey, cache->find(programKey));
    }
    if (reused) {
      const StagedWorkScope replayWork(true, StagedWorkPhase::Replay);
      if (std::getenv("GTI_TRACE_MACRO_UNITS"))
        std::fprintf(stderr, "macro-replay\n");
      if (workMetrics)
        ++workMetrics->proceduralExpansionReuses;
      const auto replay = [&](std::size_t cost, std::size_t &used,
                              std::size_t CompileLimits::*member) {
        const auto limit = compileLimits.*member;
        if (cost > limit - std::min(used, limit))
          throw SyntaxLimitError(
              member,
              "Procedural resource limit exceeded during cache replay.");
        used += cost;
      };
      replay(reused->steps, proceduralWork->steps,
             &CompileLimits::constexprSteps);
      replay(reused->storage.nodes, proceduralSyntaxBudget->nodes,
             &CompileLimits::syntaxNodes);
      replay(reused->storage.bytes, proceduralSyntaxBudget->bytes,
             &CompileLimits::syntaxBytes);
      replay(reused->storage.tokens, proceduralSyntaxBudget->tokens,
             &CompileLimits::syntaxTokens);
      if (reused->nativeObjectLayout)
        semanticModel.requireNativeObjectLayout();
      std::unordered_map<std::uint32_t, std::uint32_t> contexts{
          {reused->caller, callerContext},
          {reused->definition, definitionContext}};
      for (const auto old : reused->fresh) {
        const auto fresh = ++nextExpansion;
        macroLookup.emplace(fresh, macroLookup.at(definitionContext));
        macroLookup.at(fresh).localBindingIdentity = fresh;
        contexts.emplace(old, fresh);
      }
      // Every location a procedural result carries derives from a span of
      // its arguments. Those inside the producing invocation's arguments
      // move with them; any other location names fixed source.
      const auto &producerSource = reused->source.text();
      const auto within = [&](const std::string &source, std::size_t position) {
        return relocated && source == producerSource &&
               position >= reused->sourceBegin && position <= reused->sourceEnd;
      };
      const auto moved = [&](std::size_t position) {
        return position - reused->sourceBegin + written.start;
      };
      const auto movedLine = [&](int line) {
        return line - reused->sourceLine + first.line;
      };
      const auto relocateSpan = [&](SourceSpan &span) {
        if (!within(span.source, span.start))
          return;
        span.source = first.source.text();
        span.end = moved(span.end);
        span.start = moved(span.start);
        span.line = movedLine(span.line);
      };
      const auto relocateCapture = [&](SyntaxCapture &capture) {
        for (auto &origin : capture.origins)
          relocateSpan(origin);
        if (!capture.tokens.empty())
          capture.start = capture.tokens.front().position;
      };
      const auto remap = [&](const Token &original) {
        throwIfCancelled();
        Token copy = original;
        if (const auto found = contexts.find(copy.expansion);
            found != contexts.end())
          copy.expansion = found->second;
        if (within(copy.source.text(), copy.position)) {
          copy.source = first.source;
          copy.position = moved(copy.position);
          copy.line = movedLine(copy.line);
        }
        return copy;
      };
      auto syntax = std::make_shared<SyntaxCapture>(*reused->sealed.syntax);
      for (auto &token : syntax->tokens)
        token = remap(token);
      relocateCapture(*syntax);
      auto trace = reused->sealed.expansionTrace;
      for (auto &related : trace)
        relocateSpan(related.span);
      if (restored)
        trace = {{tokenSpan(call.paren()),
                  "While expanding this procedural invocation."},
                 {tokenSpan(definition.name()),
                  "The procedural definition is here."}};
      sealed = SealedSyntaxExpression{
          cloneExpr(*reused->sealed.expression, 0,
                    {.token = remap, .capture = relocateCapture}),
          std::move(syntax), std::move(trace)};
      const auto warningsBegin = diagnostics.size();
      for (const auto &warning : reused->warnings)
        if (!repeatsBuildOutputWarning(diagnostics, warningsBegin, warning))
          diagnostics.push_back(warning);
      for (auto i = warningsBegin; i < diagnostics.size(); ++i) {
        relocateSpan(diagnostics[i].primary);
        for (auto &related : diagnostics[i].related)
          relocateSpan(related.span);
        for (auto &fix : diagnostics[i].fixes)
          relocateSpan(fix.span);
      }
    } else {
      const auto stepsBefore = proceduralWork->steps;
      const auto storageBefore = *proceduralSyntaxBudget;
      const auto warningsBefore = diagnostics.size();
      auto context = makeConstexprInterpreter();
      context.work = proceduralWork;
      context.requireMir = true;
      context.allowVoidCompletion = true;
      context.procedural = &request;
      if (workMetrics && !proceduralExecutor())
        ++workMetrics->proceduralExecutions;
      // A program reference alone lacks current failure and source maps.
      // Rebuild the root HIR and verify restored MIR before admitting a unit.
      const auto previous =
          programKey.empty() ? std::string_view{} : cache->find(programKey);
      // The program reference may already name the package's own row.
      // Preserve that storage decision on edit. It conveys no permission
      // to execute the row: only a verified unit can serve the invocation.
      if (!previous.empty() && proceduralVerificationCache) {
        const auto *store = proceduralVerificationCache->stagedMacroStore();
        auto ref = mir_detail::StagedProgramCodec::invocation(previous);
        if (store && ref && ref->root == 1 &&
            store->containsPackageProgram(ref->key))
          request.programReference = previous;
      }
      {
        if (deferred && !complete())
          return true;
        auto result = executeStagedConstexpr(&definition, {}, {}, {},
                                             call.paren(), context);
        // A procedural closure executes only as verified MIR, so a staging
        // rejection with a known reason is this invocation's failure.
        if (!result)
          result = std::move(context.stagingRejection);
        if (!result || !context.proceduralResult) {
          if (context.proceduralDiagnostic) {
            diagnostics.push_back(std::move(*context.proceduralDiagnostic));
          } else if (result) {
            auto text =
                proceduralFailureText(definition.name().lexeme, result->failure,
                                      result->detail, context.nativeFailure);
            reject(std::move(text.message));
            if (!text.hint.empty())
              diagnostics.back().hints.push_back(std::move(text.hint));
          } else {
            reject("The procedural closure could not be staged as verified "
                   "MIR.");
          }
          if (result && !diagnostics.empty()) {
            if (!result->limitHint.empty())
              diagnostics.back().hints.push_back(result->limitHint);
            if (!result->location.lexeme.empty())
              diagnostics.back().related.push_back(
                  {tokenSpan(result->location), "Evaluation stopped here."});
          }
          // A refusal adds nothing to the error that caused it, and the
          // interpreter reports only that error. It stays in the list, out
          // of sight, until the analysis ends (settleOmittedRefusals).
          if (context.refusalExplained) {
            diagnostics.back().omittedRefusal = true;
            diagnostics.back().severity = DiagnosticSeverity::Warning;
          }
          currentType = SemanticType::Unknown;
          return true;
        }
      }
      // Full staging can also execute the exact dependency program with
      // new input. Count only a verified store hit and a successful run
      // of the same entry, never a fresh lowering after a damaged record.
      if (context.restoredProceduralProgram && !previous.empty()) {
        using Codec = mir_detail::StagedProgramCodec;
        const auto before = Codec::invocation(previous);
        const auto after = Codec::invocation(request.programReference);
        if (before && after && before->key == after->key &&
            before->root == after->root)
          ++cache->programs;
      }
      sealed = std::move(context.proceduralResult);
      // RFC 0018: reading the build output tree is allowed, but such an
      // expansion may change on every build. Warn once per macro and path;
      // the warning is cached and replayed with the expansion.
      for (const auto &observation : fileInputs.observations) {
        if (!observation.path.starts_with("build/gti/"))
          continue;
        auto warning = makeDiagnostic(
            DiagnosticId::MacroReadsBuildOutput, call.paren(),
            {std::string(definition.name().lexeme), observation.path});
        if (!repeatsBuildOutputWarning(diagnostics, diagnostics.size(),
                                       warning))
          diagnostics.push_back(std::move(warning));
      }
      // Keep clean program references independent of the per-analysis
      // syntax budget. A late macro still benefits on the next edit even
      // if earlier results used all the expansion slots.
      if (diagnostics.size() != warningsBefore)
        request.programReference.clear();
      const SyntaxBudget storage{
          proceduralSyntaxBudget->nodes - storageBefore.nodes,
          proceduralSyntaxBudget->bytes - storageBefore.bytes,
          proceduralSyntaxBudget->tokens - storageBefore.tokens};
      const auto retainedBytes =
          storage.bytes + key.size() +
          sealed->syntax->tokens.size() * sizeof(Token) * 2;
      produced = ProducedExpansion{
          .storage = storage,
          .steps = proceduralWork->steps - stepsBefore,
          .retainedBytes = retainedBytes,
          .nativeObjectLayout = context.proceduralNativeLayout,
          .hasWarnings = diagnostics.size() != warningsBefore};
      // Fewer diagnostics than before is a change too (hasWarnings), with no
      // warnings to copy. Both readers below then keep nothing: a saved row
      // needs !hasWarnings and a local entry needs the warnings themselves.
      if (allowReplay && diagnostics.size() > warningsBefore &&
          fitsLocally(retainedBytes))
        produced->localWarnings.assign(diagnostics.begin() + warningsBefore,
                                       diagnostics.end());
    }
    if (fileInputs.snapshot) {
      const auto *owner = sourceGraph->findUnit(currentSourceUnit);
      fileInputs.snapshot->record(
          reused ? reused->observations : fileInputs.observations,
          owner ? owner->path.generic_string() : std::string{});
    }
    std::shared_ptr<const Expr> expression = sealed->expression;
    if (consumeDeclarationGeneration &&
        consumeDeclarationGeneration(call, definition, *expression)) {
      Token token = call.paren();
      token.kind = TokenKind::FALSE;
      token.lexeme = "false";
      token.literal = false;
      expression = std::make_shared<const LiteralExpr>(std::move(token), false);
    }
    proceduralActive.back().expression = expression;
    const auto diagnosticStart = diagnostics.size();
    // Trace-only: the frontend's check of the expansion.
    const auto checkStart = std::chrono::steady_clock::now();
    const auto resultType = analyze(*expression);
    const bool expansionFailed =
        hasErrorDiagnostics(std::span(diagnostics).subspan(diagnosticStart));
    if (expansionFailed)
      for (std::size_t i = diagnosticStart; i < diagnostics.size(); ++i) {
        diagnostics[i].related.push_back(
            {tokenSpan(call.paren()), "In this procedural expansion."});
        diagnostics[i].related.push_back(
            {tokenSpan(definition.name()),
             "The procedural macro is declared here."});
      }
    if (request.traceRequest)
      std::fprintf(stderr, "macro-check request=%llu check_us=%llu\n",
                   static_cast<unsigned long long>(request.traceRequest),
                   static_cast<unsigned long long>(
                       std::chrono::duration_cast<std::chrono::microseconds>(
                           std::chrono::steady_clock::now() - checkStart)
                           .count()));
    if (expansionFailed) {
      synthesizedExpressions.push_back(expression);
      currentType = SemanticType::Unknown;
      return true;
    }
    if (!programKey.empty() && !request.programReference.empty()) {
      writeBodyDependentCache([cache, key = std::move(programKey),
                               value = std::move(request.programReference)] {
        cache->retain(key, value);
      });
    }
    if (produced && allowReplay) {
      auto &facts = *produced;
      const bool observed = !fileInputs.observations.empty();
      // The wire row retains the finished syntax and the work it must
      // charge, independent of the local cache's temporary arena estimate.
      const auto room = dependencyKey.empty()
                            ? 0
                            : cache->expansionRoom(dependencyKey.size());
      if (room && (!observed || independentlyObserved) && !facts.hasWarnings &&
          std::ranges::none_of(fileInputs.observations,
                               [](const auto &file) {
                                 return file.path.starts_with("build/gti/");
                               }) &&
          std::ranges::all_of(sealed->syntax->tokens, [&](const Token &token) {
            return !token.expansion || token.expansion == callerContext ||
                   token.expansion == definitionContext ||
                   std::ranges::find(freshContexts, token.expansion) !=
                       freshContexts.end();
          })) {
        auto bytes = encodeStagedExpansion(
            {.syntax = *sealed->syntax,
             .caller = callerContext,
             .definition = definitionContext,
             .fresh = freshContexts,
             .storage = facts.storage,
             .steps = facts.steps,
             .nativeObjectLayout = facts.nativeObjectLayout,
             .source = first.source,
             .start = written.start,
             .line = first.line,
             .observations = fileInputs.observations},
            room);
        if (auto publish = cache->deferExpansion(std::move(dependencyKey),
                                                 std::move(bytes), observed))
          writeBodyDependentCache(
              [cache, publish = std::move(publish)] { publish(*cache); });
      }

      if (fitsLocally(facts.retainedBytes) &&
          (!facts.hasWarnings || !facts.localWarnings.empty())) {
        proceduralCacheBytes += facts.retainedBytes;
        if (!portableKey.empty())
          proceduralPortableExpansions.try_emplace(portableKey,
                                                   proceduralExpansions.size());
        proceduralExpansions.push_back(ProceduralCachedExpansion{
            .key = std::move(key),
            .genericContext = genericContext,
            .sealed = *sealed,
            .caller = callerContext,
            .definition = definitionContext,
            .fresh = std::move(freshContexts),
            .storage = facts.storage,
            .retainedBytes = facts.retainedBytes,
            .steps = facts.steps,
            .nativeObjectLayout = facts.nativeObjectLayout,
            .warnings = std::move(facts.localWarnings),
            .portableKey = std::move(portableKey),
            .source = first.source,
            .sourceBegin = written.start,
            .sourceEnd = written.start + written.text.size(),
            .sourceLine = first.line,
            .observations = fileInputs.observations});
      }
    }
    semanticModel.recordExpressionAlias(call, expression);
    if (const auto *info = semanticModel.findExpression(*expression))
      semanticModel.record(call, *info);
    currentType = resultType;
  } catch (const SyntaxLimitError &error) {
    reject(error.what());
    diagnostics.back().hints.push_back(compileLimitHint(
        compileLimitInfo(error.limit), compileLimits.*error.limit));
  } catch (const SyntaxError &error) {
    reject(error.what());
  }
  return true;
}

namespace {

void macroRelated(Diagnostic &diagnostic, SourceSpan span,
                  std::string message) {
  if (std::any_of(diagnostic.related.begin(), diagnostic.related.end(),
                  [&](const auto &related) {
                    return related.span.source == span.source &&
                           related.span.start == span.start &&
                           related.span.end == span.end &&
                           related.message == message;
                  }))
    return;
  if (diagnostic.related.size() < 128) {
    diagnostic.related.push_back({span, std::move(message)});
    return;
  }
  constexpr std::string_view truncated =
      "Additional macro expansion context was truncated at 128 related sites.";
  if (std::find(diagnostic.hints.begin(), diagnostic.hints.end(), truncated) ==
      diagnostic.hints.end())
    diagnostic.hints.emplace_back(truncated);
}

// Resolve only the syntactic shadowing of expression parameters. Actual local
// identities, types, places, loans and cleanup remain ordinary semantic facts.
// This pass prevents substitution from replacing uses of a macro-local binder.
struct MacroParameterUses {
  std::vector<std::unordered_set<std::string>> scopes{{}};
  std::unordered_set<const Expr *> unbound;
  std::function<const StmtList *(const ConditionalStmt &)> activeBranch;

  bool bound(std::string_view name) const {
    return std::any_of(scopes.rbegin(), scopes.rend(), [&](const auto &scope) {
      return scope.contains(std::string(name));
    });
  }

  void expression(const ExprPtr &value) {
    if (!value)
      return;
    AstCloneOptions inspection;
    inspection.expression = [&](const Expr &node) -> ExprPtr {
      if (const auto *variable = exprAs<Variable>(&node);
          variable && !bound(variable->name().lexeme))
        unbound.insert(&node);
      if (const auto *assignment = exprAs<Assign>(&node);
          assignment && assignment->path().segments.size() == 1 &&
          !bound(assignment->name().lexeme))
        unbound.insert(&node);
      if (const auto *pack = exprAs<PackExpansion>(&node);
          pack && !bound(pack->name().lexeme))
        unbound.insert(&node);
      return nullptr;
    };
    (void)cloneExpr(*value, 0, inspection);
  }

  void scoped(const StmtPtr &value) {
    scopes.emplace_back();
    statement(value.get());
    scopes.pop_back();
  }

  void statement(const Stmt *value) {
    if (!value)
      return;
    switch (value->stmtKind()) {
    case StmtKind::BlockStmt: {
      scopes.emplace_back();
      for (const auto &child :
           static_cast<const BlockStmt &>(*value).statements())
        statement(child.get());
      scopes.pop_back();
      break;
    }
    case StmtKind::VariableDecl: {
      const auto &local = static_cast<const VariableDecl &>(*value);
      // Ordinary GTI initializes before introducing the new binding.
      expression(local.initializer());
      scopes.back().insert(local.name().lexeme);
      break;
    }
    case StmtKind::StructuredBindingDecl: {
      const auto &local = static_cast<const StructuredBindingDecl &>(*value);
      expression(local.initializer());
      for (const auto &binding : local.bindings())
        scopes.back().insert(binding.name().lexeme);
      break;
    }
    case StmtKind::ExpressionStmt:
      expression(static_cast<const ExpressionStmt &>(*value).expression());
      break;
    case StmtKind::ReturnStmt:
      expression(static_cast<const ReturnStmt &>(*value).value());
      break;
    case StmtKind::IfStmt: {
      const auto &branch = static_cast<const IfStmt &>(*value);
      scopes.emplace_back();
      statement(branch.initializer().get());
      expression(branch.condition());
      scoped(branch.thenBranch());
      scoped(branch.elseBranch());
      scopes.pop_back();
      break;
    }
    case StmtKind::ForStmt: {
      const auto &loop = static_cast<const ForStmt &>(*value);
      scopes.emplace_back();
      statement(loop.initializer().get());
      expression(loop.condition());
      expression(loop.increment());
      scoped(loop.body());
      scopes.pop_back();
      break;
    }
    case StmtKind::WhileStmt: {
      const auto &loop = static_cast<const WhileStmt &>(*value);
      expression(loop.condition());
      scoped(loop.body());
      break;
    }
    case StmtKind::DoWhileStmt: {
      const auto &loop = static_cast<const DoWhileStmt &>(*value);
      scoped(loop.body());
      expression(loop.condition());
      break;
    }
    case StmtKind::RangeForStmt: {
      const auto &loop = static_cast<const RangeForStmt &>(*value);
      scopes.emplace_back();
      statement(loop.initializer().get());
      statement(loop.lowered().get());
      scopes.pop_back();
      break;
    }
    case StmtKind::ConditionalStmt:
      if (const auto *selected =
              activeBranch(static_cast<const ConditionalStmt &>(*value)))
        for (const auto &child : *selected)
          statement(child.get());
      break;
    default:
      break; // Eligibility validation rejects unsupported statement families.
    }
  }
};
} // namespace

auto SemanticVisitor::Impl::analyzeMacroSelection(
    const Call &call, const CallableCandidate &selected,
    const std::vector<SemanticType> &typeArguments,
    const std::vector<CompileTimeValue> &valueArguments) -> bool {
  if (!selected.record().macroExpansion)
    return false;
  const bool probe = macroProbe && macroProbeCall == &call;
  const bool openStatement =
      macroStatementCall == &call &&
      std::any_of(selected.parameterTypes.begin(),
                  selected.parameterTypes.end(), [&](const SemanticType &type) {
                    return containsOpenTypeParameter(type);
                  });
  if (!probe && !openStatement) {
    diagnostics.push_back(
        makeDiagnostic(DiagnosticId::MacroExpansion, call.paren(),
                       {"A typed macro must be invoked as a complete "
                        "expression statement."}));
    currentType = SemanticType::Unknown;
    return true;
  }
  // There is no eager parameter boundary. Both the single-candidate and
  // overload-set paths must select the same statement-template contract.
  ResolvedCallInfo info{.function = selected.id,
                        .declaration = selected.declaration,
                        .returnType = selected.returnType,
                        .parameterTypes = selected.parameterTypes,
                        .typeArguments = typeArguments,
                        .valueArguments = valueArguments,
                        .requirements = selected.requirements,
                        .tracksCaller = selected.record().tracksCaller};
  if (probe)
    semanticModel.record(call, std::move(info));
  else
    recordSelectedCallOccurrence(call, std::move(info));
  currentType = callExpressionType(selected.returnType);
  return true;
}

auto SemanticVisitor::Impl::macroContext(const Token &token) const
    -> const MacroLookupContext * {
  const auto found = macroLookup.find(token.expansion);
  if (found != macroLookup.end())
    return &found->second;
  return macroLookupBase ? macroLookupBase->macroContext(token) : nullptr;
}

auto SemanticVisitor::Impl::localSymbolKey(const Token &token) const
    -> std::string {
  if (const auto *context = macroContext(token);
      context && context->localBindingIdentity)
    return token.lexeme + "$fresh$" +
           std::to_string(context->localBindingIdentity);
  return token.lexeme;
}

auto SemanticVisitor::Impl::macroLocalScopeRange(const Token &token) const
    -> MacroLocalScopeRange {
  const auto *context = macroContext(token);
  // Lambda captures are initialized in the enclosing domain, but the body
  // owns a fresh scope stack. An enclosing argument's numeric bounds must
  // neither hide lambda locals nor grant access to discarded outer frames.
  if (context && context->lexicalLambdaDepth != lambdaDepth)
    return {0, scopes.size()};
  const std::size_t end = context && context->localScopeEnd
                              ? std::min(scopes.size(), *context->localScopeEnd)
                              : scopes.size();
  const std::size_t begin = context && context->definition
                                ? std::min(end, context->localScopeBegin)
                                : 0;
  return {begin, end,
          context ? std::span(context->queryScopes)
                  : std::span<const MacroLookupContext::ScopeOverlay>()};
}

SemanticVisitor::Impl::MacroLookupScope::MacroLookupScope(
    Impl &owner, const MacroLookupContext &context)
    : owner(owner), namespaceScope(std::move(owner.currentNamespace)),
      sourceUnit(owner.currentSourceUnit), ownerClass(owner.currentClass),
      staticMember(owner.currentStaticMemberFunction),
      declarationOrder(owner.currentDeclarationOrder) {
  owner.currentNamespace = context.namespaceScope;
  owner.currentSourceUnit = context.sourceUnit;
  owner.currentClass = context.ownerClass;
  owner.currentStaticMemberFunction = context.staticMember;
  owner.currentDeclarationOrder =
      context.evaluationOrder.value_or(context.declarationOrder);
}

SemanticVisitor::Impl::MacroLookupScope::~MacroLookupScope() {
  owner.currentNamespace = std::move(namespaceScope);
  owner.currentSourceUnit = sourceUnit;
  owner.currentClass = ownerClass;
  owner.currentStaticMemberFunction = staticMember;
  owner.currentDeclarationOrder = declarationOrder;
}

auto SemanticVisitor::Impl::validMacroBody(const Stmt &statement,
                                           std::size_t ownLoopDepth) const
    -> bool {
  const auto expressionAllowed = [](const Expr &expression) {
    bool allowed = true;
    AstCloneOptions inspection;
    inspection.expression = [&](const Expr &node) -> ExprPtr {
      switch (node.exprKind()) {
      case ExprKind::Lambda:
      case ExprKind::MemberRequirement:
      case ExprKind::ConceptTest:
      case ExprKind::PackFold:
        allowed = false;
        break;
      case ExprKind::Unary: {
        const auto kind = static_cast<const Unary &>(node).oper().kind;
        // Caller-written propagation retains its ordinary meaning, but a void
        // template cannot silently introduce a return from its caller.
        // Likewise it cannot introduce a suspension point.
        if (kind == TokenKind::QUESTION || kind == TokenKind::AWAIT)
          allowed = false;
        break;
      }
      case ExprKind::ArrayInitializer:
      case ExprKind::Assign:
      case ExprKind::Binary:
      case ExprKind::Call:
      case ExprKind::ConditionalExpr:
      case ExprKind::Conversion:
      case ExprKind::DirectInitializer:
      case ExprKind::DereferenceSet:
      case ExprKind::Get:
      case ExprKind::Grouping:
      case ExprKind::Index:
      case ExprKind::IndexSet:
      case ExprKind::LayoutQuery:
      case ExprKind::LiteralExpr:
      case ExprKind::Logical:
      case ExprKind::PackExpansion:
      case ExprKind::PlaceSet:
      case ExprKind::Postfix:
      case ExprKind::QualifiedName:
      case ExprKind::This:
      case ExprKind::Set:
      case ExprKind::Variable:
        break;
      }
      return nullptr;
    };
    (void)cloneExpr(expression, 0, inspection);
    return allowed;
  };
  if (stmtAs<UsingDecl>(&statement))
    return true;
  if (const auto *block = stmtAs<BlockStmt>(&statement))
    return !block->isUnsafe() &&
           std::all_of(block->statements().begin(), block->statements().end(),
                       [&](const StmtPtr &child) {
                         return child && validMacroBody(*child, ownLoopDepth);
                       });
  if (const auto *branch = stmtAs<IfStmt>(&statement))
    return !branch->isConstexpr() &&
           (!branch->initializer() ||
            validMacroBody(*branch->initializer(), ownLoopDepth)) &&
           expressionAllowed(*branch->condition()) && branch->thenBranch() &&
           validMacroBody(*branch->thenBranch(), ownLoopDepth) &&
           (!branch->elseBranch() ||
            validMacroBody(*branch->elseBranch(), ownLoopDepth));
  if (const auto *branch = stmtAs<ConditionalStmt>(&statement)) {
    const StmtList *active = branch->activeBranch(target);
    return !active ||
           std::all_of(active->begin(), active->end(),
                       [&](const StmtPtr &child) {
                         return child && validMacroBody(*child, ownLoopDepth);
                       });
  }
  if (const auto *expression = stmtAs<ExpressionStmt>(&statement))
    return expressionAllowed(*expression->expression());
  if (const auto *returned = stmtAs<ReturnStmt>(&statement))
    return !returned->value() || expressionAllowed(*returned->value());
  if (const auto *local = stmtAs<VariableDecl>(&statement))
    return !local->isStatic() &&
           (!local->initializer() || expressionAllowed(*local->initializer()));
  if (const auto *local = stmtAs<StructuredBindingDecl>(&statement))
    return expressionAllowed(*local->initializer());
  if (const auto *loop = stmtAs<ForStmt>(&statement))
    return (!loop->initializer() ||
            validMacroBody(*loop->initializer(), ownLoopDepth)) &&
           (!loop->condition() || expressionAllowed(*loop->condition())) &&
           (!loop->increment() || expressionAllowed(*loop->increment())) &&
           loop->body() && validMacroBody(*loop->body(), ownLoopDepth + 1);
  if (const auto *loop = stmtAs<WhileStmt>(&statement))
    return expressionAllowed(*loop->condition()) && loop->body() &&
           validMacroBody(*loop->body(), ownLoopDepth + 1);
  if (const auto *loop = stmtAs<DoWhileStmt>(&statement))
    return expressionAllowed(*loop->condition()) && loop->body() &&
           validMacroBody(*loop->body(), ownLoopDepth + 1);
  if (const auto *loop = stmtAs<RangeForStmt>(&statement))
    return (!loop->initializer() ||
            validMacroBody(*loop->initializer(), ownLoopDepth)) &&
           loop->lowered() && validMacroBody(*loop->lowered(), ownLoopDepth);
  if (stmtAs<LoopControlStmt>(&statement))
    return ownLoopDepth != 0;
  return stmtAs<EmptyStmt>(&statement);
}

auto SemanticVisitor::Impl::copyRequestSessionForSpeculativeModel(Impl &probe)
    -> void {
  assert(&probe != this);
  // A speculative model has its own expression order and executes none of
  // the caller's pending cleanup. Avoid copying those growing caches, but
  // keep ordinary matched session/model copies unchanged. No semantic work
  // runs while this guard temporarily removes the caller's expression state.
  // An expression probe reads effects through ranges it opens itself. The
  // caller's accumulated effect edges, storage uses and C-thread call uses
  // belong to the eventual program plan, which a probe never finalizes.
  // Its own effect ranges must start empty, retaining prior invalid owners.
  struct RestoreCallerExpressionState {
    RequestSessionContext &caller;
    ProgramExpressionCache expressionCache;
    std::vector<ProgramFullExpressionState> frames;
    decltype(caller.programEffects) effects;
    std::vector<CThreadCallUse> heldCThreadCallUses;

    explicit RestoreCallerExpressionState(RequestSessionContext &caller)
        : caller(caller) {
      static_assert(std::is_nothrow_swappable_v<ProgramExpressionCache>);
      static_assert(noexcept(frames.swap(caller.fullExpressionStates)));
      std::swap(expressionCache, caller.programExpressionCache);
      frames.swap(caller.fullExpressionStates);
      effects.swap(caller.programEffects);
      heldCThreadCallUses.swap(caller.cThreadCallUses);
    }
    RestoreCallerExpressionState(const RestoreCallerExpressionState &) = delete;
    RestoreCallerExpressionState &
    operator=(const RestoreCallerExpressionState &) = delete;
    ~RestoreCallerExpressionState() noexcept {
      std::swap(expressionCache, caller.programExpressionCache);
      frames.swap(caller.fullExpressionStates);
      effects.swap(caller.programEffects);
      heldCThreadCallUses.swap(caller.cThreadCallUses);
    }
  } restore(requestSession);
  // Copying context is value/container cloning, not semantic analysis. Its
  // active binding dependencies, flow and counters are retained in the probe.
  static_cast<RequestSessionContext &>(probe.requestSession) = requestSession;
  for (const auto &[owner, summary] : restore.effects)
    if (summary.invalidBody)
      probe.programEffects[owner].invalidBody = true;
} // Restore the caller before creating or executing any probe model.

auto SemanticVisitor::Impl::adoptCallableTypeDiscovery(const Impl &probe,
                                                       const SemanticType &type)
    -> void {
  if (type.kind == SemanticType::Lambda) {
    for (const auto &[key, identity] :
         probe.requestSession.sourceLambdaIdentities) {
      if (identity.id != type.lambdaId)
        continue;
      requestSession.sourceLambdaIdentities.try_emplace(key, identity);
      nextLambdaId = std::max(nextLambdaId, identity.id + 1);
      if (!semanticModel.findLambda(identity.id)) {
        if (const auto *discovered =
                probe.semanticModel.findLambda(identity.id)) {
          LambdaInfo shape = *discovered;
          shape.declaration = identity.declaration;
          // Body/initializer pointers and binding identities never become
          // executable AST facts merely because a type was discovered.
          semanticModel.recordLambdaTypeDiscovery(std::move(shape));
        }
      }
      break;
    }
  }
  for (const auto &argument : type.arguments)
    adoptCallableTypeDiscovery(probe, argument);
  for (const auto &argument : type.lambdaClassTypeArguments())
    adoptCallableTypeDiscovery(probe, argument);
  for (const auto &argument : type.lambdaFunctionTypeArguments())
    adoptCallableTypeDiscovery(probe, argument);
}

auto SemanticVisitor::Impl::makeMacroProbe(const Call &call)
    -> std::unique_ptr<Impl> {
  // Resolve and type-check the complete written call in an isolated semantic
  // snapshot. In particular, a disabled helper still checks its arguments,
  // but their speculative moves, loans and writes never affect caller flow.
  auto result = std::make_unique<Impl>(
      target, sourceGraph, toolingOccurrences, nullptr, sources,
      rawPointerAudit, requireFunctionDefinitions, trustedBodies,
      sourceDebugProfile, compileLimits);
  Impl &probe = *result;
  copyRequestSessionForSpeculativeModel(probe);
  // Constraint queries may select another typed macro before this probe has
  // entered any expansion body. Preserve their independent recursion budget.
  probe.expressionRequirementDepth = expressionRequirementDepth;
  probe.activeRequirementQueries = activeRequirementQueries;
  probe.semanticModel.beginSpeculativeDelta(semanticModel);
  probe.semanticModel.setFunctionDemandSink(nullptr);
  probe.semanticModel.setCallJournal(nullptr);
  probe.diagnostics.clear();
  // Session copies may share recursive query journals. Preserve their active
  // cycle/budget state, but never publish speculative results or writes back
  // into a caller's journal (including the query currently collecting facts).
  if (requestSession.openReanalyses)
    probe.requestSession.openReanalyses =
        std::make_shared<std::vector<InstanceAnalysisKey>>(
            *requestSession.openReanalyses);
  if (requestSession.programConcreteEffects)
    probe.requestSession.programConcreteEffects =
        std::make_shared<ProgramConcreteEffectState>(
            *requestSession.programConcreteEffects);
  if (const auto &queries = requestSession.completeReturnQueries)
    probe.requestSession.completeReturnQueries = queries->fork();
  if (const auto &queries = requestSession.rawResultQueries) {
    auto fork = std::make_shared<RawResultQueryState>();
    fork->depth = queries->depth;
    fork->nextIdentity = queries->nextIdentity;
    fork->hasRawGlobals = queries->hasRawGlobals;
    fork->charged = queries->charged;
    fork->deepest = queries->deepest;
    fork->runningSince = queries->runningSince;
    fork->reaching = queries->reaching;
    std::unordered_map<const RawResultQuery *, std::shared_ptr<RawResultQuery>>
        copies;
    const auto copy = [&](const std::shared_ptr<RawResultQuery> &entry) {
      auto [found, inserted] = copies.try_emplace(entry.get());
      if (inserted)
        found->second = std::make_shared<RawResultQuery>(*entry);
      return found->second;
    };
    for (const auto &entry : queries->entries)
      fork->entries.push_back(copy(entry));
    for (const auto &entry : queries->cachedRoots)
      fork->cachedRoots.push_back(copy(entry));
    for (const auto &entry : queries->familyEntries)
      fork->familyEntries.push_back(copy(entry));
    // Completed independent results are immutable; share them.
    fork->independentEntries = queries->independentEntries;
    fork->reusedAt = queries->reusedAt;
    if (requestSession.collectingRawResult)
      probe.requestSession.collectingRawResult =
          copy(requestSession.collectingRawResult);
    probe.requestSession.rawResultQueries = std::move(fork);
  } else if (requestSession.collectingRawResult) {
    probe.requestSession.collectingRawResult =
        std::make_shared<RawResultQuery>(*requestSession.collectingRawResult);
  }
  probe.requestSession.trackAssertionDiagnostics = false;
  probe.requestSession.trackedAssertionFailed = false;
  probe.requestSession.assertionTrackingStart = 0;
  probe.requestSession.assertionDiagnostics.clear();
  probe.macroProbe = true;
  probe.macroProbeCall = &call;
  for (const auto &argument : call.arguments())
    probe.macroProbeArguments.insert(argument.get());
  probe.macroLookupBase = this;
  probe.nextExpansion = nextExpansion;
  probe.macroExpansionDepth = macroExpansionDepth;
  probe.macroExpandedBodies = macroExpandedBodies;
  probe.macroOutermostInvocation = macroOutermostInvocation;
  probe.macroLimitReported = macroLimitReported;
  probe.macroActiveBodies = macroActiveBodies;
  probe.proceduralWork = proceduralWork;
  probe.proceduralSyntaxBudget = proceduralSyntaxBudget;
  probe.proceduralActive = proceduralActive;
  probe.instanceAnalysisActive = instanceAnalysisActive;
  probe.instanceBaseModel = instanceBaseModel;
  probe.instanceTypeSubstitution = instanceTypeSubstitution;
  probe.instanceValueSubstitution = instanceValueSubstitution;
  probe.designatedMoves = designatedMoves;
  return result;
}

auto SemanticVisitor::Impl::analyzeMacroCall(const Call &writtenCall,
                                             const ExpressionStmt *statement)
    -> bool {
  // Each nested expansion recurses through ordinary analysis on the native
  // stack; its depth is CompileLimits::macroDepth, not the host stack's.
  if (nativeStackNearlyExhausted())
    return onFreshNativeStack(
        [&] { return analyzeMacroCall(writtenCall, statement); });
  const Call *call = &writtenCall;
  if (macroProbe && macroProbeCall == call)
    return false;
  struct RestoreDefinitionChain {
    decltype(macroActiveBodies) &active;
    std::optional<decltype(macroActiveBodies)> saved;
    ~RestoreDefinitionChain() {
      if (saved)
        active = std::move(*saved);
    }
  } definitionChain{macroActiveBodies, std::nullopt};
  std::optional<MacroLookupScope> lookupScope;
  if (const auto *context = macroContext(expressionToken(*call))) {
    lookupScope.emplace(*this, *context);
    // Written argument nesting is finite syntax, not a cycle in a helper's
    // definition. Keep the global expansion budget, but start a fresh
    // definition-cycle chain when forcing an invocation-owned expression.
    if (!context->definition)
      definitionChain.saved = std::exchange(macroActiveBodies, {});
  }
  const auto symbol = resolveExpressionSymbol(call->callee());
  if (!symbol || symbol->type != SemanticType::Function ||
      std::none_of(symbol->overloads.begin(), symbol->overloads.end(),
                   [](const CallableCandidate &candidate) {
                     return candidate.record().macroExpansion;
                   }))
    return false;
  const auto reject = [&](std::string message) {
    diagnostics.push_back(
        makeDiagnostic(DiagnosticId::MacroExpansion, call->paren(), {message}));
  };
  if (!call->macroBang()) {
    currentType = SemanticType::Unknown;
    reject("Macro invocations require '!' before the argument list.");
    auto &diagnostic = diagnostics.back();
    diagnostic.primary = tokenSpan(callableToken(call->callee()));
    if (call->leftParen()) {
      auto insertion = tokenSpan(*call->leftParen());
      insertion.end = insertion.start;
      diagnostic.fixes.push_back(
          {.span = std::move(insertion),
           .replacement = "!",
           .message = "Mark this macro invocation with '!'.",
           .preferred = true,
           .applicability = RepairApplicability::MachineApplicable});
    }
    if (symbol->overloads.front().declaration)
      diagnostic.related.push_back(
          {tokenSpan(symbol->overloads.front().declaration->name()),
           "The macro is declared here."});
    return true;
  }
  if (currentFunctionDeclaration && currentFunctionDeclaration->isMacro())
    return false;
  if (std::any_of(symbol->overloads.begin(), symbol->overloads.end(),
                  [](const CallableCandidate &candidate) {
                    return candidate.declaration &&
                           candidate.declaration->isProceduralMacro();
                  }))
    return analyzeCapturedCall(*call);
  // An outermost written invocation starts its own expansion budget; every
  // expansion it causes, including forced written arguments, shares it.
  // Separate invocations never accumulate toward one limit.
  if (macroExpansionDepth == 0) {
    macroExpandedBodies = 0;
    macroOutermostInvocation = tokenSpan(callableToken(call->callee()));
    macroLimitReported = false;
    proceduralSyntaxBudget = std::make_shared<SyntaxBudget>();
    proceduralWork = requestSession.constexprWork
                         ? requestSession.constexprWork
                         : std::make_shared<ConstexprWorkBudget>();
  }
  const bool tooDeep = macroExpansionDepth >= compileLimits.macroDepth;
  if (tooDeep || macroExpandedBodies >= compileLimits.macroExpansions) {
    // Nothing is expanded; the enclosing expression must not cascade, and
    // the rest of an exhausted invocation's fan-out stays quiet.
    currentType = SemanticType::Unknown;
    if (std::exchange(macroLimitReported, true))
      return true;
    auto CompileLimits::*const limit =
        tooDeep ? &CompileLimits::macroDepth : &CompileLimits::macroExpansions;
    const std::string name = callableToken(call->callee()).lexeme;
    reject(tooDeep ? "Macro invocation '" + name +
                         "' exceeds the macro nesting limit of " +
                         std::to_string(compileLimits.macroDepth) +
                         " nested expansions."
                   : "Macro invocation '" + name + "' exceeds the limit of " +
                         std::to_string(compileLimits.macroExpansions) +
                         " macro bodies expanded by one outermost "
                         "invocation.");
    Diagnostic &diagnostic = diagnostics.back();
    if (macroOutermostInvocation && macroExpansionDepth != 0)
      diagnostic.related.push_back(
          {*macroOutermostInvocation,
           "The outermost macro invocation of this expansion is here."});
    diagnostic.hints.push_back(
        compileLimitHint(compileLimitInfo(limit), compileLimits.*limit));
    return true;
  }
  // A probe can discover deferred constexpr bodies through its constraints.
  // Resolve those needs in the owning request and rebuild the speculative
  // snapshot before using its diagnostics or selection. The probe itself
  // cannot complete bodies in the shared context.
  auto probeOwner = withBodyDemands([&] {
    auto probe = makeMacroProbe(*call);
    probe->analyze(*call);
    return probe;
  });
  Impl &probe = *probeOwner;
  if (hasErrorDiagnostics(probe.diagnostics)) {
    // A failed probe has no result type. Do not reuse the preceding caller
    // expression's type and invent an ignored-return diagnostic for a macro.
    currentType = SemanticType::Unknown;
    for (auto &diagnostic : probe.diagnostics) {
      macroRelated(diagnostic, tokenSpan(callableToken(call->callee())),
                   "While checking this macro invocation.");
      if (symbol->overloads.size() == 1 &&
          symbol->overloads.front().declaration)
        macroRelated(diagnostic,
                     tokenSpan(symbol->overloads.front().declaration->name()),
                     "The macro is declared here.");
    }
    diagnostics.insert(diagnostics.end(), probe.diagnostics.begin(),
                       probe.diagnostics.end());
    return true;
  }
  const auto *selection = probe.semanticModel.findCall(*call);
  const FunctionInfo *function =
      selection ? semanticModel.findFunction(selection->function) : nullptr;
  if (!function || !function->declaration || !function->macroExpansion)
    return false;
  // A selected source contract is meaningful even when its open generic
  // expansion is deferred. It is not an eager executable call boundary.
  semanticModel.recordMacroDeclaration(*call, *function->declaration);
  // A successful probe publishes only lexical callable identity and type
  // shape. Captures, loans, body facts and executable journals are established
  // afresh if/when an expanded occurrence evaluates the caller expression.
  for (const auto &type : selection->typeArguments)
    adoptCallableTypeDiscovery(probe, type);
  for (const auto &type : selection->parameterTypes)
    adoptCallableTypeDiscovery(probe, type);
  if (std::any_of(selection->parameterTypes.begin(),
                  selection->parameterTypes.end(),
                  [&](const SemanticType &type) {
                    return containsOpenTypeParameter(type);
                  })) {
    // Like a dependent compile-time branch, this statement has no primary
    // executable flow. Concrete semantic reanalysis must expand and check it;
    // do not accidentally apply ordinary eager-call moves to a generic body.
    recordSelectedCallOccurrence(*call, *selection);
    currentType = callExpressionType(selection->returnType);
    semanticModel.record(*call, expressionInfo(currentType));
    bodyFlow.deferredGenericFlow = true;
    requestSession.deferredFlowOwners.insert(currentProgramEffectOwner);
    return true;
  }
  for (std::size_t index = 0; index < call->arguments().size() &&
                              index < selection->parameterTypes.size();
       ++index) {
    const Expr &argument = *call->arguments()[index];
    if (exprAs<PackExpansion>(&argument))
      continue;
    const auto *actual = probe.semanticModel.findType(argument);
    const auto &expected = selection->parameterTypes[index];
    const auto &value = actual && actual->kind == SemanticType::Reference &&
                                actual->arguments.size() == 1
                            ? actual->arguments.front()
                        : actual ? *actual
                                 : SemanticType::Unknown;
    if (value != SemanticType::Unknown && value != expected) {
      reject("Macro arguments require exact expression types; write the "
             "conversion explicitly at the call site.");
      return true;
    }
  }
  const FunctionDecl &definition = *function->bodyDeclaration();
  // A caller-written lambda has its own execution body. The same macro in
  // that body is not a recursive expansion of the enclosing macro template.
  const auto activeBody = std::pair{&definition, lambdaDepth};
  if (std::find(macroActiveBodies.begin(), macroActiveBodies.end(),
                activeBody) != macroActiveBodies.end()) {
    reject("Macro expansion reaches its recursion resource limit; statement "
           "templates cannot expand a recursive helper cycle.");
    return true;
  }
  if (!definition.body() || !validMacroBody(*definition.body())) {
    reject("The selected typed macro has no eligible statement body.");
    return true;
  }
  const SemanticType resultType = selection->returnType;
  if (!containsOpenTypeParameter(resultType)) {
    const auto traits = typeTraits(resultType);
    if (resultType.kind == SemanticType::Reference ||
        traits.containsBorrowedState) {
      reject("A macro result cannot export a reference or tracked borrowed "
             "state from its local result region.");
      return true;
    }
    if (resultType != SemanticType::Void && !traits.movable &&
        !traits.copyable) {
      reject("A macro result must be movable or copyable to leave its local "
             "result region; return an owning indirection for an immovable "
             "payload.");
      return true;
    }
  }
  if (!statement && resultType == SemanticType::Void) {
    reject("A void macro must be invoked as a complete expression statement.");
    return true;
  }
  if (statement && statement->discardAttribute() &&
      resultType == SemanticType::Void) {
    report(*statement->discardAttribute(),
           "'[[discard]]' cannot be applied to a void typed macro.");
    return true;
  }
  const auto &parameters = definition.parameters();
  std::unordered_map<std::string, const Expr *> arguments;
  std::unordered_set<std::string> defaultArguments;
  std::unordered_map<std::string, std::vector<const Expr *>> packs;
  MacroLookupContext caller{.namespaceScope = currentNamespace,
                            .sourceUnit = currentSourceUnit,
                            .ownerClass = currentClass,
                            .staticMember = currentStaticMemberFunction,
                            .declarationOrder = currentDeclarationOrder};
  if (const auto *parent = macroContext(expressionToken(*call)))
    caller = *parent;
  if (caller.lexicalLambdaDepth != lambdaDepth) {
    caller.localScopeBegin = 0;
    caller.localScopeEnd.reset();
  }
  caller.lexicalLambdaDepth = lambdaDepth;
  caller.localScopeEnd =
      std::min(caller.localScopeEnd.value_or(scopes.size()), scopes.size());
  Token invocation = expressionToken(*call);
  if (caller.definition && caller.invocation)
    invocation = *caller.invocation;
  CallerLocationOrigin origin;
  if (caller.caller)
    origin = *caller.caller;
  else {
    const Token location = expressionToken(*call);
    const SourceSpan span = tokenSpan(location);
    origin = {.sourceUnit = sourceUnitFor(location),
              .start = span.start,
              .end = span.end,
              .line = span.line};
  }
  const auto &site = expressionToken(*call);
  const std::uint32_t bodyExpansion = ++nextExpansion;
  macroLookup.emplace(
      bodyExpansion,
      MacroLookupContext{
          .namespaceScope = function->namespaceScope,
          .sourceUnit = function->sourceUnit,
          .definition = true,
          .definitionOffset = definition.name().position,
          .localScopeBegin = scopes.size(),
          .lexicalLambdaDepth = lambdaDepth,
          .declarationOrder = declarationOrders.contains(&definition)
                                  ? declarationOrders.at(&definition)
                                  : currentDeclarationOrder,
          .caller = origin,
          .invocation = invocation,
          .origin = ExpansionSite{
              {LambdaSite::MacroBody, sourceUnitFor(site), site.position},
              site.expansion}});
  auto &bodyContext = macroLookup.at(bodyExpansion);
  std::size_t typeIndex = 0;
  std::size_t valueIndex = 0;
  for (const auto &parameter : function->genericParameters) {
    if (parameter.value && valueIndex < selection->valueArguments.size())
      bodyContext.values.emplace(parameter.name.lexeme,
                                 selection->valueArguments[valueIndex++]);
    else if (parameter.pack) {
      std::vector<SemanticType> elements(
          selection->typeArguments.begin() +
              static_cast<std::ptrdiff_t>(typeIndex),
          selection->typeArguments.end());
      bodyContext.types.emplace(
          parameter.name.lexeme,
          SemanticType::concreteTypePack(parameter.id, std::move(elements)));
      typeIndex = selection->typeArguments.size();
    } else if (!parameter.value && typeIndex < selection->typeArguments.size())
      bodyContext.types.emplace(parameter.name.lexeme,
                                selection->typeArguments[typeIndex++]);
  }
  std::unordered_map<const Expr *, SemanticType> literalArgumentTypes;
  for (std::size_t index = 0; index < call->arguments().size() &&
                              index < selection->parameterTypes.size();
       ++index) {
    const auto &argument = call->arguments()[index];
    if ((isContextualIntegerLiteral(argument.get()) ||
         isContextualIntegerArithmetic(argument.get())) &&
        isInteger(selection->parameterTypes[index]))
      literalArgumentTypes.emplace(argument.get(),
                                   selection->parameterTypes[index]);
  }
  for (std::size_t index = call->arguments().size();
       index < parameters.size() && index < selection->parameterTypes.size();
       ++index) {
    if (parameters[index].defaultArgument &&
        (isContextualIntegerLiteral(
             parameters[index].defaultArgument->expression.get()) ||
         isContextualIntegerArithmetic(
             parameters[index].defaultArgument->expression.get())) &&
        isInteger(selection->parameterTypes[index]))
      literalArgumentTypes.emplace(
          parameters[index].defaultArgument->expression.get(),
          selection->parameterTypes[index]);
  }
  const auto cloneArgument = [&](const Expr &expression,
                                 const MacroLookupContext *fallback = nullptr) {
    // An argument of a nested expansion may itself contain substituted
    // caller expressions. Preserve each token's lookup domain independently.
    std::unordered_map<std::uint32_t, std::uint32_t> identities;
    AstCloneOptions options;
    options.token = [&](const Token &token) {
      Token copy = token;
      auto [entry, inserted] = identities.try_emplace(token.expansion, 0);
      if (inserted) {
        entry->second = ++nextExpansion;
        const auto *context = macroContext(token);
        MacroLookupContext domain = context    ? *context
                                    : fallback ? *fallback
                                               : caller;
        domain.callableSourceExpansion =
            context && context->callableSourceExpansion
                ? *context->callableSourceExpansion
                : token.expansion;
        // Syntax carried through an enclosing expansion may now be inside
        // its argument's lambda body. Capture this invocation's fresh stack,
        // not the numeric bounds of the discarded enclosing callable stack.
        if (domain.lexicalLambdaDepth != lambdaDepth) {
          domain.localScopeBegin = 0;
          domain.localScopeEnd.reset();
        }
        domain.lexicalLambdaDepth = lambdaDepth;
        domain.localScopeEnd = std::min(
            domain.localScopeEnd.value_or(scopes.size()), scopes.size());
        macroLookup.emplace(entry->second, std::move(domain));
      }
      copy.expansion = entry->second;
      return copy;
    };
    options.expression = [&](const Expr &source) -> ExprPtr {
      const auto selected = literalArgumentTypes.find(&source);
      const auto *type =
          selected != literalArgumentTypes.end()
              ? &selected->second
              : semanticModel.findMacroIntegerLiteralType(source);
      if (!type)
        return nullptr;
      // Clone the literal root once, retaining all token provenance. This
      // callback also carries already-bound literals inside nested arguments.
      auto literalOptions = options;
      literalOptions.expression = {};
      auto value = cloneExpr(source, 0, literalOptions);
      semanticModel.recordMacroIntegerLiteralType(*value, *type);
      return value;
    };
    return cloneExpr(expression, 0, options);
  };
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    const Parameter &parameter = parameters[index];
    if (parameter.pack) {
      auto &values = packs[parameter.name.lexeme];
      for (std::size_t actual = index; actual < call->arguments().size();
           ++actual)
        values.push_back(call->arguments()[actual].get());
    } else if (index < call->arguments().size()) {
      arguments.emplace(parameter.name.lexeme, call->arguments()[index].get());
    } else if (parameter.defaultArgument) {
      arguments.emplace(parameter.name.lexeme,
                        parameter.defaultArgument->expression.get());
      defaultArguments.insert(parameter.name.lexeme);
    } else {
      reject("A macro invocation requires explicit fixed arguments before a "
             "forwarded pack.");
      return true;
    }
  }
  MacroParameterUses parameterUses;
  parameterUses.activeBranch = [&](const ConditionalStmt &branch) {
    return branch.activeBranch(target);
  };
  parameterUses.statement(definition.body().get());
  AstCloneOptions options;
  options.expression = [&](const Expr &expression) -> ExprPtr {
    if (!parameterUses.unbound.contains(&expression))
      return nullptr;
    if (const auto *assignment = exprAs<Assign>(&expression)) {
      const auto argument = arguments.find(assignment->name().lexeme);
      if (argument == arguments.end())
        return nullptr;
      Token operation = assignment->oper();
      operation.expansion = bodyExpansion;
      const bool defaulted =
          defaultArguments.contains(assignment->name().lexeme);
      ExprPtr target =
          cloneArgument(*argument->second,
                        defaulted ? &macroLookup.at(bodyExpansion) : nullptr);
      if (defaulted)
        semanticModel.recordMacroDefault(*target, invocation);
      return std::make_unique<PlaceSet>(
          std::move(target), std::move(operation),
          cloneExpr(*assignment->value(), bodyExpansion, options));
    }
    const auto *variable = exprAs<Variable>(&expression);
    if (!variable)
      return nullptr;
    const auto argument = arguments.find(variable->name().lexeme);
    if (argument == arguments.end())
      return nullptr;
    const bool defaulted = defaultArguments.contains(variable->name().lexeme);
    ExprPtr value =
        cloneArgument(*argument->second,
                      defaulted ? &macroLookup.at(bodyExpansion) : nullptr);
    if (defaulted)
      semanticModel.recordMacroDefault(*value, invocation);
    return value;
  };
  options.pack = [&](const PackExpansion &pack) -> std::optional<ExprList> {
    if (!parameterUses.unbound.contains(&pack))
      return std::nullopt;
    const auto found = packs.find(pack.name().lexeme);
    if (found == packs.end())
      return std::nullopt;
    ExprList values;
    for (const Expr *value : found->second)
      values.push_back(cloneArgument(*value));
    return values;
  };
  AstCloneResult expansion =
      cloneStmt(*definition.body(), bodyExpansion, options);
  if (!expansion.statement) {
    reject("The macro body could not be expanded.");
    return true;
  }
  ResolvedCallInfo selected = *selection;
  selected.defaultArguments.clear(); // Probe-owned syntax is not executable.
  recordSelectedCallOccurrence(*call, std::move(selected));
  semanticModel.record(*call, expressionInfo(resultType));
  // Keep written references available to editor queries even when no expanded
  // path evaluates them. Executable expression/loan facts stay in the probe.
  const SourceSpan callSpan = tokenSpan(expressionToken(*call));
  for (const auto &writtenOccurrence :
       probe.semanticModel.database().occurrences(currentSourceUnit)) {
    const auto *occurrence = &writtenOccurrence;
    if (occurrence->span.source == callSpan.source &&
        occurrence->span.start >= callSpan.start &&
        occurrence->span.end <= tokenSpan(call->paren()).end &&
        (!occurrence->symbol ||
         semanticModel.database().findSymbol(occurrence->symbol)))
      semanticModel.recordOccurrence(*occurrence);
  }
  // Everything the probe established has been copied out. Release it before
  // expanding the body: each nested expansion would otherwise keep one
  // complete speculative analyzer alive per level, quadratic in depth.
  selection = nullptr;
  probeOwner.reset();
  ++macroExpansionDepth;
  ++macroExpandedBodies;
  macroActiveBodies.push_back(activeBody);
  const std::size_t diagnosticStart = diagnostics.size();
  const ScopeStack incoming = scopes;
  macroResultRegions.push_back({.function = currentFunctionDeclaration,
                                .lambdaDepth = lambdaDepth,
                                .expansion = bodyExpansion,
                                .type = resultType});
  {
    // This is an executable lexical body even inside a namespace or field
    // initializer. Declaration classification shares the ordinary local
    // rules; the real enclosing callable/effect owner stays unchanged.
    struct ExecutableBodyScope {
      std::size_t &depth;
      explicit ExecutableBodyScope(std::size_t &depth) : depth(depth) {
        ++depth;
      }
      ~ExecutableBodyScope() { --depth; }
    } executableBody(functionDepth);
    MacroLookupScope definitionScope(*this, macroLookup.at(bodyExpansion));
    analyze(expansion.statement);
  }
  auto resultRegion = std::move(macroResultRegions.back());
  macroResultRegions.pop_back();
  std::vector<const ReturnStmt *> reachableReturns;
  const FlowSummary resultFlow =
      summarizeFlow(expansion.statement.get(), &reachableReturns);
  if (resultType != SemanticType::Void && resultFlow.canFallThrough)
    reject(
        "A value macro must return a value on every normally completing path.");
  std::vector<ScopeStack> exits;
  for (auto &[returned, state] : resultRegion.exits)
    if (std::find(reachableReturns.begin(), reachableReturns.end(), returned) !=
        reachableReturns.end())
      exits.push_back(std::move(state));
  if (resultFlow.canFallThrough)
    exits.push_back(scopes);
  if (!exits.empty())
    applyMoveStates(mergedValueStates(incoming, exits));
  macroActiveBodies.pop_back();
  --macroExpansionDepth;
  for (std::size_t index = diagnosticStart; index < diagnostics.size();
       ++index) {
    auto &diagnostic = diagnostics[index];
    if (definition.extent() &&
        diagnostic.primary.source == definition.extent()->source &&
        diagnostic.primary.start >= definition.extent()->start &&
        diagnostic.primary.end <= definition.extent()->end) {
      macroRelated(diagnostic, diagnostic.primary,
                   "In the body of macro '" + definition.name().lexeme + "'.");
      diagnostic.primary = tokenSpan(callableToken(call->callee()));
    }
    const std::string name =
        qualifiedName(function->namespaceScope, definition.name().lexeme);
    macroRelated(diagnostic, tokenSpan(callableToken(call->callee())),
                 "While expanding macro '" + name + "' here.");
    macroRelated(diagnostic, tokenSpan(definition.name()),
                 "Macro '" + name + "' is declared here.");
  }
  if (statement && resultType == SemanticType::Void &&
      resultRegion.exits.empty())
    semanticModel.recordMacroExpansion(*statement, expansion.statement,
                                       definition);
  semanticModel.recordMacroExpansion(*call, std::move(expansion.statement),
                                     definition);
  currentType = resultType;
  return true;
}

auto SemanticVisitor::Impl::analyzeMacroReturn(const ReturnStmt &statement)
    -> bool {
  if (macroResultRegions.empty() ||
      macroResultRegions.back().function != currentFunctionDeclaration ||
      macroResultRegions.back().lambdaDepth != lambdaDepth)
    return false;
  const SemanticType result = macroResultRegions.back().type;
  if (result == SemanticType::Void) {
    if (statement.value() && analyze(statement.value()) != SemanticType::Void)
      report(statement.keyword(), "A void macro cannot return a value.");
  } else if (!statement.value()) {
    report(statement.keyword(), "A value macro return requires a value.");
  } else {
    const SemanticType value = analyzeInitializer(statement.value(), result);
    const auto *info = semanticModel.findExpression(*statement.value());
    if (result.kind == SemanticType::Reference ||
        (info && info->traits.containsBorrowedState)) {
      report(statement.keyword(),
             "A macro result cannot export a reference or tracked borrowed "
             "state from its local result region.",
             "GTI-S2124");
    } else if (!recordsDeclarationConversion(*statement.value()) &&
               !isOwnershipAssignable(result, value, statement.value())) {
      const auto *variable = movedVariable(statement.value());
      // A substituted argument is an expression, not an eager by-value
      // parameter. Only the macro's own named locals get implicit return
      // movement; consuming a caller owner requires a written move.
      const auto moved =
          variable && variable->name().expansion ==
                          macroResultRegions.back().expansion
              ? analyzeImplicitReturnMove(statement.value(), result, value)
              : ImplicitReturnMoveStatus::NotEligible;
      if (moved == ImplicitReturnMoveStatus::NotEligible)
        report(statement.keyword(),
               "Cannot initialize macro result of type '" +
                   typeSpelling(result) + "' from '" + typeSpelling(value) +
                   "'.",
               "GTI-S2003");
    }
  }
  macroResultRegions.back().exits.emplace_back(&statement, scopes);
  return true;
}

} // namespace lang
