#include "gti/checked_body_cache.h"
#include "gti/compiled_template_body.h"
#include "gti/hir.h"
#include "gti/source_graph.h"
#include <algorithm>

namespace lang {
namespace {
constexpr unsigned maxKeyBytes = 32 * 1024, maxNodes = 64, maxRows = 8192,
                   maxBytes = 2 << 20;
bool plainScalar(const SemanticType &type) {
  return isPassiveScalarValueType(type) && type == SemanticType(type.kind);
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

// Project the result of ordinary lowering. Only leaf inputs are rebound through
// current expression checking. Interior instructions come from HIR, including
// their operand order, result type and operation. Unsupported proof data
// misses.
std::optional<unsigned> captureValue(CheckedReturnBody &body,
                                     const FunctionInfo &function,
                                     const SemanticModel &model,
                                     const HirBody &hir, const HirValue *value,
                                     unsigned depth) {
  if (!value || !value->source || depth > 16 || body.nodes.size() >= maxNodes ||
      !plainScalar(value->info.type) || model.findOperator(*value->source) ||
      model.findContextualConversion(*value->source))
    return {};
  const auto &v = *value;
  CheckedBodyNode node{.source = v.source,
                       .kind = v.kind,
                       .type = v.info.type,
                       .operation = v.operation};
  if (v.kind == HirValueKind::Literal && exprAs<LiteralExpr>(v.source)) {
    node.parameter = CheckedBodyNode::literalInput;
  } else if (v.kind == HirValueKind::MemberAccess ||
             v.kind == HirValueKind::Variable) {
    const HirValue *owner = value;
    if (v.kind == HirValueKind::MemberAccess) {
      if (!exprAs<Get>(v.source) || v.operands.size() != 1)
        return {};
      owner = hir.findValue(v.operands.front());
    }
    if (!owner || !owner->source)
      return {};
    if (owner->kind == HirValueKind::This && exprAs<This>(owner->source)) {
      if (!function.ownerClass || v.kind != HirValueKind::MemberAccess)
        return {};
      node.parameter = CheckedBodyNode::receiverInput;
    } else {
      if (owner->kind != HirValueKind::Variable ||
          !exprAs<Variable>(owner->source))
        return {};
      const auto &params = function.declaration->parameters();
      for (std::size_t i = 0; i < params.size(); ++i) {
        const auto *bound = model.findBinding(params[i]);
        if (bound && bound->symbol && bound->symbol == owner->symbol) {
          node.parameter = i;
          break;
        }
      }
      if (!node.parameter)
        return {};
    }
  } else {
    if (v.info != ExpressionInfo{.type = v.info.type,
                                 .traits = semanticTraits(v.info.type)} ||
        v.symbol || v.ownership || v.place || v.constant || v.receiver ||
        v.callPlan || v.functionTarget || v.intrinsic != IntrinsicKind::None ||
        !v.sequencedInputs.empty() || !v.definedFailure.empty())
      return {};
    // These executable operations depend only on scalar operands. In
    // particular an integer operation with a failure origin is never elided.
    switch (v.kind) {
    case HirValueKind::Binary:
      if (!exprAs<Binary>(v.source) || !v.operation || v.operands.size() != 2)
        return {};
      switch (*v.operation) {
      case TokenKind::PLUS:
      case TokenKind::MINUS:
      case TokenKind::STAR:
      case TokenKind::SLASH:
      case TokenKind::LESS:
      case TokenKind::LESS_EQUAL:
      case TokenKind::GREATER:
      case TokenKind::GREATER_EQUAL:
      case TokenKind::EQUAL_EQUAL:
      case TokenKind::BANG_EQUAL:
        break;
      default:
        return {};
      }
      break;
    case HirValueKind::Logical:
      if (!exprAs<Logical>(v.source) || v.operands.size() != 2)
        return {};
      break;
    case HirValueKind::Conditional:
      if (!exprAs<ConditionalExpr>(v.source) || v.operands.size() != 3)
        return {};
      break;
    default:
      return {};
    }
    for (auto child : v.operands) {
      const auto slot = captureValue(body, function, model, hir,
                                     hir.findValue(child), depth + 1);
      if (!slot)
        return {};
      node.operands.push_back(*slot);
    }
  }
  if (body.nodes.size() >= maxNodes)
    return {};
  body.nodes.push_back(std::move(node));
  return body.nodes.size() - 1;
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
  signature += c->declaration->name().source.text();
  signature += '\0';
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

std::optional<std::string> declarationInput(const FunctionInfo &function,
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
    signature += parameter.name.lexeme;
    signature.push_back(0);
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
  integer(signature, function.returnType.kind);
  return signature;
}
std::string declarationPrefix(const FunctionInfo &function) {
  std::string prefix(function.declaration->name().source.text());
  prefix.push_back(0);
  prefix += function.qualifiedName;
  prefix.push_back(0);
  return prefix;
}
std::string queryInput(std::string prefix, const std::string &signature,
                       const CompiledBodySourceIndex &index) {
  integer(prefix, static_cast<unsigned>(signature.size()));
  prefix += signature;
  prefix += index.identity;
  return prefix;
}
// The persisted edges refer to earlier nodes in this body. Verify their
// source relationships before either compiler phase can consume the row.
bool matchesSource(const CheckedBodyNode &node,
                   const std::vector<CheckedBodyNode> &earlier,
                   const FunctionDecl &declaration) {
  const auto inputs = [&](std::initializer_list<const Expr *> expected) {
    return std::ranges::equal(node.operands, expected, std::equal_to<>{},
                              [&](unsigned i) { return earlier[i].source; });
  };
  if (node.parameter) {
    if (!node.operands.empty())
      return false;
    if (*node.parameter == CheckedBodyNode::literalInput)
      return node.kind == HirValueKind::Literal && !node.operation &&
             exprAs<LiteralExpr>(node.source);
    const Expr *owner = node.source;
    if (node.kind == HirValueKind::MemberAccess) {
      const auto *member = exprAs<Get>(owner);
      if (!member || node.operation != member->access().kind)
        return false;
      owner = member->object().get();
    } else if (node.kind != HirValueKind::Variable || node.operation) {
      return false;
    }
    if (*node.parameter == CheckedBodyNode::receiverInput)
      return node.kind == HirValueKind::MemberAccess && exprAs<This>(owner);
    const auto *variable = exprAs<Variable>(owner);
    return *node.parameter < declaration.parameters().size() && variable &&
           declaration.parameters()[*node.parameter].name.lexeme ==
               variable->name().lexeme;
  }
  if (const auto *expr = exprAs<Binary>(node.source))
    return node.kind == HirValueKind::Binary &&
           node.operation == expr->oper().kind &&
           inputs({expr->left().get(), expr->right().get()});
  if (const auto *expr = exprAs<Logical>(node.source))
    return node.kind == HirValueKind::Logical &&
           node.operation == expr->oper().kind &&
           inputs({expr->left().get(), expr->right().get()});
  if (const auto *expr = exprAs<ConditionalExpr>(node.source))
    return node.kind == HirValueKind::Conditional && !node.operation &&
           inputs({expr->condition().get(), expr->thenExpression().get(),
                   expr->elseExpression().get()});
  return false;
}
std::optional<CheckedReturnBody> projectReturnBody(const FunctionInfo &function,
                                                   const SemanticModel &model,
                                                   const HirBody &hir) {
  const auto *decl = function.declaration;
  const auto &statements = decl->body()->statements();
  const auto *ret = stmtAs<ReturnStmt>(statements.back().get());
  if (!ret || !ret->value())
    return {};
  CheckedReturnBody result{.statement = ret};
  for (std::size_t i = 0; i + 1 < statements.size(); ++i) {
    const auto *guard = stmtAs<IfStmt>(statements[i].get());
    if (!guard || guard->isConstexpr() || guard->initializer() ||
        guard->elseBranch())
      return {};
    const auto *taken = stmtAs<ReturnStmt>(guard->thenBranch().get());
    if (!taken || !taken->value())
      return {};
    auto end = captureValue(result, function, model, hir,
                            hir.valueForSource(*taken->value()), 0);
    if (!end || result.nodes[*end].type != function.returnType)
      return {};
    result.guards.push_back({guard, taken, *end});
  }
  if (!captureValue(result, function, model, hir,
                    hir.valueForSource(*ret->value()), 0) ||
      result.nodes.back().type != function.returnType)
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
  if (!savedNames.contains(function.qualifiedName))
    return {};
  if (!function.declaration)
    return {};
  auto prefix = declarationPrefix(function);
  auto first = previous.lower_bound(prefix);
  if (first == previous.end() || !first->first.starts_with(prefix))
    return {};
  auto signature = declarationInput(function, model);
  if (!signature)
    return {};
  const auto &block = *function.declaration->body();
  auto index = indexCompiledBodySources(block);
  if (!index)
    return {};
  auto identity = queryInput(std::move(prefix), *signature, *index);
  const auto found = previous.find(identity);
  if (found == previous.end())
    return {};
  const auto *ret = stmtAs<ReturnStmt>(block.statements().back().get());
  if (!ret || !ret->value())
    return {};
  CheckedReturnBody body{.statement = ret};
  std::string_view bytes = found->second;
  for (std::size_t i = 0; i + 1 < block.statements().size(); ++i) {
    const auto *branch = stmtAs<IfStmt>(block.statements()[i].get());
    const auto *taken =
        branch ? stmtAs<ReturnStmt>(branch->thenBranch().get()) : nullptr;
    const auto last = readInteger(bytes);
    if (!taken || !taken->value() || branch->initializer() ||
        branch->isConstexpr() || branch->elseBranch() || !last ||
        *last >= maxNodes ||
        (!body.guards.empty() && body.guards.back().lastNode >= *last))
      return {};
    body.guards.push_back({branch, taken, *last});
  }
  while (!bytes.empty()) {
    if (body.nodes.size() == maxNodes || bytes.size() < 12)
      return {};
    const auto ordinal = *readInteger(bytes);
    if (ordinal >= index->expressions.size())
      return {};
    const auto kind =
        static_cast<HirValueKind>(static_cast<unsigned char>(bytes[0]));
    const unsigned storedType = static_cast<unsigned char>(bytes[1]);
    if (storedType > SemanticType::FunctionSignature)
      return {};
    const auto type = static_cast<SemanticType::Kind>(storedType);
    bytes.remove_prefix(2);
    const unsigned operation = *readInteger(bytes);
    const unsigned binding = static_cast<unsigned char>(bytes[0]);
    const unsigned count = static_cast<unsigned char>(bytes[1]);
    bytes.remove_prefix(2);
    if (operation > 1 + static_cast<unsigned>(TokenKind::END_OF_FILE) ||
        count > bytes.size() || binding > CheckedBodyNode::literalInput + 1 ||
        !plainScalar(SemanticType(type)))
      return {};
    CheckedBodyNode node{
        .source = index->expressions[ordinal],
        .kind = kind,
        .type = SemanticType(type),
        .operation = operation
                         ? std::optional(static_cast<TokenKind>(operation - 1))
                         : std::nullopt,
        .parameter = binding ? std::optional(binding - 1) : std::nullopt};
    for (unsigned i = 0; i < count; ++i) {
      const unsigned input = static_cast<unsigned char>(bytes[i]);
      if (input >= body.nodes.size())
        return {};
      node.operands.push_back(input);
    }
    if (!matchesSource(node, body.nodes, *function.declaration))
      return {};
    body.nodes.push_back(std::move(node));
    bytes.remove_prefix(count);
  }
  if (body.nodes.empty() || body.nodes.back().source != ret->value().get() ||
      body.nodes.back().type != function.returnType)
    return {};
  for (const auto &guard : body.guards)
    if (guard.lastNode + 1 >= body.nodes.size() ||
        body.nodes[guard.lastNode].source != guard.taken->value().get() ||
        body.nodes[guard.lastNode].type != function.returnType)
      return {};
  body.diskKey = std::move(identity);
  return body;
}

std::optional<CheckedReturnBody>
CheckedBodyCache::lookupForLowering(const FunctionInfo &function,
                                    const SemanticModel &model) {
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
  keep(body->diskKey, previous.at(body->diskKey));
  return body;
}

void CheckedBodyCache::capture(const FunctionInfo &function,
                               const SemanticModel &model, const HirBody &hir) {
  if (used.size() >= maxRows)
    return;
  const auto signature = declarationInput(function, model);
  if (!signature)
    return;
  auto body = projectReturnBody(function, model, hir);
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
  const auto index = indexCompiledBodySources(*function.declaration->body());
  if (!index)
    return;
  auto identity = queryInput(declarationPrefix(function), *signature, *index);
  if (identity.size() > maxKeyBytes)
    return;
  std::string recipe;
  for (const auto &guard : body->guards)
    integer(recipe, guard.lastNode);
  for (unsigned i = 0; i < body->nodes.size(); ++i) {
    const auto &n = body->nodes[i];
    const auto source = std::ranges::find(index->expressions, n.source);
    if (source == index->expressions.end())
      return;
    integer(recipe, static_cast<unsigned>(source - index->expressions.begin()));
    nodeRecord(recipe, n.kind, n.type.kind, n.operation, n.parameter,
               n.operands);
  }
  keep(std::move(identity), std::move(recipe));
}

std::uint32_t CheckedBodyCache::traitIdentity(const SemanticTypeTraits &t) {
  // Ownership, destruction and relocation are distinct from pass-by-value
  // spelling. Losing a capability on a concrete type invalidates the row.
  return (static_cast<unsigned>(t.ownership) << 24) |
         (static_cast<unsigned>(t.drop) << 16) |
         (static_cast<unsigned>(t.relocation) << 8) |
         (static_cast<unsigned>(t.copyable) << 6) |
         (static_cast<unsigned>(t.movable) << 5) |
         (static_cast<unsigned>(t.copyAssignable) << 4) |
         (static_cast<unsigned>(t.moveAssignable) << 3) |
         (static_cast<unsigned>(t.containsBorrowedState) << 2) |
         (static_cast<unsigned>(t.transferCapable) << 1) |
         static_cast<unsigned>(t.shareCapable);
}

void CheckedBodyCache::bindSources(const SourceGraph &graph) {
  units.clear();
  for (const auto &unit : graph.sourceUnits())
    if (unit.sourceDigest && unit.syntaxDigest)
      units.emplace(unit.path.string(),
                    UnitIdentity{unit.sourceDigest, unit.syntaxDigest,
                                 graph.isCompilerTrusted(unit.id)});
}

const Get *CheckedBodyCache::instanceFieldSource(const FunctionInfo &f) {
  auto *d = f.declaration;
  if (!f.ownerClass || !d || d != f.bodyDeclaration() || !d->body() ||
      !d->parameters().empty() || !f.genericParameters.empty() ||
      f.staticMember || f.virtualMethod || f.overrideMethod ||
      f.proceduralOnly || f.intrinsic != IntrinsicKind::None ||
      f.tracksCaller || f.macroExpansion || d->isConsteval() ||
      d->receiverMutability() == ReceiverMutability::Consuming ||
      d->body()->statements().size() != 1)
    return nullptr;
  auto *ret = stmtAs<ReturnStmt>(d->body()->statements().front().get());
  auto *get = ret && ret->value() ? exprAs<Get>(ret->value().get()) : nullptr;
  return get && get->access().kind == TokenKind::DOT &&
                 exprAs<This>(get->object().get()) && !get->name().generated &&
                 !get->name().expansion
             ? get
             : nullptr;
}

std::optional<CheckedInstanceField> CheckedBodyCache::instanceField(
    const FunctionInfo &f, const SemanticModel &model,
    const SemanticType &receiver, bool restoring) const {
  const auto *get = instanceFieldSource(f);
  if (!get || receiver.kind != SemanticType::Class ||
      receiver.classId != f.ownerClass ||
      (restoring && !savedNames.contains(f.qualifiedName)))
    return {};
  auto *owner = model.findClassType(receiver.classId);
  if (!owner || !owner->declaration || owner->genericParameters.empty() ||
      !owner->bases.empty() || !owner->declaration->attributes().empty() ||
      owner->compilerCapability != CompilerCapabilityTypeKind::None ||
      (owner->kind != ClassKind::Class && owner->kind != ClassKind::Struct) ||
      owner->genericParameters.size() != receiver.arguments.size() ||
      !receiver.valueArguments.empty())
    return {};
  const auto &name = f.declaration->name();
  auto unit = units.find(name.source.text());
  if (unit == units.end() || !unit->second.trusted || name.generated ||
      name.expansion)
    return {};
  std::string key = "instance-projection-v1/" + declarationPrefix(f);
  // Names and source identities survive process exit. A changed argument
  // declaration invalidates its instance even if numeric compiler IDs match.
  const auto scalar = [&](std::uint64_t value) {
    integer(key, static_cast<unsigned>(value));
    integer(key, static_cast<unsigned>(value >> 32));
  };
  auto source = [&](const Token &t) {
    auto i = units.find(t.source.text());
    if (i == units.end() || t.generated || t.expansion)
      return false;
    key += t.source.text();
    key.push_back(0);
    scalar(i->second.source);
    scalar(i->second.syntax);
    scalar(t.position);
    return true;
  };
  auto typeKey = [&](const auto &self, const SemanticType &type,
                     unsigned depth) -> bool {
    if (depth > 16 || key.size() > maxKeyBytes)
      return false;
    integer(key, type.kind);
    if (plainScalar(type) || type == SemanticType::Void)
      return true;
    if (type.kind == SemanticType::RawPointer && type.arguments.size() == 1 &&
        type == SemanticType::rawPointerTo(type.arguments.front(),
                                           type.pointerAccess)) {
      integer(key, static_cast<unsigned>(type.pointerAccess));
      return self(self, type.arguments.front(), depth + 1);
    }
    if (type.kind == SemanticType::Class &&
        type == SemanticType::classType(type.classId, type.arguments,
                                        type.valueArguments)) {
      auto *cls = model.findClassType(type.classId);
      if (!cls || !cls->declaration || !source(cls->declaration->name()))
        return false;
    } else if (type.kind == SemanticType::Enum &&
               type == SemanticType::enumType(type.enumId, type.arguments,
                                              type.valueArguments)) {
      auto *e = model.findEnumType(type.enumId);
      if (!e || !e->declaration || !source(e->declaration->name()))
        return false;
    } else
      return false;
    integer(key, type.arguments.size());
    for (const auto &arg : type.arguments)
      if (!self(self, arg, depth + 1))
        return false;
    integer(key, type.valueArguments.size());
    for (const auto &arg : type.valueArguments) {
      if (arg.kind != CompileTimeValue::UInt64 || arg.expression)
        return false;
      scalar(arg.value);
    }
    return true;
  };
  if (!source(name) || !typeKey(typeKey, receiver, 0))
    return {};
  GenericSubstitution sub;
  for (std::size_t i = 0; i < receiver.arguments.size(); ++i) {
    const auto &p = owner->genericParameters[i];
    if (p.pack || p.value || !p.typeArgumentPath.empty())
      return {};
    sub.types.emplace(p.id, receiver.arguments[i]);
  }
  for (const auto &field : owner->fields) {
    const auto *d = field.declaration;
    if (!d || d->name().lexeme != get->name().lexeme)
      continue;
    auto b = model.findBinding(*d);
    if (!b || !b->symbol || !source(d->name()))
      return {};
    auto type = substituteSemanticType(field.type, sub, &model);
    if ((!plainScalar(type) && type.kind != SemanticType::RawPointer) ||
        type != f.returnType || !typeKey(typeKey, type, 0) ||
        key.size() > maxKeyBytes)
      return {};
    auto *ret =
        stmtAs<ReturnStmt>(f.declaration->body()->statements().front().get());
    CheckedInstanceField result{.function = f.declaration,
                                .statement = ret,
                                .member = get,
                                .receiver = receiver,
                                .type = type,
                                .field = b->symbol,
                                .key = std::move(key)};
    const auto saved = previous.find(result.key);
    if (saved != previous.end() && saved->second.size() == 16) {
      std::string_view bytes = saved->second;
      InstanceProjectionProgram program{};
      for (auto &v : program.values) {
        v.kind =
            static_cast<HirValueKind>(static_cast<unsigned char>(bytes[0]));
        v.category =
            static_cast<ValueCategory>(static_cast<unsigned char>(bytes[1]));
        v.access =
            static_cast<AccessMode>(static_cast<unsigned char>(bytes[2]));
        bytes.remove_prefix(3);
        v.traits = *readInteger(bytes);
      }
      program.fieldInput = static_cast<unsigned char>(bytes[0]);
      program.returnedValue = static_cast<unsigned char>(bytes[1]);
      const bool places =
          std::ranges::all_of(program.values, [](const auto &v) {
            return v.category == ValueCategory::Place &&
                   (v.access == AccessMode::Mutable ||
                    v.access == AccessMode::ReadOnly);
          });
      if (places && program.values.front().kind == HirValueKind::This &&
          program.values.back().kind == HirValueKind::MemberAccess &&
          program.fieldInput == 0 && program.returnedValue == 1)
        result.program = program;
    }
    if (restoring && !result.program)
      return {};
    return result;
  }
  return {};
}

namespace {
bool projectionFacts(const CheckedInstanceField &r,
                     const SemanticModel &model) {
  const Expr &owner = *r.member->object(), &field = *r.member;
  const auto *oi = model.findExpression(owner),
             *fi = model.findExpression(field);
  const auto *op = model.findPlace(owner), *fp = model.findPlace(field);
  const auto *event = model.findOwnershipEvent(field);
  return oi && fi && oi->type == r.receiver && fi->type == r.type &&
         oi->category == ValueCategory::Place &&
         fi->category == ValueCategory::Place &&
         oi->updateArithmeticType == UpdateArithmeticDomain{} &&
         fi->updateArithmeticType == UpdateArithmeticDomain{} &&
         !model.findResolvedSymbol(owner) &&
         model.findResolvedSymbol(field) == r.field && op && op->receiver &&
         !op->root && op->projections.empty() &&
         op->domain == PlaceDomain{.snapshot = model.placeSnapshot()} && fp &&
         fp->domain == op->domain && fp->receiver && !fp->root &&
         fp->projections ==
             std::vector<PlaceProjection>{
                 {.kind = PlaceProjectionKind::Field, .field = r.field}} &&
         !model.findOwnershipEvent(owner) && event &&
         event->kind == OwnershipEventKind::Read && event->place == *fp &&
         event->before == OwnershipStateSet::Available &&
         event->after == OwnershipStateSet::Available && event->reachable &&
         !model.findConstant(owner) && !model.findConstant(field) &&
         !model.findContextualConversion(field) && !model.findOperator(field) &&
         model.unsafeOperation(field) == UnsafeOperationKind::None;
}
} // namespace

bool CheckedBodyCache::matchesInstanceField(const CheckedInstanceField &r,
                                            const SemanticModel &model) const {
  if (!r.program || !projectionFacts(r, model))
    return false;
  const std::array<const Expr *, 2> sources{
      r.member->object().get(), static_cast<const Expr *>(r.member)};
  for (unsigned i = 0; i < sources.size(); ++i) {
    auto *info = model.findExpression(*sources[i]);
    const auto &v = r.program->values[i];
    if (info->category != v.category || info->access != v.access ||
        traitIdentity(info->traits) != v.traits)
      return false;
  }
  return true;
}

void CheckedBodyCache::captureInstanceField(const CheckedInstanceField &r,
                                            const SemanticModel &model,
                                            const HirBody &body) {
  if (!model.isCompleteProjectionDelta(*r.function, *r.statement, *r.member))
    return;
  if (body.values.size() != 2 || body.statements.size() != 1 ||
      body.roots.size() != 1 || !body.bindings.empty() ||
      !body.dropObligations.empty() || !body.directInitializations.empty() ||
      !body.contextualConstructions.empty() ||
      !body.emptyReturnConstructions.empty() ||
      !body.immediateVoidCompletions.empty() || !body.sourceAliases.empty() ||
      !projectionFacts(r, model))
    return;
  const auto &owner = body.values[0], &field = body.values[1];
  const auto &ret = body.statements[0];
  if (owner.kind != HirValueKind::This ||
      owner.source != r.member->object().get() || owner.symbol ||
      !owner.operands.empty() || field.kind != HirValueKind::MemberAccess ||
      field.symbol != r.field || field.source != r.member ||
      field.operands != std::vector<HirValueId>{owner.id} ||
      field.operation != TokenKind::DOT ||
      ret.kind != HirStatementKind::Return || ret.source != r.statement ||
      ret.value != field.id || body.roots.front() != ret.id)
    return;
  std::string bytes;
  for (auto *v : {&owner, &field}) {
    if (v->info != *model.findExpression(*v->source) ||
        v->unsafeOperation != UnsafeOperationKind::None ||
        v->intrinsic != IntrinsicKind::None || v->receiver || v->constant ||
        !v->definedFailure.empty() || v->borrowDependencies ||
        v->dropObligation || !v->sequencedInputs.empty() || v->callPlan ||
        v->functionTarget || v->regionBody || !v->defaultArguments.empty() ||
        !v->parameterTypes.empty() || v->literal ||
        v->programConstantSubstitution || v->intrinsicCallContractProof ||
        v->objectLayoutType || v->neverReturns ||
        v->noNormalBorrowResultProof || v->tracksCaller || v->callerLocation ||
        v->callerLocationProof || v->sourceLocation ||
        v->synchronization != SynchronizationOperation{} ||
        v->borrowOrigin != BorrowOriginKind::None || v->borrowPlace ||
        !v->borrowArguments.empty() || !v->borrowFields.empty() ||
        !v->captureBorrowDependencies.empty() || v->storedReferenceAccess ||
        v->retainedReceiverProjection || v->retainedReceiverOwner ||
        v->propagation)
      return;
    bytes.push_back(static_cast<char>(v->kind));
    bytes.push_back(static_cast<char>(v->info.category));
    bytes.push_back(static_cast<char>(v->info.access));
    integer(bytes, traitIdentity(v->info.traits));
  }
  bytes.push_back(0); // source-relative input of the field instruction
  bytes.push_back(1); // source-relative input of the return instruction
  keep(r.key, std::move(bytes));
}
void CheckedBodyCache::keepInstanceField(const CheckedInstanceField &r) {
  keep(r.key, previous.at(r.key));
}

void CheckedBodyCache::keep(std::string identity, std::string recipe) {
  if (used.size() >= maxRows)
    return;
  const auto cost = 8 + identity.size() + recipe.size();
  if (cost <= maxBytes - usedBytes &&
      used.emplace(std::move(identity), std::move(recipe)).second)
    usedBytes += cost;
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
    if (!k || !v || k > maxKeyBytes || v > 4096 || k + v > data.size() ||
        !rows.emplace(std::string(data.substr(0, k)),
                      std::string(data.substr(k, v)))
             .second)
      return;
    data.remove_prefix(k + v);
  }
  std::unordered_set<std::string> names;
  for (const auto &[key, value] : rows) {
    const auto pathEnd = key.find(char{});
    if (pathEnd == std::string::npos)
      return;
    const auto nameEnd = key.find(char{}, pathEnd + 1);
    if (nameEnd == std::string::npos || nameEnd == pathEnd + 1)
      return;
    names.insert(key.substr(pathEnd + 1, nameEnd - pathEnd - 1));
  }
  previous = std::move(rows);
  savedNames = std::move(names);
}
} // namespace lang
