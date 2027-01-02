#include "mir_borrow_audit_diagnostics.h"

#include "diagnostic_registry.h"
#include "gti/ast.h"
#include "mir_borrow_audits.h"
#include "mir_carrier_flow.h"

#include <algorithm>
#include <optional>

namespace lang {
namespace {

struct BodySource {
  const HirBody *body = nullptr;
  std::optional<SourceSpan> declaration;
  bool async = false;
};

BodySource hirBody(const HirProgram &hir, MirBodyAddress address) {
  const auto statement = [](const Stmt *source) -> std::optional<SourceSpan> {
    if (source != nullptr && source->extent())
      return *source->extent();
    return std::nullopt;
  };
  switch (address.kind) {
  case MirBodyKind::Function:
    for (const auto &instance : hir.functionInstances())
      if (instance.id == address.owner)
        return {&instance.body, statement(instance.source), instance.async};
    break;
  case MirBodyKind::Constructor:
    for (const auto &instance : hir.constructorInstances())
      if (instance.id == address.owner)
        return {&instance.body, statement(instance.source)};
    break;
  case MirBodyKind::Destructor:
    for (const auto &instance : hir.destructorInstances())
      if (instance.id == address.owner)
        return {&instance.body, statement(instance.source)};
    break;
  case MirBodyKind::Lambda:
    for (const auto &instance : hir.lambdaInstances())
      if (instance.id == address.owner) {
        std::optional<SourceSpan> span;
        if (instance.source != nullptr)
          if (const Token token = expressionAnchorToken(*instance.source);
              !token.lexeme.empty())
            span = tokenSpan(token);
        return {&instance.body, span, instance.async};
      }
    break;
  default:
    break;
  }
  return {};
}

std::optional<SourceSpan> valueSpan(const HirBody &body, HirValueId id) {
  const HirValue *value = id == 0 ? nullptr : body.findValue(id);
  while (value != nullptr && value->source == nullptr &&
         value->operands.size() == 1)
    value = body.findValue(value->operands.front());
  if (value != nullptr && value->source != nullptr)
    if (const Token token = expressionAnchorToken(*value->source);
        !token.lexeme.empty())
      return tokenSpan(token);
  return std::nullopt;
}

std::optional<SourceSpan> statementSpan(const HirBody &body,
                                        HirStatementId id) {
  const HirStatement *statement = id == 0 ? nullptr : body.findStatement(id);
  if (statement != nullptr && statement->source != nullptr &&
      statement->source->extent())
    return *statement->source->extent();
  return std::nullopt;
}

// The instruction's own expression, its call site, the local a scope-exit
// drop destroys, its statement, then (for an expanded pack element with no
// expression) the next source-bearing instruction, then the body itself.
std::optional<SourceSpan> findingSpan(const HirProgram &hir,
                                      const MirBorrowAuditFinding &finding) {
  const BodySource source = hirBody(hir, finding.body);
  if (source.body == nullptr)
    return std::nullopt;
  const HirBody &body = *source.body;
  for (const HirValueId id : {finding.hirValue, finding.callSite})
    if (auto span = valueSpan(body, id))
      return span;
  for (const HirBinding &binding : body.bindings)
    if (finding.binding != 0 && binding.id == finding.binding &&
        binding.variable != nullptr)
      return tokenSpan(binding.variable->name());
  if (auto span = statementSpan(body, finding.hirStatement))
    return span;
  for (const HirValueId id : finding.following)
    if (auto span = valueSpan(body, id))
      return span;
  for (const HirStatementId id : finding.followingStatements)
    if (auto span = statementSpan(body, id))
      return span;
  return source.declaration;
}

std::optional<SourceSpan> loanOrigin(const MirProgram &program,
                                     const HirProgram &hir,
                                     MirBodyAddress address, MirLoanId id) {
  const MirBody *lowered = findMirBody(program, address);
  const MirLoan *loan = lowered ? lowered->findLoan(id) : nullptr;
  const BodySource source = hirBody(hir, address);
  if (loan == nullptr || source.body == nullptr)
    return std::nullopt;
  return valueSpan(*source.body, loan->producedBy);
}

void addRelated(Diagnostic &diagnostic, std::optional<SourceSpan> span,
                const char *message) {
  if (!span)
    return;
  const bool duplicate = std::any_of(
      diagnostic.related.begin(), diagnostic.related.end(),
      [&](const RelatedDiagnostic &existing) {
        return existing.message == message && existing.span == *span;
      });
  if (!duplicate)
    diagnostic.related.push_back({*span, message});
}

void addUnique(std::vector<Diagnostic> &diagnostics, Diagnostic diagnostic) {
  if (std::none_of(diagnostics.begin(), diagnostics.end(),
                   [&](const Diagnostic &existing) {
                     return existing.primary == diagnostic.primary &&
                            existing.message == diagnostic.message;
                   }))
    diagnostics.push_back(std::move(diagnostic));
}

} // namespace

std::vector<Diagnostic>
mirRawAuditDiagnostics(const MirProgram &program, const HirProgram &hir,
                       const std::string &fallbackSource) {
  std::vector<Diagnostic> diagnostics;
  for (const auto &finding : auditMirRawAccesses(program)) {
    Diagnostic diagnostic = makeDiagnostic(
        DiagnosticId::RawAuditPotential,
        findingSpan(hir, finding).value_or(SourceSpan{fallbackSource, 0, 0, 1}),
        {"Raw access may overlap a live incompatible checked borrow."});
    for (const auto loan : finding.loans)
      addRelated(diagnostic, loanOrigin(program, hir, finding.body, loan),
                 "Retained borrow originates here.");
    diagnostic.hints.emplace_back(
        "Finish using the borrowed value before accessing its storage through "
        "a raw pointer, or form the borrow after the raw access.");
    addUnique(diagnostics, std::move(diagnostic));
  }
  return diagnostics;
}

std::vector<Diagnostic>
mirPersistentStorageDiagnostics(const MirProgram &program,
                                const HirProgram &hir,
                                const std::string &fallbackSource,
                                std::vector<MirBodyAddress> &packageSources) {
  std::vector<Diagnostic> diagnostics;
  bool covered = true;
  for (const auto &finding : auditMirPersistentStorageBorrows(program)) {
    covered &= finding.packageCandidateCoverageComplete &&
               !finding.packageSourceCandidates.empty();
    if (covered)
      packageSources.insert(packageSources.end(),
                            finding.packageSourceCandidates.begin(),
                            finding.packageSourceCandidates.end());
    const bool unknown = finding.unknownEffects && !finding.accessBody;
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2045", DiagnosticPhase::Semantics,
        findingSpan(hir, finding).value_or(SourceSpan{fallbackSource, 0, 0, 1}),
        unknown ? "This call has unresolved GTI storage effects while a "
                  "borrow of persistent storage is live."
                : "This call accesses persistent storage through an "
                  "overlapping path while a conflicting borrow is live.");
    if (!finding.context.empty())
      diagnostic.related.push_back({diagnostic.primary, finding.context});
    if (finding.accessBody)
      if (const MirBody *body = findMirBody(program, *finding.accessBody)) {
        MirBorrowAuditFinding access{.body = *finding.accessBody,
                                     .block = finding.accessBlock,
                                     .instruction = finding.accessInstruction};
        attachMirFindingSource(*body, access);
        addRelated(diagnostic, findingSpan(hir, access),
                   "The conflicting transitive storage access occurs here.");
      }
    for (const auto loan : finding.loans)
      addRelated(diagnostic, loanOrigin(program, hir, finding.body, loan),
                 "The protected borrow originates here.");
    diagnostic.hints.emplace_back(
        "End the borrow of persistent storage before this call, or avoid "
        "accessing the same storage inside the call.");
    addUnique(diagnostics, std::move(diagnostic));
  }
  if (!covered)
    packageSources.clear();
  return diagnostics;
}

