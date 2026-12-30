#include "verified_macro_unit.h"
#include "gti/mir_effects.h"
#include "gti/source_graph.h"
#include "gti/support.h"
#include "procedural_services.h"
#include "staged_mir_program.h"
#include <map>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <ranges>

namespace lang {
namespace {
std::atomic<ProceduralExecutor> forced{};
}
static std::atomic<const MacroProofAccess *> proofHost{};
const MacroProofAccess *macroProofAccess() {
  auto *host = proofHost.load();
  return host && host->enabled() ? host : nullptr;
}
void installProceduralExecutor(ProceduralExecutor executor,
                               const MacroProofAccess *host) {
  ProceduralExecutor empty = nullptr;
  if (!executor || !forced.compare_exchange_strong(empty, executor))
    throw std::logic_error("procedural executor already installed");
  proofHost.store(host);
}
ProceduralExecutor proceduralExecutor() { return forced.load(); }
const char *proceduralEngine() {
  return proceduralExecutor() ? "aot" : "interpreter";
}

namespace {
// Inventory, never permission to emit an arbitrary runtime call. These
// services have explicit handlers in the MIR interpreter. A new intrinsic
// defaults to interpreter-only until audited against the procedural profile.
bool hasProceduralService(IntrinsicKind kind) {
  if (syntaxIntrinsic(kind) || integerArithmeticIntrinsic(kind))
    return true;
  switch (kind) {
  case IntrinsicKind::AllocateUniqueOwner:
  case IntrinsicKind::ArrayRangeBegin:
  case IntrinsicKind::ArraySize:
  case IntrinsicKind::ConstantAllocate:
  case IntrinsicKind::ConstantConstructText:
  case IntrinsicKind::ConstantDestroyChars:
  case IntrinsicKind::ConstantEvaluation:
  case IntrinsicKind::ConstantRelease:
  case IntrinsicKind::DefaultTypeParameterConstruction:
  case IntrinsicKind::EraseReference:
  case IntrinsicKind::FailEmptyOwner:
  case IntrinsicKind::FailInactiveError:
  case IntrinsicKind::FailInactiveValue:
  case IntrinsicKind::Move:
  case IntrinsicKind::NumericAliasConversion:
  case IntrinsicKind::NumericTypeParameterConversion:
  case IntrinsicKind::ObjectAlignment:
  case IntrinsicKind::ObjectBorrowOwned:
  case IntrinsicKind::ObjectBorrowOwnedMut:
  case IntrinsicKind::ObjectConstruct:
  case IntrinsicKind::ObjectConstructOwned:
  case IntrinsicKind::ObjectDestroy:
  case IntrinsicKind::ObjectInitializeOwned:
  case IntrinsicKind::ObjectRelocate:
  case IntrinsicKind::ObjectRelocateOwned:
  case IntrinsicKind::ObjectRelocateRange:
  case IntrinsicKind::ObjectSize:
  case IntrinsicKind::ObjectTake:
  case IntrinsicKind::Panic:
  case IntrinsicKind::RawBorrow:
  case IntrinsicKind::RawBorrowMut:
  case IntrinsicKind::RestoreReference:
  case IntrinsicKind::StorageBoundsCheck:
  case IntrinsicKind::StringViewEmpty:
  case IntrinsicKind::StringViewSize:
  case IntrinsicKind::TextViewFromAddress:
  case IntrinsicKind::TextViewNarrow:
  case IntrinsicKind::UniqueOwnerBorrow:
  case IntrinsicKind::UniqueOwnerBorrowMut:
  case IntrinsicKind::UniqueOwnerIsNull:
  case IntrinsicKind::UniqueOwnerSwap:
    return true;
  default:
    return false;
  }
}
const char *restrictionName(VerifiedMacroUnit::Restriction reason) {
  using enum VerifiedMacroUnit::Restriction;
  switch (reason) {
  case UnavailableFunction:
    return "unavailable-function";
  case UnavailableConstructor:
    return "unavailable-constructor";
  case UnavailableDestructor:
    return "unavailable-destructor";
  case IndirectCall:
    return "indirect-call";
  case UnavailableLayout:
    return "unavailable-layout";
  case UnsupportedIntrinsic:
    return "unsupported-intrinsic";
  case RuntimeOperation:
    return "runtime-operation";
  }
  return "unknown";
}
} // namespace

std::unique_ptr<const VerifiedMacroUnit>
VerifiedMacroUnit::extract(const StagedMirInput &input,
                           HirFunctionInstanceId entry,
                           const SyntaxTypes &syntax, const QueryLayout &query,
                           std::string &programReference, bool &restored) {
  const auto &hir = input.hir;
  const auto &model = input.model;
  // This is the only constructor path. A caller cannot pair another
  // lowering's verified bodies with this unit's origins or layout requests.
  programReference.clear();
  restored = false;
  if (!hir.valid() || !query || !hir.analysisSeal().activeStatements.empty() ||
      entry != 1)
    return nullptr;
  auto verified = StagedMirProgram::prepare(input, &programReference);
  if (!verified)
    return nullptr;
  const PhaseTimeScope extractionScope("procedural-host-extract");
  restored = verified->restored_;
  const auto &program = verified->program();
  if (program.requiresNativeBorrowProof())
    return nullptr;
  const auto *fn = program.findFunctionInstance(entry);
  const auto *source = hir.findFunctionInstance(entry);
  if (!fn || !source ||
      program.semanticSnapshot() != model.analysisSeal().programSnapshot ||
      fn->declaration != source->declaration || !fn->proceduralFunction ||
      fn->definitionKind != MirDefinitionKind::Source ||
      fn->body.blocks.empty() || fn->parameterTypes.size() != 1 ||
      fn->returnType != syntax[1] ||
      (fn->parameterTypes.front() != syntax[0] &&
       fn->parameterTypes.front() != syntax[5]) ||
      program.semanticSnapshot() != hir.analysisSeal().programSnapshot ||
      program.target() != hir.analysisSeal().target)
    return nullptr;
  for (std::size_t i = 0; i < syntax.size(); ++i) {
    // Tokens through Source are mandatory. Additional capability categories
    // may be declared only when their service module is imported.
    if (i > static_cast<std::size_t>(SyntaxCategory::Source) &&
        syntax[i].kind == SemanticType::Unknown)
      continue;
    const auto *info = model.findClassType(syntax[i].classId);
    if (syntax[i].kind != SemanticType::Class || !info ||
        info->syntaxKind != static_cast<CompileTimeSyntaxKind>(i + 1))
      return nullptr;
  }

  // lowerConstantFunction seeds one root and interns concrete instances to
  // a fixed point, before MIR verification. Take that complete graph, including
  // signature-only rejection edges. Filtering by the first execution would
  // lose cleanup, storage and untaken targets and invalidate the proof.
  const auto grammar = fn->parameterTypes.front() == syntax[5]
                           ? SyntaxCategory::Source
                           : SyntaxCategory::Tokens;
  auto unit = std::unique_ptr<VerifiedMacroUnit>(
      new VerifiedMacroUnit(std::move(verified->program_), entry, syntax));
  unit->input = grammar;
  const auto &mir = unit->mir;
  auto &blocked = unit->restrictions;
  for (const auto &function : mir.functionInstances()) {
    const auto *info = model.findFunction(function.declaration);
    if (!info)
      return nullptr;
    unit->names.push_back(info->qualifiedName);
    if (info->intrinsic == IntrinsicKind::None &&
        (function.definitionKind != MirDefinitionKind::Source ||
         (!function.constexprFunction && !function.proceduralFunction) ||
         function.linkage != LanguageLinkage::Gti))
      blocked.insert(Restriction::UnavailableFunction);
    if (function.async)
      blocked.insert(Restriction::RuntimeOperation);
  }
  for (const auto &ctor : mir.constructorInstances())
    if (ctor.definitionKind != MirDefinitionKind::Source ||
        (!ctor.constexprConstructor && !ctor.generatedDefault) ||
        ctor.requiresUnsafe)
      blocked.insert(Restriction::UnavailableConstructor);
  for (const auto &dtor : mir.destructorInstances())
    if (dtor.definitionKind != MirDefinitionKind::Source)
      blocked.insert(Restriction::UnavailableDestructor);
  if (!mir.lambdaInstances().empty() || !mir.threadLocalStorage().empty() ||
      !mir.foreignStorageDeclarations().empty() || mir.hostedStartup())
    blocked.insert(Restriction::RuntimeOperation);

  const auto rememberLayout = [&](const SemanticType &type) {
    if (std::ranges::find(unit->layouts, type, &Layout::type) !=
        unit->layouts.end())
      return;
    auto fact = query(type);
    if (!fact.object || !fact.object->valid)
      blocked.insert(Restriction::UnavailableLayout);
    if (fact.type != type)
      throw std::logic_error("Mismatched macro layout query");
    unit->layouts.push_back(std::move(fact));
  };
  for (const auto address : enumerateMirBodyAddresses(mir)) {
    const auto *body = findMirBody(mir, address);
    for (const auto &block : body->blocks)
      for (const auto &op : block.instructions) {
        if (op.intrinsic != IntrinsicKind::None) {
          unit->services.insert(op.intrinsic);
          if (!hasProceduralService(op.intrinsic))
            blocked.insert(Restriction::UnsupportedIntrinsic);
        }
        if (op.dispatch != CallDispatch::Static || op.lambdaTarget ||
            op.functionPointerFunctionTarget ||
            op.functionPointerLambdaTarget || op.nativeCalleeType ||
            !procedural::directInvocation(op) ||
            (op.kind == MirInstructionKind::Call && !op.functionTarget &&
             !op.constructorTarget && op.intrinsic == IntrinsicKind::None))
          blocked.insert(Restriction::IndirectCall);
        if (op.nativeCallbackAdapter || op.threadTaskAdapter ||
            op.threadLocalStorage ||
            op.synchronization.kind != SynchronizationOperationKind::None)
          blocked.insert(Restriction::RuntimeOperation);
        if (op.objectLayoutType)
          rememberLayout(*op.objectLayoutType);
        if (op.operation == MirOperation::Convert &&
            op.info.type.kind == SemanticType::RawPointer &&
            !op.info.type.arguments.empty() &&
            op.info.type.arguments[0] != SemanticType::Void)
          rememberLayout(op.info.type.arguments[0]);
      }
  }

  auto capture = [&](const HirBody &body,
                     MirBodyKind kind = MirBodyKind::Module,
                     std::size_t owner = 0) {
    for (const auto &value : body.values)
      if (value.source)
        unit->origins.push_back(
            {value.id, expressionAnchorToken(*value.source)});
    if (kind == MirBodyKind::Module)
      return;
    for (const auto &statement : body.statements)
      if (statement.condition || statement.value)
        unit->statements.push_back({kind, owner, statement.id,
                                    statement.condition.value_or(0),
                                    statement.value.value_or(0)});
  };
  capture(hir.module());
  for (const auto &record : hir.classInstances()) {
    capture(record.fieldInitializers);
    capture(record.staticFieldInitializers);
  }
  for (const auto &function : hir.functionInstances())
    capture(function.body, MirBodyKind::Function, function.id);
  for (const auto &ctor : hir.constructorInstances())
    capture(ctor.body, MirBodyKind::Constructor, ctor.id);
  for (const auto &dtor : hir.destructorInstances())
    capture(dtor.body, MirBodyKind::Destructor, dtor.id);
  for (const auto &lambda : hir.lambdaInstances())
    capture(lambda.body, MirBodyKind::Lambda, lambda.id);
  std::ranges::sort(unit->origins, {}, &Origin::value);
  std::ranges::sort(unit->statements);
  unit->sealIdentity(hir, input.graph, model);
  unit->trace();
  return unit;
}

void VerifiedMacroUnit::trace(bool fromProof) const {
  if (std::getenv("GTI_TRACE_MACRO_INVENTORY")) {
    std::map<std::string_view, size_t> instructions, operations, intrinsics;
    for (auto address : enumerateMirBodyAddresses(mir)) {
      const auto *body = findMirBody(mir, address);
      for (auto &block : body->blocks)
        for (auto &op : block.instructions) {
          ++instructions[lang::name(op.kind)];
          if (op.operation != MirOperation::None)
            ++operations[lang::name(op.operation)];
          if (op.intrinsic != IntrinsicKind::None)
            ++intrinsics[lang::name(op.intrinsic)];
        }
    }
    auto report = [&](const char *category, const auto &counts) {
      for (const auto &[name, count] : counts)
        std::fprintf(stderr, "macro-inventory %s %s %.*s %zu\n",
                     identity.c_str(), category, int(name.size()), name.data(),
                     count);
    };
    report("instruction", instructions);
    report("operation", operations);
    report("intrinsic", intrinsics);
  }
  if (std::getenv("GTI_TRACE_MACRO_UNITS")) {
    std::fprintf(stderr,
                 "macro-unit %s %s %s functions=%zu constructors=%zu "
                 "destructors=%zu restrictions=%zu origin=%s\n",
                 names[root - 1].c_str(), identity.c_str(),
                 input == SyntaxCategory::Source ? "source" : "tokens",
                 names.size(), mir.constructorInstances().size(),
                 mir.destructorInstances().size(), restrictions.size(),
                 fromProof ? "restored" : "prepared");
    for (auto reason : restrictions)
      std::fprintf(stderr, "macro-restriction %s\n", restrictionName(reason));
    for (const auto &name : names)
      std::fprintf(stderr, "macro-member %s\n", name.c_str());
  }
}

const Token *VerifiedMacroUnit::location(MirBodyAddress address,
                                         MirBlockId block,
                                         MirInstructionId instruction) const {
  const auto *body = findMirBody(mir, address);
  const auto *bb = body ? body->findBlock(block) : nullptr;
  if (!bb)
    return nullptr;
  const auto located = [&](HirValueId value) -> const Token * {
    if (!value)
      return nullptr;
    auto it = std::ranges::lower_bound(origins, value, {}, &Origin::value);
    return it != origins.end() && it->value == value ? &it->token : nullptr;
  };
  const auto statementLocated = [&](HirStatementId id) -> const Token * {
    const StatementOrigin key{address.kind, address.owner, id};
    auto it = std::ranges::lower_bound(statements, key);
    if (!id || it == statements.end() || !(*it == key))
      return nullptr;
    if (const auto *token = located(it->condition))
      return token;
    return located(it->value);
  };
  // Instruction 0 is the block's terminator, located exactly as the
  // source-HIR path locates it (semantic_constexpr.cpp): its own value or
  // statement, else the last located instruction of its block, else the
  // statement of the block a jump continues to.
  if (instruction == 0) {
    if (const auto *token = located(bb->terminator.hirValue))
      return token;
    if (const auto *token = statementLocated(bb->terminator.hirStatement))
      return token;
    for (auto op = bb->instructions.rbegin(); op != bb->instructions.rend();
         ++op)
      if (const auto *token = located(op->hirValue))
        return token;
    if (bb->terminator.kind == MirTerminatorKind::Goto)
      if (const auto *next = body->findBlock(bb->terminator.target))
        return statementLocated(next->terminator.hirStatement);
    return nullptr;
  }
  for (const auto &op : bb->instructions)
    if (op.id == instruction)
      return located(op.hirValue);
  return nullptr;
}

std::string_view
VerifiedMacroUnit::functionName(HirFunctionInstanceId id) const {
  return id && id <= names.size() ? std::string_view(names[id - 1])
                                  : std::string_view{};
}

std::size_t VerifiedMacroUnit::retainedBytes() const {
  auto size = sizeof(*this) + layouts.capacity() * sizeof(Layout) +
              origins.capacity() * sizeof(Origin) +
              statements.capacity() * sizeof(StatementOrigin);
  for (const auto &origin : origins)
    size += origin.token.lexeme.capacity();
  for (const auto &name : names)
    size += sizeof(name) + name.capacity();
  for (const auto &source : sources) {
    size += sizeof(source) + source.path.capacity();
    if (source.package)
      size += source.package->capacity();
    if (source.relativePath)
      size += source.relativePath->capacity();
    for (const auto &path : source.imports)
      size += sizeof(path) + path.capacity();
  }
  return size;
}
} // namespace lang
