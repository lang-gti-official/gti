#include "gti/runtime_text_literals.h"

#include "gti/frontend.h"
#include "gti/lexer.h"

#include <algorithm>
#include <charconv>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace lang {

std::optional<std::uint64_t> checkedBodyInputValue(SemanticType::Kind type,
                                                   std::string_view spelling) {
  if (type == SemanticType::Bool) {
    if (spelling == "true" || spelling == "false")
      return spelling == "true";
    return std::nullopt;
  }
  // Canonical unsuffixed decimal tokens only. A value that would change
  // default literal type, require context or overflow needs normal analysis.
  if (spelling.empty() || spelling.size() > 20 ||
      (spelling.size() > 1 && spelling.front() == '0'))
    return std::nullopt;
  std::uint64_t value;
  const auto *end = spelling.data() + spelling.size();
  const auto parsed = std::from_chars(spelling.data(), end, value);
  const auto domain = constantIntegerDomain(type);
  if (parsed.ec != std::errc{} || parsed.ptr != end || !domain ||
      !checkedIntegerFits({false, value}, *domain))
    return std::nullopt;
  return type == defaultIntegerLiteralType(value) ? std::optional(value)
                                                  : std::nullopt;
}

bool isPlainRuntimeText(std::string_view bytes) {
  return std::all_of(bytes.begin(), bytes.end(), [](unsigned char c) {
    return c >= 0x20 && c <= 0x7e && c != '"' && c != '\\';
  });
}

std::optional<std::string> scalarBodyEffects(const MirFunctionInstance &fn) {
  const auto &summary = fn.effectSummary;
  const auto &traits = summary.traits;
  if (fn.definitionKind != MirDefinitionKind::Source ||
      fn.mayRaiseDefinedFailure || fn.requiresUnsafe || fn.tracksCaller ||
      fn.neverReturns || fn.owner || fn.overloadedOperator ||
      fn.entryKind != ProgramEntryKind::None ||
      fn.returnBorrowOrigin != BorrowOriginKind::None ||
      fn.completeReturnBorrow || !fn.returnBorrowFields.empty() ||
      summary.receiverEscapes ||
      std::ranges::find(summary.argumentsEscape, true) !=
          summary.argumentsEscape.end())
    return std::nullopt;
  // Only the following local effects may vary. If a new effect is added to
  // MIR, a non-default value must first be understood here.
  MirEffectTraits local;
  local.readsPlace = traits.readsPlace;
  local.writesPlace = traits.writesPlace;
  local.mayTrap = traits.mayTrap;
  local.copiesValue = traits.copiesValue;
  local.movesValue = traits.movesValue;
  local.initializesValue = traits.initializesValue;
  local.dropsValue = traits.dropsValue;
  local.speculatable = traits.speculatable;
  local.removableWhenUnused = traits.removableWhenUnused;
  local.reorderable = traits.reorderable;
  if (local != traits)
    return std::nullopt;
  std::string effects;
  for (bool flag : {local.readsPlace, local.writesPlace, local.copiesValue,
                    local.movesValue, local.initializesValue, local.mayTrap,
                    local.dropsValue, local.speculatable,
                    local.removableWhenUnused, local.reorderable})
    effects += flag ? '1' : '0';
  return effects;
}

std::optional<std::size_t> closedBodyLength(const ScalarBodyContract &contract,
                                            std::string_view source) {
  if (!source.starts_with('{'))
    return std::nullopt;
  // Bound speculative analysis. The real lexer establishes token boundaries,
  // including braces inside comments. Reject every name outside the formals
  // even in an unreachable branch, before starting an isolated frontend.
  Lexer lexer;
  lexer.setErrorLimit(1);
  const auto tokens = lexer.scan(std::string(source.substr(0, 16384)));
  unsigned depth = 0;
  for (const auto &token : tokens) {
    using enum TokenKind;
    switch (token.kind) {
    case LEFT_BRACE:
      ++depth;
      break;
    case RIGHT_BRACE:
      if (!depth)
        return std::nullopt;
      if (--depth == 0)
        return token.position + 1;
      break;
    case IDENTIFIER:
      if (std::ranges::find(contract.parameters, token.lexeme,
                            &ScalarBodyContract::Parameter::name) ==
          contract.parameters.end())
        return std::nullopt;
      break;
    case IF:
    case ELSE:
    case RETURN:
    case TRUE:
    case FALSE:
    case INT_LITERAL:
    case LEFT_PAREN:
    case RIGHT_PAREN:
    case SEMICOLON:
    case QUESTION:
    case COLON:
    case LESS:
    case LESS_EQUAL:
    case GREATER:
    case GREATER_EQUAL:
    case EQUAL:
    case EQUAL_EQUAL:
    case BANG_EQUAL:
    case BANG:
    case AND:
    case OR:
    case AMPERSAND:
    case PIPE:
    case CARET:
    case TILDE:
    case PLUS:
    case MINUS:
    case STAR:
    case PERCENT:
    case SLASH:
    case SHIFT_LEFT:
    case SHIFT_RIGHT:
      break;
    default:
      return std::nullopt;
    }
  }
  return std::nullopt;
}

