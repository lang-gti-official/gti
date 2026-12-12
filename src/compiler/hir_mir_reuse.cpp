#include "hir_mir_reuse.h"

#include "gti/frontend_work.h"
#include "gti/mir_verification_cache.h"
#include "gti/semantic_model.h"

#include <algorithm>

namespace lang {
namespace {

// Only closed scalar returns have an empty demand list. In particular, a
// lookup that now selects a conversion, operator or storage must run normal
// discovery even if the written expression did not change.
bool describe(const HirFunctionInstance &fn, const SemanticModel &model,
              const HirBody &body, std::string &key,
              std::vector<const Expr *> &expressions) {
  const auto *decl = fn.source;
  if (!decl || !decl->body() || decl->body()->statements().size() != 1 ||
      fn.owner || fn.async || fn.bodyOmitted || decl->isConstexpr() ||
      decl->isConsteval() || decl->operatorName() || decl->runtimeBinding() ||
      decl->hasCLinkage() || !decl->functionAttributes().empty() ||
      !fn.valueArguments.empty() || !fn.typeArguments.empty() ||
      fn.entryKind != ProgramEntryKind::None || decl->name().generated ||
      decl->name().expansion || body.bindings.size() > 8 ||
      (fn.returnType != SemanticType::Int32 &&
       fn.returnType != SemanticType::Float))
    return false;
  const auto *ret =
      stmtAs<ReturnStmt>(decl->body()->statements().front().get());
  if (!ret || !ret->value() || ret->keyword().generated ||
      ret->keyword().expansion)
    return false;
  const auto *info = model.findFunction(fn.declaration);
  if (!info || info->qualifiedName.size() > 512 ||
      !info->genericParameters.empty() || fn.requiresUnsafe ||
      fn.neverReturns || fn.tracksCaller || fn.proceduralFunction ||
      fn.staticMember || fn.virtualMethod || decl->name().lexeme == "main")
    return false;
  key = std::to_string(info->qualifiedName.size()) + ":" + info->qualifiedName +
        "/" + std::to_string(fn.id) + "/" + std::to_string(fn.sourceUnit) +
        "/" + std::to_string(fn.declaration) + "/" +
        std::to_string(fn.returnType.kind) + "/";
  for (const auto &binding : body.bindings) {
    if (!binding.parameter || binding.info.type != fn.returnType ||
        binding.info.constant || binding.parameter->pack ||
        binding.info.access != AccessMode::ReadOnly || !binding.info.symbol)
      return false;
  }
  const auto visit = [&](auto &self, const Expr &node, unsigned depth) -> bool {
    if (depth > 24 || expressions.size() >= 32 || key.size() > 2048)
      return false;
    const auto *info = model.findExpression(node);
    if (!info || info->type != fn.returnType || model.findOperator(node) ||
        model.findContextualConversion(node) || model.findConstruction(node) ||
        model.findImmediateInvocation(node) ||
        model.findExpressionAlias(node) || model.findImplicitReturnMove(node) ||
        model.isProgramConstantSubstitution(node) ||
        model.findBorrowDependencySet(node) ||
        model.unsafeOperation(node) != UnsafeOperationKind::None)
      return false;
    if (const auto *variable = exprAs<Variable>(&node)) {
      const auto id = model.findResolvedSymbol(node);
      auto binding = std::ranges::find_if(
          body.bindings, [&](const auto &b) { return b.info.symbol == id; });
      if (variable->name().generated || variable->name().expansion ||
          binding == body.bindings.end())
        return false;
      key += "v" + std::to_string(binding - body.bindings.begin()) + ";";
    } else if (const auto *literal = exprAs<LiteralExpr>(&node)) {
      const auto &token = literal->token();
      if (token.generated || token.expansion || token.lexeme.size() > 128 ||
          (token.kind != TokenKind::INT_LITERAL &&
           token.kind != TokenKind::FLOAT_LITERAL))
        return false;
      key += "l" + std::to_string(token.lexeme.size()) + ":" + token.lexeme;
    } else if (const auto *binary = exprAs<Binary>(&node)) {
      const auto &op = binary->oper();
      if (op.generated || op.expansion ||
          (op.lexeme != "+" && op.lexeme != "-" && op.lexeme != "*" &&
           op.lexeme != "/" && op.lexeme != "%"))
        return false;
      key += op.lexeme;
      if (!self(self, *binary->left(), depth + 1) ||
          !self(self, *binary->right(), depth + 1))
        return false;
    } else if (const auto *group = exprAs<Grouping>(&node)) {
      key += "(";
      if (group->unsafeKeyword() ||
          !self(self, *group->expression(), depth + 1))
        return false;
    } else
      return false;
    expressions.push_back(&node);
    return expressions.size() <= 32;
  };
  return visit(visit, *ret->value(), 0);
}

// Adopting a preamble can renumber parameter symbols. The key records
// which parameter each use resolved to. Translate only those exact roots.
struct Parameters {
  const HirBody &oldBody;
  const HirBody &newBody;