// Whether `type` is a task group: the class that holds the compiler's group
// token (AsyncTaskGroup) as its own field (async slice 3).
static bool isTaskGroupClass(const MirProgram &program,
                             const SemanticType &type) {
  const MirClassInstance *owner =
      findMirClassByType(program, type, MirClassTypeMatch::First);
  if (owner == nullptr)
    return false;
  return std::any_of(owner->declaredFields.begin(), owner->declaredFields.end(),
                     [&](const auto &field) {
                       const MirClassInstance *token = findMirClassByType(
                           program, field.type, MirClassTypeMatch::First);
                       return token != nullptr &&
                              token->compilerCapability ==
                                  CompilerCapabilityTypeKind::AsyncTaskGroup;
                     });
}

std::vector<Diagnostic>
mirTaskConsumptionDiagnostics(const MirProgram &program, const HirProgram &hir,
                              const std::string &fallbackSource) {
  std::vector<Diagnostic> diagnostics;
  for (const auto &finding : auditMirTaskConsumption(program)) {
    const BodySource source = hirBody(hir, finding.body);
    const HirValue *exit = source.body == nullptr || finding.exitValue == 0
                               ? nullptr
                               : source.body->findValue(finding.exitValue);
    std::optional<SourceSpan> created =
        source.body == nullptr ? std::nullopt
                               : valueSpan(*source.body, finding.taskOrigin);
    if (!created && source.body != nullptr)
      for (const HirBinding &binding : source.body->bindings)
        if (finding.taskBinding != 0 && binding.id == finding.taskBinding &&
            binding.variable != nullptr)
          created = tokenSpan(binding.variable->name());
    const std::optional<SourceSpan> destroyed = findingSpan(hir, finding);
    const SourceSpan fallback{fallbackSource, 0, 0, 1};
    if (exit != nullptr && exit->kind == HirValueKind::Propagation) {
      Diagnostic diagnostic = makeDiagnostic(
          DiagnosticId::TaskOwnedAtPropagation,
          valueSpan(*source.body, exit->id)
              .value_or(destroyed.value_or(created.value_or(fallback))),
          {});
      addRelated(diagnostic, created, "The task is created here.");
      // An async function's `?` exit cancels and waits for each task a local
      // binding definitely owns; name why this one is not such a task.
      const HirBinding *binding = nullptr;
      for (const HirBinding &candidate : source.body->bindings)
        if (finding.taskBinding != 0 && candidate.id == finding.taskBinding)
          binding = &candidate;
      const MirClassInstance *owner =
          binding == nullptr ? nullptr
                             : findMirClassByType(program, binding->info.type,
                                                  MirClassTypeMatch::First);
      const bool directTask =
          owner != nullptr &&
          (owner->compilerCapability == CompilerCapabilityTypeKind::AsyncTask ||
           isTaskGroupClass(program, binding->info.type));
      if (!source.async)
        diagnostic.hints.emplace_back(
            "A synchronous function cannot wait for a task; await it in an "
            "async function, or pass it to 'std::async::run', before this "
            "'?'.");
      else if (binding == nullptr)
        diagnostic.hints.emplace_back(
            "The exit waits only for tasks held in local bindings, not for a "
            "task this expression is still using; store the task in a local "
            "first, or await it before this expression.");
      else if (directTask)
        diagnostic.hints.emplace_back(
            "The task may already have been moved on another path, so the "
            "exit cannot wait for it; await or move it on every path before "
            "this '?'.");
      else
        diagnostic.hints.emplace_back(
            "The exit waits only for tasks held directly in local bindings; "
            "move the task out of the value that owns it into a local, or "
            "await it, before this '?'.");
      addUnique(diagnostics, std::move(diagnostic));
      continue;
    }
    // A consuming member owns its receiver like a by-value parameter: it
    // must finish the tasks the receiver's fields own before it returns.
    if (finding.taskReceiverClass) {
      std::optional<SourceSpan> field;
      for (const HirClassInstance &instance : hir.classInstances())
        if (instance.id == *finding.taskReceiverClass)
          for (const HirClassField &candidate : instance.fields)
            if (finding.taskReceiverField != 0 &&
                candidate.binding == finding.taskReceiverField &&
                candidate.declaration != nullptr)
              field = tokenSpan(candidate.declaration->name());
      std::optional<SourceSpan> path =
          exit == nullptr ? std::nullopt : valueSpan(*source.body, exit->id);
      if (!path && source.body != nullptr)
        path = statementSpan(*source.body, finding.exitStatement);
      Diagnostic diagnostic = makeDiagnostic(
          DiagnosticId::TaskNotConsumed,
          path.value_or(source.declaration.value_or(fallback)),
          {"This consuming member owns its receiver, which may still own a "
           "task when it returns; await the task, or move it to another "
           "owner, before then."});
      addRelated(diagnostic, field, "The receiver owns a task in this field.");
      diagnostic.hints.emplace_back(
          "A consuming ('&&') member takes its receiver as a by-value "
          "parameter takes its argument; move each task out of the receiver "
          "('std::move(this.field)') to a function that awaits it, or to "
          "'std::async::run'.");
      addUnique(diagnostics, std::move(diagnostic));
      continue;
    }
    // A non-consuming member called on a moved receiver destroys it when
    // the call ends.
    if (finding.taskReceiverCall) {
      Diagnostic diagnostic = makeDiagnostic(
          DiagnosticId::TaskNotConsumed, destroyed.value_or(fallback),
          {"This call destroys its moved receiver, which may still own a "
           "task; await the task, or move it to another owner, first."});
      addRelated(diagnostic, created, "The moved receiver is declared here.");
      diagnostic.hints.emplace_back(
          "Only a consuming ('&&') member takes ownership of a moved "
          "receiver; any other member only uses it, and the receiver is "
          "destroyed when the call ends.");
      addUnique(diagnostics, std::move(diagnostic));
      continue;
    }
    // A task group must finish the same way (async slice 3).
    bool group = false;
    if (source.body != nullptr)
      for (const HirBinding &binding : source.body->bindings)
        if (finding.taskBinding != 0 && binding.id == finding.taskBinding)
          group = isTaskGroupClass(program, binding.info.type);
    Diagnostic diagnostic = makeDiagnostic(
        DiagnosticId::TaskNotConsumed,
        created.value_or(destroyed.value_or(fallback)),
        {group ? "This task group may still be owned where its owner is "
                 "destroyed; await it, or move it to another owner, before "
                 "then."
               : "This task may still be owned where its owner is destroyed; "
                 "await it, or move it to another owner, before then."});
    // Name the exit this path takes, else where the owner is destroyed.
    std::optional<SourceSpan> path =
        exit == nullptr ? std::nullopt : valueSpan(*source.body, exit->id);
    if (!path && source.body != nullptr)
      path = statementSpan(*source.body, finding.exitStatement);
    if (!path && destroyed != created)
      path = destroyed;
    addRelated(diagnostic, path,
               group ? "On this path the group is still owned when its scope "
                       "ends."
                     : "On this path the task is still owned when its scope "
                       "ends.");
    diagnostic.hints.emplace_back(
        group ? "A group's running members are never discarded; to stop them "
                "early, request cancellation and wait for them with "
                "'await std::async::cancel(std::move(group))'."
              : "A running task is never discarded; to stop it early, request "
                "cancellation and wait for it with "
                "'await std::async::cancel(std::move(task))'.");
    addUnique(diagnostics, std::move(diagnostic));
  }
  return diagnostics;
}