namespace {

bool written(const Token &token) {
  return !token.generated && !token.expansion && !token.completion &&
         !token.source.text().empty();
}

bool ordinaryRuntimeFunction(const FunctionInfo *function) {
  return function && function->declaration &&
         function->linkage == LanguageLinkage::Gti &&
         !function->constexprFunction && !function->macroExpansion &&
         !function->proceduralOnly && !function->compilerPrivate &&
         function->intrinsic == IntrinsicKind::None &&
         !function->declaration->runtimeBinding() &&
         !function->declaration->isMacro() &&
         !function->declaration->isProceduralMacro();
}

// A plain string token always has type string_view. Deducing a bare
// by-value type parameter from it observes only that type, never the bytes.
// Require the exact selected substitution as well as the lowered argument.
// Packs and value arguments need a separate parameter-to-slot mapping.
bool runtimeTextParameter(const FunctionInfo &target,
                          const HirFunctionInstance &instance,
                          std::size_t index) {
  const auto &formal = target.parameterTypes[index];
  if (formal == SemanticType::StringView)
    return true;
  if (formal.kind != SemanticType::TypeParameter || target.parameterPack ||
      !instance.valueArguments.empty() ||
      target.genericParameters.size() != instance.typeArguments.size() ||
      index >= instance.parameterTypes.size() ||
      instance.parameterTypes[index] != SemanticType::StringView)
    return false;
  bool exact = false;
  for (std::size_t i = 0; i < target.genericParameters.size(); ++i) {
    const auto &parameter = target.genericParameters[i];
    if (parameter.value || parameter.pack)
      return false;
    if (formal == SemanticType::typeParameter(parameter.id))
      exact = instance.typeArguments[i] == SemanticType::StringView;
  }
  return exact;
}

// Start at original ordinary function statements. Following emitted HIR alone
// would also find expressions spliced by macros, expanded default arguments,
// and copies of a constant-evaluated body.
class CheckedRuntimeText {
public:
  explicit CheckedRuntimeText(const FrontendResult &result) : frontend(result) {
    for (const auto &site : result.failureMetadata.sites()) {
      auto &last = lastFailureEnd[site.logicalSource];
      last = std::max(last, site.end);
    }
    for (const auto &unit : result.sourceGraph.sourceUnits()) {
      for (const auto &file : unit.embeddedFiles) {
        embeddedSources.insert(file.path.string());
        // The compiler names the immutable embed storage by its source byte
        // offset.
        auto &last = lastPositionObserver[unit.path.string()];
        last = std::max(last, file.storageOffset);
      }
    }
    // Default argument expansion may attribute a source_column call in a
    // different declaration to the edited application line.
    for (const auto address : enumerateMirBodyAddresses(result.mir)) {
      const auto *body = findMirBody(result.mir, address);
      if (!body)
        continue;
      for (const auto &block : body->blocks)
        for (const auto &instruction : block.instructions)
          if (instruction.intrinsic == IntrinsicKind::SourceColumn &&
              instruction.sourceLocation)
            columnObservers.emplace(instruction.sourceLocation->file,
                                    instruction.sourceLocation->line);
    }
  }