  bool translate(SymbolId &symbol) const {
    if (!symbol)
      return true;
    for (std::size_t i = 0; i < oldBody.bindings.size(); ++i)
      if (oldBody.bindings[i].info.symbol == symbol &&
          i < newBody.bindings.size()) {
        symbol = newBody.bindings[i].info.symbol;
        return true;
      }
    return false;
  }

  bool translate(PlaceKey &key, PlaceDomain domain) const {
    key.domain = domain;
    return !key.receiver && key.projections.empty() && key.root &&
           translate(key.root);
  }
};

// Dense IDs can be kept only if this request would allocate exactly the
// same ranges. Every syntax reference and place domain belongs to this run.
bool rebind(HirBody &copy, const HirBody &inputs, const SemanticModel &model,
            const std::vector<const Expr *> &nodes, HirValueId nextValue,
            HirStatementId nextStatement, PlaceDomain domain) {
  if (copy.values.size() != nodes.size() ||
      copy.bindings.size() != inputs.bindings.size() ||
      copy.statements.front().id != nextStatement)
    return false;
  const Parameters parameters{copy, inputs};
  for (std::size_t i = 0; i < inputs.bindings.size(); ++i) {
    auto info = copy.bindings[i].info;
    if (copy.bindings[i].id != inputs.bindings[i].id ||
        !parameters.translate(info.symbol) || info != inputs.bindings[i].info)
      return false;
  }
  copy.placeDomain = domain;
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    const auto &node = *nodes[i];
    auto &v = copy.values[i];
    if (v.id != nextValue + i || v.info != *model.findExpression(node) ||
        v.constant != model.findConstant(node) ||
        !parameters.translate(v.symbol) ||
        v.symbol != model.findResolvedSymbol(node))
      return false;
    const auto *event = model.findOwnershipEvent(node);
    const auto *place = model.findPlace(node);
    if (!place && event)
      place = &event->place;
    if (bool(v.place) != bool(place) || bool(v.ownership) != bool(event))
      return false;
    if (place) {
      if (!parameters.translate(*v.place, place->domain) || *v.place != *place)
        return false;
      v.place->domain = copy.placeDomain;
    }
    if (event) {
      if (!parameters.translate(v.ownership->place, event->place.domain) ||
          *v.ownership != *event)
        return false;
      v.ownership->place.domain = copy.placeDomain;
    }
    const auto *failure = model.findDefinedFailure(node);
    const auto current = failure ? *failure : DefinedFailureOperation{};
    if (v.definedFailure.propagation != current.propagation ||
        v.definedFailure.localOrigins.size() != current.localOrigins.size())
      return false;
    for (std::size_t j = 0; j < current.localOrigins.size(); ++j)
      if (v.definedFailure.localOrigins[j].outcomes !=
          current.localOrigins[j].outcomes)
        return false;
    v.definedFailure = current;
    v.source = &node;
  }
  copy.bindings = inputs.bindings;
  return true;
}

bool eligible(const HirBody &hir, const MirBody &mir) {
  if (hir.statements.size() != 1 ||
      hir.statements.front().kind != HirStatementKind::Return ||
      !hir.dropObligations.empty() || !hir.sourceAliases.empty() ||
      !hir.directInitializations.empty() ||
      !hir.contextualConstructions.empty() ||
      !hir.emptyReturnConstructions.empty() ||
      !hir.immediateVoidCompletions.empty() || !mir.loans.empty() ||
      !mir.dropObligations.empty() || mir.hasCallerLocation ||
      !mir.referentStores.empty() ||
      !mir.programConstantSubstitutions.empty() ||
      !mir.rangeIterations.empty() || mir.blocks.size() > 64)
    return false;
  for (const auto &v : hir.values)
    if ((v.kind != HirValueKind::Variable && v.kind != HirValueKind::Literal &&
         v.kind != HirValueKind::Binary && v.kind != HirValueKind::Grouping) ||
        v.borrowDependencies || !v.captureBorrowDependencies.empty() ||
        v.programConstantSubstitution || v.functionTarget || v.callPlan ||
        v.lambdaTarget || v.sourceLocation || v.callerLocation ||
        v.definedFailure.propagation != FailurePropagationKind::None)
      return false;
  for (const auto &block : mir.blocks)
    for (const auto &instruction : block.instructions)
      if (instruction.callerLocation || instruction.functionTarget ||
          instruction.constructorTarget || instruction.lambdaTarget ||
          instruction.definedFailure.propagation !=
              FailurePropagationKind::None ||
          instruction.localFailureSites.size() !=
              instruction.definedFailure.localOrigins.size() ||
          (!instruction.definedFailure.empty() &&
           (!hir.findValue(instruction.hirValue) ||
            hir.findValue(instruction.hirValue)->definedFailure !=
                instruction.definedFailure)))
        return false;
  return true;
}

} // namespace