std::vector<Diagnostic>
mirAwaitHoldDiagnostics(const MirProgram &program, const HirProgram &hir,
                        const SemanticModel &semantics,
                        const std::string &fallbackSource) {
  std::vector<Diagnostic> diagnostics;
  if (!semantics.hasNotAcrossAwaitClass())
    return diagnostics;
  const auto marked = [&](ClassId id) {
    const ClassTypeInfo *type = semantics.findClassType(id);
    return type != nullptr && type->notAcrossAwait;
  };
  for (const auto &finding : auditMirAwaitHolds(program, marked)) {
    const BodySource source = hirBody(hir, finding.body);
    if (source.body == nullptr)
      continue;
    // A `?` exit's generated await has no source of its own.
    HirValueId site = finding.hirValue;
    bool exitWait = false;
    for (const HirValue &value : source.body->values)
      if (value.propagation &&
          std::find(value.propagation->exitWaits.begin(),
                    value.propagation->exitWaits.end(),
                    finding.hirValue) != value.propagation->exitWaits.end()) {
        site = value.id;
        exitWait = true;
      }
    std::optional<SourceSpan> origin;
    std::string name;
    for (const HirBinding &binding : source.body->bindings) {
      if (finding.taskBinding == 0 || binding.id != finding.taskBinding)
        continue;
      const Token *token =
          binding.variable != nullptr    ? &binding.variable->name()
          : binding.parameter != nullptr ? &binding.parameter->name
                                         : binding.payloadPattern;
      // A desugared loop's hidden owner and cursor have no source name.
      if (token != nullptr && !token->generated) {
        origin = tokenSpan(*token);
        name = token->lexeme;
      }
    }
    const bool named = !name.empty();
    if (!origin)
      origin = valueSpan(*source.body, finding.taskOrigin);
    const ClassTypeInfo *type = semantics.findClassType(finding.heldClass);
    Diagnostic diagnostic = makeDiagnostic(
        DiagnosticId::HeldAcrossAwait,
        valueSpan(*source.body, site)
            .value_or(source.declaration.value_or(
                SourceSpan{fallbackSource, 0, 0, 1})),
        {exitWait ? "This '?' exit waits for unfinished tasks and"
                  : "This 'await'",
         named              ? "'" + name + "'"
         : finding.heldTask ? std::string("a task")
                            : std::string("a temporary value"),
         type == nullptr ? std::string("<unknown>") : type->qualifiedName});
    if (origin != diagnostic.primary)
      addRelated(diagnostic, origin,
                 named ? "The value is declared here."
                       : "The value is created here.");
    if (type != nullptr && type->declaration != nullptr)
      addRelated(diagnostic, tokenSpan(type->declaration->name()),
                 "This type is declared [[not_across_await]].");
    if (finding.body.kind == MirBodyKind::Function)
      for (const HirFunctionInstance &instance : hir.functionInstances())
        if (instance.id == finding.body.owner &&
            (!instance.typeArguments.empty() ||
             !instance.valueArguments.empty()))
          addRelated(diagnostic, instance.instantiationSite,
                     "This function is instantiated here.");
    diagnostic.hints.emplace_back(
        finding.heldTask
            ? "A finished task keeps its result until it is awaited, so a "
              "task cannot produce such a value; let the async function use "
              "the value itself and return something else."
        : exitWait
            ? "End the value's scope, or move it away, before this '?', or "
              "await the unfinished tasks first."
            : "End the value's scope in a block of its own, or move it to a "
              "function that destroys it, before the suspension.");
    addUnique(diagnostics, std::move(diagnostic));
  }
  return diagnostics;
}

} // namespace lang
