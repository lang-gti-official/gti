#include "gti/checked_body_cache.h"
#include "gti/hir.h"
#include <algorithm>

namespace lang {
namespace {
constexpr unsigned maxNodes = 64, maxRows = 8192, maxBytes = 2 << 20;
bool plainScalar(const SemanticType &type) {
  return isPassiveScalarValueType(type) && type == SemanticType(type.kind);
}
bool comparisonOperator(TokenKind op) {
  return op == TokenKind::LESS || op == TokenKind::LESS_EQUAL ||
         op == TokenKind::GREATER || op == TokenKind::GREATER_EQUAL ||
         op == TokenKind::EQUAL_EQUAL || op == TokenKind::BANG_EQUAL;
}
void integer(std::string &out, unsigned n) {
  for (unsigned i = 0; i < 4; ++i)
    out.push_back(static_cast<char>(n >> (i * 8)));
}
std::optional<unsigned> readInteger(std::string_view &data) {
  if (data.size() < 4)
    return {};
  unsigned n = 0;
  for (unsigned i = 0; i < 4; ++i)
    n |= static_cast<unsigned>(static_cast<unsigned char>(data[i])) << (8 * i);
  data.remove_prefix(4);
  return n;
}
void nodeRecord(std::string &out, HirValueKind kind, SemanticType::Kind type,
                std::optional<TokenKind> operation,
                std::optional<unsigned> param,
                const std::vector<unsigned> &inputs) {
  out.push_back(static_cast<char>(kind));
  out.push_back(static_cast<char>(type));
  integer(out, operation ? 1 + static_cast<unsigned>(*operation) : 0);
  out.push_back(static_cast<char>(param ? 1 + *param : 0));
  out.push_back(static_cast<char>(inputs.size()));
  for (auto input : inputs)
    out.push_back(static_cast<char>(input));
}

std::optional<unsigned> bindExpression(CheckedReturnBody &body,
                                       const FunctionInfo &function,
                                       const SemanticModel &model,
                                       const Expr &expr, unsigned depth) {
  if (depth > 16 || body.nodes.size() >= maxNodes)
    return {};
  CheckedBodyNode node{.source = &expr, .kind = HirValueKind::Variable};
  const auto child = [&](const ExprPtr &e) {
    if (auto id = bindExpression(body, function, model, *e, depth + 1)) {
      node.operands.push_back(*id);
      return true;
    }
    return false;
  };
  const auto *get = exprAs<Get>(&expr);
  const auto *variable = exprAs<Variable>(get ? get->object().get() : &expr);
  const bool receiver = get && exprAs<This>(get->object().get());
  if (variable || receiver) {
    if (receiver) {
      if (!function.ownerClass || function.staticMember)
        return {};
      node.parameter = CheckedBodyNode::receiverInput;
      node.type = SemanticType::classType(function.ownerClass);
    } else {
      if (variable->name().generated || variable->name().expansion ||
          variable->patternAuto())
        return {};
      const auto &params = function.declaration->parameters();
      for (unsigned i = 0; i < params.size(); ++i)
        if (variable->name().lexeme == params[i].name.lexeme)
          node.parameter = i;
      if (!node.parameter)
        return {};
      node.type = function.parameterTypes[*node.parameter];
    }
    if (get) {
      if (get->access().kind != TokenKind::DOT || get->name().generated ||
          get->name().expansion || node.type.kind != SemanticType::Class)
        return {};
      const auto *record = model.findClassType(node.type.classId);
      if (!record)
        return {};
      const auto field =
          std::ranges::find_if(record->fields, [&](const auto &x) {
            return x.declaration &&
                   x.declaration->name().lexeme == get->name().lexeme;
          });
      if (field == record->fields.end())
        return {};
      node.kind = HirValueKind::MemberAccess;
      node.operation = get->access().kind;
      node.type = field->type;
      integer(body.identity,
              static_cast<unsigned>(field - record->fields.begin()));
    }
    if (!plainScalar(node.type))
      return {};
  } else if (const auto *b = exprAs<Binary>(&expr)) {
    if (b->oper().generated || b->oper().expansion || !child(b->left()) ||
        !child(b->right()))
      return {};
    const auto &type = body.nodes[node.operands[0]].type;
    if (type != body.nodes[node.operands[1]].type)
      return {};
    node.operation = b->oper().kind;
    node.kind = HirValueKind::Binary;
    if (comparisonOperator(*node.operation)) {
      node.type = SemanticType::Bool;
    } else if ((type == SemanticType::Float || type == SemanticType::Double) &&
               (*node.operation == TokenKind::PLUS ||
                *node.operation == TokenKind::MINUS ||
                *node.operation == TokenKind::STAR ||
                *node.operation == TokenKind::SLASH)) {
      node.type = type;
    } else
      return {};
  } else if (const auto *logic = exprAs<Logical>(&expr)) {
    if (!child(logic->left()) || !child(logic->right()) ||
        body.nodes[node.operands[0]].type != SemanticType::Bool ||
        body.nodes[node.operands[1]].type != SemanticType::Bool)
      return {};
    node.kind = HirValueKind::Logical;
    node.operation = logic->oper().kind;
    node.type = SemanticType::Bool;
  } else if (const auto *c = exprAs<ConditionalExpr>(&expr)) {
    if (!child(c->condition()) || !child(c->thenExpression()) ||
        !child(c->elseExpression()) ||
        body.nodes[node.operands[0]].type != SemanticType::Bool ||
        body.nodes[node.operands[1]].type != body.nodes[node.operands[2]].type)
      return {};
    node.kind = HirValueKind::Conditional;
    node.type = body.nodes[node.operands[1]].type;
  } else
    return {};
  if (body.nodes.size() >= maxNodes)
    return {};
  body.nodes.push_back(std::move(node));
  return static_cast<unsigned>(body.nodes.size() - 1);
}

bool appendType(std::string &signature, const SemanticType &type,
                const SemanticModel &model) {
  integer(signature, type.kind);
  if (plainScalar(type))
    return true;
  if (type.kind != SemanticType::Class ||
      type != SemanticType::classType(type.classId))
    return false;
  const auto *c = model.findClassType(type.classId);
  if (!c || !c->declaration || !c->declaration->attributes().empty() ||
      (c->declaration->kind() != ClassKind::Struct &&
       c->declaration->kind() != ClassKind::Class) ||
      !c->genericParameters.empty() || !c->bases.empty() || c->fields.empty() ||
      c->fields.size() > 64 ||
      c->compilerCapability != CompilerCapabilityTypeKind::None)
    return false;
  const auto *life = model.findClassLifecycle(*c->declaration);
  if (!life || life->polymorphic || life->requiresActiveDropState ||
      life->declaredDestructor || life->declaredCopyConstructor ||
      life->declaredMoveConstructor)
    return false;
  integer(signature, c->fields.size());
  signature += c->qualifiedName;
  signature += '\0';
  for (const auto &field : c->fields) {
    if (!field.declaration || !plainScalar(field.type))
      return false;
    const auto *binding = model.findBinding(*field.declaration);
    const auto *symbol =
        binding ? model.database().findSymbol(binding->symbol) : nullptr;
    if (!symbol)
      return false;
    integer(signature, static_cast<unsigned>(symbol->access));
    integer(signature, symbol->mutableBinding);
    signature += field.declaration->name().lexeme;
    signature += '\0';
    integer(signature, field.type.kind);
  }
  return true;
}

std::optional<CheckedReturnBody> bindReturnBody(const FunctionInfo &function,
                                                const SemanticModel &model) {
  auto *decl = function.bodyDeclaration();
  if (!decl || decl != function.declaration || !decl->body() ||
      (decl->body()->statements().empty() ||
       decl->body()->statements().size() > 16) ||
      decl->isConstexpr() || decl->isConsteval() || decl->isMacro() ||
      function.macroExpansion || !function.genericParameters.empty() ||
      function.parameterPack || function.neverReturns || function.entryPoint ||
      decl->name().generated || decl->name().expansion ||
      !plainScalar(function.returnType) ||
      function.parameterTypes.size() > 32 ||
      function.parameterTypes.size() != decl->parameters().size())
    return {};
  std::string signature;
  for (unsigned i = 0; i < function.parameterTypes.size(); ++i) {
    const auto &type = function.parameterTypes[i];
    const auto &parameter = decl->parameters()[i];
    if (parameter.mutability == Mutability::Mutable ||
        parameter.name.lexeme.empty())
      return {};
    if (!appendType(signature, type, model))
      return {};
  }
  if (function.ownerClass) {
    if (function.staticMember || function.virtualMethod ||
        function.overrideMethod ||
        decl->receiverMutability() != ReceiverMutability::ReadOnly ||
        !appendType(signature, SemanticType::classType(function.ownerClass),
                    model))
      return {};
  }
  const auto &statements = decl->body()->statements();
  const auto *ret = stmtAs<ReturnStmt>(statements.back().get());
  if (!ret || !ret->value())
    return {};
  CheckedReturnBody result{.statement = ret};
  result.identity = std::string(decl->name().source.text()) + '\0' +
                    function.qualifiedName + '\0' + signature;
  integer(result.identity, statements.size());
  for (std::size_t i = 0; i + 1 < statements.size(); ++i) {
    const auto *guard = stmtAs<IfStmt>(statements[i].get());
    if (!guard || guard->isConstexpr() || guard->initializer() ||
        guard->elseBranch())
      return {};
    const auto *taken = stmtAs<ReturnStmt>(guard->thenBranch().get());
    if (!taken || !taken->value())
      return {};
    auto end = bindExpression(result, function, model, *taken->value(), 0);
    if (!end || result.nodes[*end].type != function.returnType)
      return {};
    result.guards.push_back({guard, taken, *end});
    integer(result.identity, *end);
  }
  if (!bindExpression(result, function, model, *ret->value(), 0) ||
      result.nodes.back().type != function.returnType)
    return {};
  // This is the spelling and binding of the input tree. Operand registers
  // and the checked result types are outputs stored in the HIR row.
  auto &key = result.identity;
  for (const auto &n : result.nodes) {
    integer(key, static_cast<unsigned>(n.source->exprKind()));
    integer(key, n.operation ? 1 + static_cast<unsigned>(*n.operation) : 0);
    integer(key, n.parameter ? 1 + *n.parameter : 0);
  }
  integer(key, function.returnType.kind);
  if (key.size() > 4096)
    return {};
  return result;
}
} // namespace

std::span<const CheckedBodyNode>
CheckedReturnBody::instructionsFor(const ReturnStmt &ret) const {
  std::size_t start = 0;
  const std::span instructions(nodes);
  for (const auto &guard : guards) {
    auto end = guard.lastNode + 1;
    if (guard.taken == &ret)
      return instructions.subspan(start, end - start);
    start = end;
  }
  return statement == &ret ? instructions.subspan(start)
                           : std::span<const CheckedBodyNode>{};
}

std::optional<CheckedReturnBody>
CheckedBodyCache::lookup(const FunctionInfo &function,
                         const SemanticModel &model) const {
  if (previous.empty())
    return {};
  auto body = bindReturnBody(function, model);
  if (!body)
    return {};
  const auto found = previous.find(body->identity);
  if (found == previous.end())
    return {};
  // Bind the saved instruction stream to this syntax. Reject the whole
  // row before publishing any semantic facts if an edge or opcode is stale.
  std::string_view bytes = found->second;
  for (auto &n : body->nodes) {
    if (bytes.size() < 8)
      return {};
    const auto kind =
        static_cast<HirValueKind>(static_cast<unsigned char>(bytes[0]));
    const auto type =
        static_cast<SemanticType::Kind>(static_cast<unsigned char>(bytes[1]));
    bytes.remove_prefix(2);
    const auto op = *readInteger(bytes);
    const unsigned param = static_cast<unsigned char>(bytes[0]),
                   count = static_cast<unsigned char>(bytes[1]);
    bytes.remove_prefix(2);
    if (kind != n.kind || type != n.type.kind ||
        op != (n.operation ? 1 + static_cast<unsigned>(*n.operation) : 0) ||
        param != (n.parameter ? 1 + *n.parameter : 0) ||
        count != n.operands.size() || bytes.size() < count)
      return {};
    std::vector<unsigned> inputs(bytes.begin(), bytes.begin() + count);
    if (inputs != n.operands)
      return {};
    n = {.source = n.source,
         .kind = kind,
         .type = SemanticType(type),
         .operation =
             op ? std::optional(static_cast<TokenKind>(op - 1)) : std::nullopt,
         .operands = std::move(inputs),
         .parameter = param ? std::optional(param - 1) : std::nullopt};
    bytes.remove_prefix(count);
  }
  if (!bytes.empty())
    return {};
  return body;
}

std::optional<CheckedReturnBody>
CheckedBodyCache::lookupForLowering(const FunctionInfo &function,
                                    const SemanticModel &model) const {
  auto body = lookup(function, model);
  if (!body)
    return {};
  for (const auto &guard : body->guards)
    if (model.typeOf(*guard.branch->condition()) != SemanticType::Bool)
      return {};
  for (const auto &node : body->nodes) {
    const auto *info = model.findExpression(*node.source);
    if (!info || info->type != node.type || model.findOperator(*node.source) ||
        model.findContextualConversion(*node.source))
      return {};
  }
  return body;
}

void CheckedBodyCache::capture(const FunctionInfo &function,
                               const SemanticModel &model, const HirBody &hir) {
  if (used.size() >= maxRows)
    return;
  auto body = bindReturnBody(function, model);
  if (!body || hir.roots.size() != body->guards.size() + 1 ||
      hir.statements.size() != 2 * body->guards.size() + 1 ||
      hir.values.empty() ||
      std::ranges::any_of(hir.dropObligations, [&](const auto &drop) {
        const auto binding =
            std::ranges::find(hir.bindings, drop.binding, &HirBinding::id);
        return drop.kind != HirDropObligationKind::Binding ||
               binding == hir.bindings.end() || !binding->parameter;
      }))
    return;
  const auto returned = [&](const HirStatement *statement,
                            const ReturnStmt *source) {
    auto *value = hir.valueForSource(*source->value());
    return statement && statement->source == source &&
           statement->kind == HirStatementKind::Return && value &&
           statement->value == value->id;
  };
  if (!returned(hir.findStatement(hir.roots.back()), body->statement))
    return;
  for (std::size_t i = 0; i < body->guards.size(); ++i) {
    const auto &g = body->guards[i];
    const auto *branch = hir.findStatement(hir.roots[i]);
    const auto *condition = hir.valueForSource(*g.branch->condition());
    if (!branch || branch->source != g.branch ||
        branch->kind != HirStatementKind::If || branch->conditionalPattern ||
        branch->elseBranch || !condition ||
        condition->info.type != SemanticType::Bool ||
        branch->condition != condition->id || !branch->body ||
        !returned(hir.findStatement(*branch->body), g.taken))
      return;
  }
  std::string recipe;
  for (unsigned i = 0; i < body->nodes.size(); ++i) {
    const auto &n = body->nodes[i];
    const auto *value = hir.valueForSource(*n.source);
    if (!value)
      return;
    const auto &v = *value;
    if (v.source != n.source || v.kind != n.kind || v.info.type != n.type ||
        v.operation != n.operation || v.constant ||
        v.definedFailure != DefinedFailureOperation{} || v.receiver ||
        v.callPlan || v.functionTarget || !v.sequencedInputs.empty() ||
        (n.kind != HirValueKind::MemberAccess &&
         v.operands.size() != n.operands.size()) ||
        model.findContextualConversion(*n.source) ||
        model.findOperator(*n.source))
      return;
    std::vector<unsigned> inputs;
    for (unsigned j = 0; j < n.operands.size(); ++j) {
      const auto pos = n.operands[j];
      const auto *input = hir.valueForSource(*body->nodes[pos].source);
      if (pos >= i || !input || input->id != v.operands[j])
        return;
      inputs.push_back(pos);
    }
    if (n.parameter) {
      const auto *get = exprAs<Get>(n.source);
      const auto *receiver = get ? hir.valueForSource(*get->object()) : value;
      if (!receiver || (get && (v.operands.size() != 1 ||
                                v.operands.front() != receiver->id)))
        return;
      if (*n.parameter == CheckedBodyNode::receiverInput) {
        if (!get || receiver->kind != HirValueKind::This)
          return;
      } else {
        const auto *binding =
            model.findBinding(function.declaration->parameters()[*n.parameter]);
        if (!binding || !binding->symbol || binding->symbol != receiver->symbol)
          return;
      }
    } else if (v.symbol || v.ownership || v.place ||
               v.info != ExpressionInfo{.type = n.type,
                                        .traits = semanticTraits(n.type)})
      return;
    nodeRecord(recipe, v.kind, v.info.type.kind, v.operation, n.parameter,
               inputs);
  }
  const auto cost = 8 + body->identity.size() + recipe.size();
  if (cost <= maxBytes - usedBytes &&
      used.emplace(std::move(body->identity), std::move(recipe)).second)
    usedBytes += cost;
}

void CheckedBodyCache::recordLowered(std::string_view name) {
  ++loweredHits;
  if (loweredNames.size() < 8 &&
      std::ranges::find(loweredNames, name) == loweredNames.end())
    loweredNames.emplace_back(name);
}
std::string CheckedBodyCache::snapshot() const {
  std::string out;
  out.reserve(usedBytes);
  for (const auto &[key, val] : used) {
    integer(out, key.size());
    integer(out, val.size());
    out += key;
    out += val;
  }
  return out;
}
void CheckedBodyCache::restore(std::string_view data) {
  if (data.size() > maxBytes)
    return;
  decltype(previous) rows;
  while (!data.empty()) {
    if (data.size() < 8 || rows.size() >= maxRows)
      return;
    const auto k = *readInteger(data), v = *readInteger(data);
    if (!k || !v || k > 4096 || v > 4096 || k + v > data.size() ||
        !rows.emplace(std::string(data.substr(0, k)),
                      std::string(data.substr(k, v)))
             .second)
      return;
    data.remove_prefix(k + v);
  }
  previous = std::move(rows);
}
} // namespace lang