LoweringReuse::LoweringReuse(MirVerificationCache &cache, std::string key,
                             FrontendWorkMetrics *metrics)
    : store(*cache.lowerings), work(metrics), context(std::move(key)) {
  std::lock_guard lock(store.mutex);
  ticket = ++store.ticket;
  if (store.current && store.current->context == context)
    previous = store.current;
}

bool LoweringReuse::restoreHir(const HirFunctionInstance &fn,
                               const SemanticModel &model, HirBody &body,
                               HirValueId nextValue,
                               HirStatementId nextStatement,
                               PlaceDomain domain) {
  Candidate candidate;
  if (candidates.size() >= 128 ||
      !describe(fn, model, body, candidate.key, candidate.expressions))
    return false;
  candidate.source = fn.source;
  auto &current =
      candidates.insert_or_assign(fn.id, std::move(candidate)).first->second;
  if (!previous)
    return false;
  auto found = previous->leaves.find(current.key);
  if (found == previous->leaves.end())
    return false;
  auto copy = found->second.hir;
  if (!rebind(copy, body, model, current.expressions, nextValue, nextStatement,
              domain))
    return false;
  copy.statements.front().source =
      fn.source->body()->statements().front().get();
  body = std::move(copy);
  current.hit = &found->second;
  if (work)
    ++work->hirBodyReuses;
  return true;
}

bool LoweringReuse::restoreMir(const HirFunctionInstance &fn,
                               const FailureMetadata &metadata,
                               MirBody &body) const {
  const auto found = candidates.find(fn.id);
  if (found == candidates.end() || !found->second.hit ||
      found->second.source != fn.source || fn.bodyOmitted)
    return false;
  auto copy = found->second.hit->mir;
  copy.placeDomain = fn.body.placeDomain;
  const Parameters parameters{found->second.hit->hir, fn.body};
  for (auto &place : copy.places)
    if (!parameters.translate(place.symbol) || !place.projections.empty() ||
        (place.key && !parameters.translate(*place.key, copy.placeDomain)))
      return false;
  for (auto &block : copy.blocks)
    for (auto &op : block.instructions) {
      if (op.ownership &&
          !parameters.translate(op.ownership->place, copy.placeDomain))
        return false;
      if (op.definedFailure.empty())
        continue;
      const auto *value = fn.body.findValue(op.hirValue);
      if (!value || value->definedFailure.empty())
        return false;
      op.definedFailure = value->definedFailure;
      op.localFailureSites.clear();
      for (const auto &origin : op.definedFailure.localOrigins) {
        const auto site = metadata.siteFor(origin);
        if (!site)
          return false;
        op.localFailureSites.push_back(*site);
      }
    }
  body = std::move(copy);
  return true;
}

void LoweringReuse::publish(const HirProgram &hir, const MirProgram &mir) {
  auto generation = std::make_shared<LoweringGeneration>();
  generation->context = context;
  std::size_t budget = 8 * 1024 * 1024;
  for (auto &[id, candidate] : candidates) {
    const auto *h = hir.findFunctionInstance(id);
    const auto *m = mir.findFunctionInstance(id);
    if (!h || !m || h->source != candidate.source || h->bodyOmitted ||
        m->definitionKind != MirDefinitionKind::Source ||
        h->body.values.size() != candidate.expressions.size() ||
        !eligible(h->body, m->body))
      continue;
    std::size_t bytes = sizeof(LoweredLeaf) + candidate.key.size() +
                        h->body.values.size() * sizeof(HirValue) +
                        h->body.bindings.size() * sizeof(HirBinding) +
                        m->body.blocks.size() * sizeof(MirBlock) +
                        m->body.values.size() * sizeof(MirValue) +
                        m->body.places.size() * sizeof(MirPlace);
    for (const auto &block : m->body.blocks)
      bytes += block.instructions.size() * sizeof(MirInstruction);
    if (bytes > budget)
      continue;
    auto copy = h->body;
    bool matched = true;
    for (std::size_t i = 0; i < copy.values.size(); ++i) {
      matched &= copy.values[i].source == candidate.expressions[i];
      copy.values[i].source = nullptr;
    }
    if (!matched)
      continue;
    copy.statements.front().source = nullptr;
    for (auto &binding : copy.bindings)
      binding.parameter = nullptr;
    generation->leaves.emplace(candidate.key,
                               LoweredLeaf{std::move(copy), m->body});
    budget -= bytes;
  }
  if (generation->leaves.empty())
    return;
  std::lock_guard lock(store.mutex);
  if (ticket == store.ticket)
    store.current = std::move(generation);
}
} // namespace lang