  std::vector<RuntimeTextLiteral> collect(std::vector<BodyQueryInput> *inputs) {
    bodyInputs = inputs;
    for (const auto &function : frontend.hir.functionInstances()) {
      const auto *declaration =
          frontend.semantics.findFunction(function.declaration);
      if (!ordinaryRuntimeFunction(declaration) || function.bodyOmitted ||
          !declaration->genericParameters.empty() ||
          !function.typeArguments.empty() || !function.valueArguments.empty())
        continue;
      if (function.owner) {
        const auto &classes = frontend.hir.classInstances();
        if (!*function.owner || *function.owner > classes.size())
          continue;
        const auto &owner = classes[*function.owner - 1];
        if (!owner.typeArguments.empty() || !owner.valueArguments.empty())
          continue;
      }
      const auto *definition = declaration->bodyDeclaration();
      if (!definition || !definition->body() || !written(definition->name()))
        continue;
      const auto &path = definition->name().source.text();
      const auto *unit = frontend.sourceGraph.findUnit(
          frontend.sourceGraph.sourceUnitForPath(path));
      if (!unit || unit->role != SourceUnitRole::Application ||
          unit->compiledScalarInterface || unit->compiledTemplate ||
          embeddedSources.contains(path))
        continue;
      const auto *source = frontend.sources.find(path);
      const auto *descriptor = frontend.failureMetadata.findSource(unit->id);
      // External logical names include a hash of the full source contents.
      if (!source || !descriptor || descriptor->logicalName.starts_with("<"))
        continue;
      // Span-bearing macro input can be observed even in a function body
      // whose generic instances are absent from this executable. Consult the
      // original tokens once, including any inactive conditional regions.
      auto [ordinary, first] = directiveFree.try_emplace(path, false);
      if (first) {
        Lexer lexer;
        const auto tokens = lexer.scan(*source, path);
        if (lexer.hadError())
          lastPositionObserver[path] = source->size();
        // A directive can change the lookup environment of a whole body.
        // A hash inside a comment or a string has no such effect.
        ordinary->second = !lexer.hadError() &&
                           std::ranges::none_of(tokens, [](const Token &t) {
                             return isDirectiveToken(t.kind) ||
                                    t.kind == TokenKind::HASH_MACRO;
                           });
        for (std::size_t i = 0; i + 1 < tokens.size(); ++i)
          if (tokens[i].kind == TokenKind::HASH_MACRO ||
              (tokens[i].kind == TokenKind::BANG &&
               tokens[i + 1].kind == TokenKind::LEFT_PAREN)) {
            auto &last = lastPositionObserver[path];
            last = std::max(last, tokens[i].position);
          }
      }
      const Context owner{path, *source,
                          std::max(lastPositionObserver[path],
                                   lastFailureEnd[descriptor->logicalName])};
      if (bodyInputs && ordinary->second &&
          collectFunction(owner, function, *definition))
        continue;
      scanBody(owner, {MirBodyKind::Function, function.id}, function.body,
               definition->body()->statements());
    }
    std::vector<RuntimeTextLiteral> result;
    for (auto &[key, site] : sites)
      result.push_back(std::move(site));
    return result;
  }

private:
  struct Context {
    const std::string &path;
    const std::string &text;
    std::size_t lastPositionObserver;
  };
  struct Body {
    MirBodyAddress address;
    const HirBody &hir;
    std::unordered_map<const Expr *, const HirValue *> calls;
  };

  const FrontendResult &frontend;
  std::vector<BodyQueryInput> *bodyInputs = nullptr;
  std::unordered_set<std::string> embeddedSources;
  std::unordered_map<std::string, std::size_t> lastFailureEnd;
  std::unordered_map<std::string, std::size_t> lastPositionObserver;
  std::unordered_map<std::string, bool> directiveFree;
  std::set<std::pair<std::string, std::uint32_t>> columnObservers;
  std::map<std::pair<std::string, std::size_t>, RuntimeTextLiteral> sites;

  bool collectFunction(const Context &owner, const HirFunctionInstance &fn,
                       const FunctionDecl &definition) {
    const auto &extent = definition.body()->extent();
    const auto supported = [](const SemanticType &type) {
      return type == SemanticType::Int32 || type == SemanticType::Bool;
    };
    if (!extent || extent->source != owner.path ||
        extent->start >= extent->end || extent->end > owner.text.size() ||
        !supported(fn.returnType) ||
        fn.parameterTypes.size() != definition.parameters().size() ||
        fn.parameterTypes.size() > 32 || fn.owner || fn.constexprFunction ||
        fn.entryKind != ProgramEntryKind::None)
      return false;
    const auto *mir = frontend.mir.findFunctionInstance(fn.id);
    if (!mir)
      return false;
    auto effects = scalarBodyEffects(*mir);
    if (!effects)
      return false;
    ScalarBodyContract contract;
    contract.effects = std::move(*effects);
    for (std::size_t i = 0; i < fn.parameterTypes.size(); ++i) {
      const auto &param = definition.parameters()[i];
      if (!supported(fn.parameterTypes[i]) || !written(param.name) ||
          param.name.kind != TokenKind::IDENTIFIER || param.pack ||
          param.hasDefault())
        return false;
      contract.parameters.push_back({param.name.lexeme,
                                     fn.parameterTypes[i].kind,
                                     param.mutability == Mutability::Mutable});
    }
    auto spelling =
        owner.text.substr(extent->start, extent->end - extent->start);
    if (closedBodyLength(contract, spelling) != spelling.size())
      return false;
    bodyInputs->push_back(
        {owner.path,
         fn.id,
         extent->start,
         std::move(spelling),
         fn.returnType.kind,
         owner.lastPositionObserver <= extent->start && columnObservers.empty(),
         {{MirBodyKind::Function, fn.id}, 0},
         std::move(contract)});
    return true;
  }

