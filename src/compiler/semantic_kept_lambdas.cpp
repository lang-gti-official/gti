#include "gti/application_functions.h"
#include "gti/instance_requests.h"
#include "semantic_analyzer_impl.h"
#include "staged_syntax_identity.h"

#include <algorithm>

// An edit checks the function that it changes again, but not the lambdas in it
// that it left alone. A lambda's body reads nothing of the function except its
// captures: no lookup in it finds the function's other locals. So the last
// build's check still holds of the same syntax. What the captures are is
// part of the lambda's type, which the driver compares once it has a name for
// it (ApplicationRecords::replacement).
namespace lang {
std::vector<SemanticType> openTypes(const LambdaInfo &lambda) {
  std::vector<SemanticType> result;
  for (const auto &capture : lambda.captures)
    result.push_back(capture.type);
  // Only a final pack takes the place of several, and it is not inferred.
  for (std::size_t at = 0; at < lambda.inferredParameters.size(); ++at)
    if (lambda.inferredParameters[at])
      result.push_back(lambda.parameterTypes.at(at));
  return result;
}

std::optional<LambdaSurroundings> surroundings(const SemanticType &lambda) {
  LambdaSurroundings result;
  const auto add = [](auto &all, const auto &some) {
    all.insert(all.end(), some.begin(), some.end());
  };
  add(result.types, lambda.lambdaClassTypeArguments());
  add(result.types, lambda.lambdaFunctionTypeArguments());
  add(result.values, lambda.lambdaClassValueArguments());
  add(result.values, lambda.lambdaFunctionValueArguments());
  return result.types.empty() && result.values.empty()
             ? std::nullopt
             : std::optional(std::move(result));
}

bool sameLines(const WrittenLambda &left, const WrittenLambda &right) {
  return left.line == right.line && left.callLines == right.callLines &&
         std::ranges::equal(left.tokens, right.tokens, {},
                            &WrittenLambda::Token::line,
                            &WrittenLambda::Token::line);
}

auto SemanticVisitor::Impl::portableContext(std::uint32_t expansion,
                                            PortableExpansions &known) const
    -> std::optional<std::string> {
  Token token;
  token.expansion = expansion;
  const auto *context = macroContext(token);
  // One of a constexpr loop's copies, or a macro's own types and values.
  if (!context || !context->types.empty() || !context->values.empty() ||
      !context->queryScopes.empty())
    return std::nullopt;
  std::string text;
  const auto number = [&](std::uint64_t value) {
    text += std::to_string(value);
    text += ' ';
  };
  const auto name = [&](std::string_view value) {
    number(value.size());
    text += value;
  };
  number(context->namespaceScope.size());
  for (const auto &space : context->namespaceScope)
    name(space);
  const auto *unit = std::as_const(*sourceGraph).findUnit(context->sourceUnit);
  name(unit ? unit->path.string() : std::string());
  const auto *owner = context->ownerClass
                          ? semanticModel.findClassType(*context->ownerClass)
                          : nullptr;
  if (context->ownerClass && !owner)
    return std::nullopt;
  name(owner ? owner->qualifiedName : std::string());
  number(context->staticMember);
  number(context->definition);
  number(context->evaluationOrder.has_value());
  number(context->lexicalLambdaDepth == lambdaDepth);
  number(context->localBindingIdentity == 0
             ? 0
             : known.fresh
                   .try_emplace(context->localBindingIdentity,
                                known.fresh.size() + 1)
                   .first->second);
  name(context->invocation ? context->invocation->lexeme : std::string());
  if (const auto &caller = context->caller)
    known.callLines.push_back(caller->line);
  if (const auto &origin = context->origin) {
    number(origin->site.kind);
    number(origin->site.copy);
    if (origin->parent) {
      const auto parent = origin->parent < expansion
                              ? portableContext(origin->parent, known)
                              : std::nullopt;
      if (!parent)
        return std::nullopt;
      text += *parent;
    }
  }
  return text;
}

auto SemanticVisitor::Impl::writtenLambda(
    const Lambda &expr, const std::vector<LambdaCaptureInfo> &captures,
    const ScopeStack &enclosing) const -> std::shared_ptr<const WrittenLambda> {
  if (toolingOccurrences || buildingPreamble || sourceGraph == nullptr ||
      expr.isAsync() || !constexprForFrames.empty())
    return nullptr;
  bool generic =
      currentClass && !classInfo(*currentClass).genericParameters.empty();
  // An edit of one that runs at compile time also redoes all that use it.
  const Token *function = nullptr;
  if (currentFunctionDeclaration != nullptr) {
    if (currentFunctionDeclaration->isConstexpr() ||
        currentFunctionDeclaration->isMacro() ||
        currentFunctionDeclaration->isProceduralMacro())
      return nullptr;
    generic |= !genericParametersFor(*currentFunctionDeclaration).empty();
    function = &currentFunctionDeclaration->name();
  } else if (currentConstructorDeclaration != nullptr) {
    const auto *info =
        semanticModel.findConstructor(*currentConstructorDeclaration);
    if (currentConstructorDeclaration->isConstexpr() || !info)
      return nullptr;
    generic |= !info->genericParameters.empty();
    function = &currentConstructorDeclaration->name();
  }
  // Generic code is checked once by itself, which has no record, and once for
  // each of its instances. A constructor that is not generic can be checked
  // again for its object, which is the check that its code is made from.
  if (!function || function->generated || function->expansion != 0 ||
      (generic && !instanceAnalysisActive))
    return nullptr;
  const auto &graph = std::as_const(*sourceGraph);
  const auto *unit =
      graph.findUnit(graph.sourceUnitForPath(function->source.text()));
  // Nobody edits the functions of a fetched package, but an edit can redo their
  // instances.
  if (!unit || (!generic && !graph.isEditable(*unit)))
    return nullptr;

  const Token &bracket = expr.bracket();
  WrittenLambda result{.nested = lambdaDepth != 0};
  PortableExpansions known{.fresh = {}, .callLines = result.callLines};
  auto syntax = lambdaSyntax(expr, [&](std::uint32_t expansion) {
    return portableContext(expansion, known);
  });
  if (!syntax)
    return nullptr;
  result.digest = std::move(syntax->digest);
  result.names = std::move(syntax->names);
  // What it sees of the bodies around it, apart from what it captures. The
  // name that a `using` declares matters only to a lambda that has it.
  std::string outer;
  for (const auto &scope : enclosing)
    for (const auto &group : scope.usingScopes) {
      const auto before = outer.size();
      for (const auto &binding : group) {
        const auto &use = *binding.declaration;
        const std::string name(use.target().last().lexeme);
        if (use.opensNamespace() || result.names.contains(name))
          outer += (use.opensNamespace() ? " *" : " ") +
                   binding.targetNamespace + "::" + name;
      }
      if (outer.size() != before)
        outer += ';';
    }
  if (!outer.empty())
    result.digest += outer;
  result.path = bracket.source.text();
  result.start = syntax->start;
  result.end = syntax->end;
  result.line = syntax->line;
  result.tokens = std::move(syntax->tokens);
  for (const auto &capture : captures)
    result.ownerless.push_back(capture.ownerlessText);
  return std::make_shared<const WrittenLambda>(std::move(result));
}

auto SemanticVisitor::Impl::namedDeclarations() const
    -> const DeclarationNames * {
  const Impl *root = this;
  while (root->macroLookupBase)
    root = root->macroLookupBase;
  if (!root->declarationNames && root->analyzedProgram) {
    // To name a declaration is not to need its body.
    const FunctionDemandScope pauseDemand(root->semanticModel, nullptr);
    root->declarationNames = std::make_shared<const DeclarationNames>(
        root->semanticModel, *root->analyzedProgram, target);
  }
  return root->declarationNames.get();
}

auto SemanticVisitor::Impl::keptLambda(
    const Lambda &expr, const WrittenLambda &written,
    const std::vector<SemanticType> &openTypes,
    const std::optional<LambdaSurroundings> &around, bool specialization,
    RequestSessionContext::SourceLambdaIdentity &identity)
    -> std::pair<std::shared_ptr<const CheckedLambda>, SemanticType> {
  const auto &known = sourceGraph->checkedLambdas();
  if (!known)
    return {};
  const Token &function = currentFunctionDeclaration
                              ? currentFunctionDeclaration->name()
                              : currentConstructorDeclaration->name();
  const auto rows =
      known->functions.find({function.source.text(), function.position});
  if (rows == known->functions.end())
    return {};
  const auto *names = namedDeclarations();
  if (!names)
    return {};
  const auto &closures = requestSession.keptClosures;
  const auto typeOf = [&](InstanceRequestTable::Index type) {
    const auto request =
        type ? readInstanceRequest(known->results, type, *names, closures)
             : std::nullopt;
    return request ? request->returnType : SemanticType(SemanticType::Unknown);
  };
  // The driver compares a type that names a lambda which has no name here.
  const auto sameTypes = [&](const CheckedLambda &row) {
    if (row.given.size() != openTypes.size() + (around ? 1 : 0))
      return false;
    if (around) {
      const auto then = readInstanceRequest(known->results, row.given.back(),
                                            *names, closures);
      if (then &&
          (then->types != around->types || then->values != around->values))
        return false;
    }
    return std::ranges::equal(std::span(row.given).first(openTypes.size()),
                              openTypes, [&](const auto then, const auto &now) {
                                const auto type = typeOf(then);
                                return type == SemanticType::Unknown ||
                                       type == now;
                              });
  };
  const auto same = [&](const CheckedLambda &row) {
    const auto &then = row.written;
    return then.digest == written.digest && then.nested == written.nested &&
           then.ownerless == written.ownerless &&
           (!row.readsLine || sameLines(then, written)) && sameTypes(row);
  };
  // One place has a lambda for each instance of the code around it, and an
  // instance can be checked more than once.
  specialization |= around.has_value();
  auto kept = specialization ? nullptr : identity.kept;
  if (around)
    if (const auto again = std::ranges::find_if(identity.specializations,
                                                [&](const auto &row) {
                                                  return row.around == around &&
                                                         same(*row.lambda);
                                                });
        again != identity.specializations.end())
      kept = again->lambda;
  if (kept && !same(*kept))
    return {};
  if (!kept) {
    // Of several that are the same, each is one of the last build's, in order.
    // A macro can analyze its argument more than once.
    std::set<const CheckedLambda *> taken;
    std::shared_ptr<const CheckedLambda> here;
    for (const auto &[place, other] : requestSession.sourceLambdaIdentities) {
      auto chosen = other.specializations;
      if (other.kept)
        chosen.push_back({other.kept, std::nullopt});
      for (const auto &row : chosen) {
        taken.insert(row.lambda.get());
        if (std::get<0>(place) == expr.bracket().source.text() &&
            std::get<1>(place) == expr.bracket().position &&
            row.around == around && same(*row.lambda))
          here = row.lambda;
      }
    }
    const auto next = std::ranges::find_if(rows->second, [&](const auto &row) {
      return !taken.contains(row.get()) && same(*row);
    });
    if (next == rows->second.end() && !here)
      return {};
    kept = next == rows->second.end() ? here : *next;
  }
  SemanticType result = SemanticType::Unknown;
  if (expr.infersReturnType()) {
    result = typeOf(kept->result);
    if (result == SemanticType::Unknown)
      return {};
  }
  if (!kept->asks.empty()) {
    if (!sameOrder(kept->asks))
      return {};
    const AskerScope asking{requestSession, expr.bracket(), true};
    replayAsks(kept->asks);
  }
  if (specialization)
    identity.specializations.push_back({kept, around});
  else
    identity.kept = kept;
  return {std::move(kept), std::move(result)};
}

DeclaredLambda SemanticVisitor::Impl::declareLambda(LambdaInfo info) {
  // As for a body that is demanded late: no instance has these identifiers.
  if (instanceSymbolCeiling > semanticModel.database().symbolIdentityCeiling())
    semanticModel.reserveSymbolIdentities(instanceSymbolCeiling);
  nextLambdaId = std::max(nextLambdaId, instanceLambdaCeiling);
  const auto id = info.id = nextLambdaId++;
  // Each is a declaration of its own, although none is written here.
  const auto named = [&](const char *what, std::size_t index) {
    return Token(TokenKind::IDENTIFIER,
                 what + std::to_string(index + 1) + " of lambda " +
                     std::to_string(id),
                 {}, info.written->start, info.written->line,
                 TokenSourceName(info.written->path), false, true);
  };
  DeclaredLambda result;
  for (std::size_t at = 0; at < info.parameterTypes.size(); ++at) {
    const auto &type = info.parameterTypes[at];
    auto &binding = result.parameters.emplace_back(makeBindingInfo(type));
    binding.traits = typeTraits(type);
    binding.symbol = recordBindingSymbol(named("parameter ", at), type, false,
                                         SemanticBindingKind::Parameter);
    if (binding.symbol == 0)
      return {};
  }
  std::vector<SemanticType> captures;
  std::vector<LambdaCapture> fields;
  for (auto &capture : info.captures) {
    capture.traits = typeTraits(capture.type);
    capture.capture = capture.declaration = named("capture ", captures.size());
    capture.bindingSymbol =
        recordBindingSymbol(capture.capture, capture.type, false,
                            SemanticBindingKind::LambdaCapture);
    if (capture.bindingSymbol == 0)
      return {};
    captures.push_back(capture.type);
    fields.emplace_back(capture.capture, std::nullopt, nullptr);
  }
  info.declaredCaptures =
      std::make_shared<const std::vector<LambdaCapture>>(std::move(fields));
  const auto type = info.type;
  info.type = SemanticType::lambdaType(
      id, info.returnType, info.parameterTypes, captures,
      type.lambdaClassTypeArguments(), type.lambdaFunctionTypeArguments(),
      type.lambdaClassValueArguments(), type.lambdaFunctionValueArguments());
  info.traits = lambdaTraitsForCaptures(captures);
  if (info.rawAccessFree)
    info.rawAccessFreeType = info.type;
  info.capturedTextResult =
      info.capturedText && (info.returnType.kind == SemanticType::StringView ||
                            info.returnType.kind == SemanticType::CString);
  semanticModel.declareLambda(std::move(info));
  result.info = semanticModel.findLambda(id);
  return result;
}

} // namespace lang