  void scanBody(const Context &owner, MirBodyAddress address,
                const HirBody &hir, const StmtList &statements) {
    Body body{address, hir, {}};
    for (const auto &value : hir.values) {
      if (value.kind != HirValueKind::Call || !value.source)
        continue;
      // A contextual conversion may create several calls for the same syntax.
      // Only an unambiguous direct source call can authorize a slot.
      auto [it, first] = body.calls.emplace(value.source, &value);
      if (!first)
        it->second = nullptr;
    }
    for (const auto &statement : statements)
      visit(owner, body, statement.get());
  }

  void visit(const Context &owner, const Body &body, const Stmt *stmt) {
    if (const auto *block = stmtAs<BlockStmt>(stmt)) {
      for (const auto &child : block->statements())
        visit(owner, body, child.get());
    } else if (const auto *value = stmtAs<ReturnStmt>(stmt)) {
      visitCall(owner, body, value->value().get());
      if (bodyInputs && body.address.kind == MirBodyKind::Function) {
        const auto *fn = frontend.hir.findFunctionInstance(body.address.owner);
        if (fn && (fn->returnType == SemanticType::Bool ||
                   constantIntegerDomain(fn->returnType)))
          collectReturn(owner, body, value->value().get(), fn->returnType);
      }
    } else if (const auto *value = stmtAs<ExpressionStmt>(stmt)) {
      visitCall(owner, body, value->expression().get());
    } else if (const auto *var = stmtAs<VariableDecl>(stmt)) {
      if (!var->isConstexpr() && !var->isStatic() &&
          var->declarationAttributes().empty())
        visitCall(owner, body, var->initializer().get());
    } else if (const auto *branch = stmtAs<IfStmt>(stmt)) {
      if (!branch->isConstexpr()) {
        visit(owner, body, branch->initializer().get());
        visitCall(owner, body, branch->condition().get());
        visit(owner, body, branch->thenBranch().get());
        visit(owner, body, branch->elseBranch().get());
      }
    } else if (const auto *loop = stmtAs<WhileStmt>(stmt)) {
      visitCall(owner, body, loop->condition().get());
      visit(owner, body, loop->body().get());
    } else if (const auto *loop = stmtAs<ForStmt>(stmt)) {
      visit(owner, body, loop->initializer().get());
      visitCall(owner, body, loop->condition().get());
      visitCall(owner, body, loop->increment().get());
      visit(owner, body, loop->body().get());
    }
  }

  // A return operand contributes its checked type and ownership effects to
  // the enclosing body. An ordinary scalar result has no borrow, storage,
  // cleanup or failure dependency on its payload. Follow only value edges
  // that preserve that contract, never a condition or an overload argument.
  void collectReturn(const Context &owner, const Body &body, const Expr *expr,
                     const SemanticType &resultType) {
    if (!expr)
      return;
    const auto &ids = frontend.hir.valueIdsForSource(*expr);
    if (ids.size() != 1)
      return;
    const auto *value = body.hir.findValue(ids.front());
    if (!value || value->source != expr || value->info.type != resultType ||
        value->programConstantSubstitution || value->functionTarget)
      return;
    if (const auto *branch = exprAs<ConditionalExpr>(expr)) {
      if (value->kind == HirValueKind::Conditional) {
        collectReturn(owner, body, branch->thenExpression().get(), resultType);
        collectReturn(owner, body, branch->elseExpression().get(), resultType);
      }
      return;
    }
    if (const auto *group = exprAs<Grouping>(expr)) {
      if (value->kind == HirValueKind::Grouping)
        collectReturn(owner, body, group->expression().get(), resultType);
      return;
    }
    const auto *literal = exprAs<LiteralExpr>(expr);
    if (!literal || value->kind != HirValueKind::Literal || !value->literal ||
        *value->literal != literal->value())
      return;
    const auto &token = literal->token();
    if (!written(token) || token.source.text() != owner.path ||
        token.sourceLength || token.numericSuffix != NumericSuffix::None ||
        token.position > owner.text.size() ||
        !std::string_view(owner.text)
             .substr(token.position)
             .starts_with(token.lexeme) ||
        !checkedBodyInputValue(resultType.kind, token.lexeme))
      return;
    bodyInputs->push_back(
        {owner.path,
         body.address.owner,
         token.position,
         token.lexeme,
         resultType.kind,
         owner.lastPositionObserver <= token.position &&
             !columnObservers.contains({owner.path, token.line}),
         {body.address, value->id}});
  }

  void visitCall(const Context &owner, const Body &body, const Expr *expr) {
    const auto *call = exprAs<Call>(expr);
    if (!call || call->macroBang() || call->capturedArguments() ||
        !written(call->paren()) || !call->leftParen() ||
        call->paren().source.text() != owner.path)
      return;
    const auto entry = body.calls.find(call);
    const auto *value = entry == body.calls.end() ? nullptr : entry->second;
    if (!value || !value->functionTarget || !value->callPlan ||
        value->intrinsic != IntrinsicKind::None ||
        value->programConstantSubstitution)
      return;
    const auto *instance =
        frontend.hir.findFunctionInstance(*value->functionTarget);
    const auto *target =
        instance ? frontend.semantics.findFunction(instance->declaration)
                 : nullptr;
    if (!ordinaryRuntimeFunction(target))
      return;

    for (const auto &arg : value->callPlan->arguments) {
      if (arg.defaultArgument ||
          arg.parameterIndex >= call->arguments().size() ||
          arg.parameterIndex >= target->parameterTypes.size())
        continue;
      const auto *original = call->arguments()[arg.parameterIndex].get();
      const auto *input = body.hir.findValue(arg.value);
      if (!input || input->source != original)
        continue;
      if (const auto *literal = exprAs<LiteralExpr>(original)) {
        // A conversion or reference binding cannot certify a data-only edit.
        if (runtimeTextParameter(*target, *instance, arg.parameterIndex) &&
            arg.parameterType == SemanticType::StringView &&
            input->info.type == SemanticType::StringView &&
            input->kind == HirValueKind::Literal && input->literal &&
            *input->literal == literal->value())
          add(owner, body.address, input->id, *literal);
      } else if (const auto *lambda = exprAs<Lambda>(original)) {
        if (input->kind == HirValueKind::Lambda && input->lambdaTarget &&
            written(lambda->bracket()) &&
            lambda->bracket().source.text() == owner.path) {
          const auto *concrete = frontend.hir.findLambda(*input->lambdaTarget);
          if (concrete && concrete->source == lambda)
            scanBody(owner, {MirBodyKind::Lambda, concrete->id}, concrete->body,
                     lambda->body());
        }
      } else if (input->kind == HirValueKind::Call) {
        visitCall(owner, body, original);
      }
    }
  }

  void add(const Context &owner, MirBodyAddress body, HirValueId id,
           const LiteralExpr &literal) {
    // A source expression can have additional lowered values in a concrete
    // specialization or synthesized evaluation. Every occurrence must be
    // accounted for before changing the physical token.
    const auto &allUses = frontend.hir.valueIdsForSource(literal);
    if (allUses.size() != 1 || allUses.front() != id)
      return;
    const auto &token = literal.token();
    const auto *bytes = std::get_if<std::string>(&literal.value());
    if (!bytes || !written(token) || token.kind != TokenKind::STRING_LITERAL ||
        token.sourceLength || token.source.text() != owner.path ||
        !isPlainRuntimeText(*bytes))
      return;
    const std::string_view spelling(token.lexeme);
    if (spelling.size() != bytes->size() + 2 || spelling.front() != '"' ||
        spelling.back() != '"' || spelling.substr(1, bytes->size()) != *bytes ||
        token.position > owner.text.size() ||
        !std::string_view(owner.text)
             .substr(token.position)
             .starts_with(spelling))
      return;
    auto &site = sites[{owner.path, token.position}];
    site.source = owner.path;
    site.quoteOffset = token.position;
    site.bytes = *bytes;
    site.allowsResize = owner.lastPositionObserver <= token.position &&
                        !columnObservers.contains({owner.path, token.line});
    site.uses.push_back({body, id});
  }
};

} // namespace

std::vector<RuntimeTextLiteral>
verifiedRuntimeTextLiterals(const FrontendResult &frontend,
                            std::vector<BodyQueryInput> *bodyInputs) {
  if (!frontend.canGenerateCode())
    return {};
  return CheckedRuntimeText(frontend).collect(bodyInputs);
}

} // namespace lang
