#include "gti/compiled_scalar_unit.h"
#include "gti/compiled_interface_names.h"
#include "gti/compiled_interface_types.h"
#include "gti/hir.h"
#include "gti/persistent_declaration.h"
#include "gti/source_graph.h"
#include "lowered_program_closure.h"
#include "mir_carrier_flow.h"
#include "mir_kept_inputs.h"
#include "mir_storage_effects.h"
#include "mir_text_contracts.h"
#include "mir_verification_queries.h"
#include <algorithm>
#include <array>
#include <filesystem>
#include <llvm/ADT/ArrayRef.h>
#include <llvm/Support/SHA256.h>
#include <set>
#include <stdexcept>
namespace lang {
PackageEntrySymbols projectPackageEntries(
    const SourceGraph &graph, const SemanticModel &model, const HirProgram &hir,
    const MirProgram &mir, std::string_view scope,
    PackageStorageEffects &storage, PackageRetentions &retentions,
    PackageRelations &relations, std::map<SymbolId, std::string> &roots) {
  PackageInstanceKeys keys(model, hir);
  const auto summaries = nativePackageStorageSummaries(mir);
  const auto &closed = summaries.functions;
  MirCarrierAnalysis carriers(mir);
  std::map<const MirBody *, MirCarrierFlow> flows;
  mir_detail::KeptInputs kept(
      mir, carriers, [&](const MirBody &body) -> const MirCarrierFlow & {
        const auto [flow, fresh] = flows.try_emplace(&body);
        if (fresh)
          flow->second = carriers.flow(body);
        return flow->second;
      });
  std::set<std::string> names, duplicates;
  std::set<SymbolId> constants;
  const auto share = [&](SymbolId id) {
    const auto *s = model.database().findSymbol(id);
    auto name = s ? packageStorageKey(graph, *s) : std::string{};
    if (name.empty())
      return;
    if (!names.insert(name).second)
      duplicates.insert(name);
    roots.emplace(id, std::move(name));
  };
  for (const auto &row : mir.threadLocalStorage())
    share(row.symbol);
  for (const auto &step : mir.programInitializationPlan().steps) {
    const auto *s = model.database().findSymbol(step.symbol);
    // Only storage is shared. The consumer retains the source initializer.
    if (!s || step.storageKind != ProgramStorageKind::NamespaceGlobal ||
        step.requiresActiveCleanup)
      continue;
    // Load-time data that never changes has no order to preserve.
    if (!s->mutableBinding && step.dataConstant) {
      constants.insert(step.symbol);
      continue;
    }
    share(step.symbol);
  }
  std::erase_if(
      roots, [&](const auto &row) { return duplicates.contains(row.second); });
  PackageEntrySymbols entries;
  std::set<std::string> seen, ambiguous;
  for (const auto &f : hir.functionInstances()) {
    if (hir.packageEntries().contains(f.id))
      continue; // Another object already defines it.
    auto name = keys.symbol(scope, f.id);
    if (name.empty())
      continue;
    if (!seen.insert(name).second)
      ambiguous.insert(name);
    if (!f.id || f.id > closed.size())
      continue;
    // An access to a part counts as one to the whole.
    const auto &summary = closed[f.id - 1];
    if (summary.requiresClassInventory ||
        summary.requiresSourceForCallbackStorage)
      continue;
    std::map<std::string, bool> effects;
    if (summary.unknown)
      effects.emplace(packageAnyStorage, true);
    const bool shared =
        std::ranges::all_of(summary.accesses, [&](const auto &access) {
          if (access.destructiveTransfer)
            return false;
          if (access.access == AccessMode::ReadOnly &&
              constants.contains(access.symbol))
            return true;
          const auto root = roots.find(access.symbol);
          if (root == roots.end())
            return false;
          effects[root->second] |= access.access == AccessMode::Mutable;
          return true;
        });
    if (!shared || effects.size() > 256 ||
        (!effects.empty() && f.returnType.kind == SemanticType::Reference))
      continue;
    const auto *function = mir.findFunctionInstance(f.id);
    // As for constructors below: a caller of a package's copy expects that it
    // can fail, and would have to prove its borrows on a path that no call
    // takes.
    if (function && !function->mayRaiseDefinedFailure)
      continue;
    auto retention =
        function ? kept.packageRecord(*function, carriers.retainingStores(f.id))
                 : std::nullopt;
    // A caller inspects the body of a function that copies what an argument
    // holds or returns a reference to a value that an owner holds, and of one
    // that relays text into its result, whose relays it verifies.
    if (!retention || mir_detail::copiedReferenceParameter(*function) ||
        !function->publishedTextFields.empty() ||
        function->dependentTextReturn ||
        mir_detail::mirTypeMayCarryTextOrReference(mir, function->returnType) ||
        ((function->returnType.kind == SemanticType::Reference ||
          function->returnBorrowOrigin != BorrowOriginKind::None) &&
         std::ranges::any_of(function->body.loans, [&](const auto &loan) {
           return loan.entry &&
                  mir_detail::ownedContentEntry(function->body, loan, &mir);
         })))
      continue;
    if (!retention->empty())
      retentions.emplace(name, *retention);
    if (!effects.empty())
      storage.emplace(name, std::move(effects));
    entries.functions.emplace(f.id, std::move(name));
  }
  // A caller of a constructor or destructor sees only what it would infer
  // from any source body of this kind: no storage, text or callable contract,
  // no borrowed state, and the ordinary failure channel.
  const auto silent = [&](const std::vector<MirStorageSummary> &rows,
                          std::size_t id, HirClassInstanceId owner,
                          const MirBody &body) {
    const auto *type = mir.findClassInstance(owner);
    return id && id <= rows.size() && !rows[id - 1].unknown &&
           !rows[id - 1].requiresClassInventory &&
           !rows[id - 1].requiresSourceForCallbackStorage && type &&
           !type->traits.containsBorrowedState && !type->unionLayout &&
           std::ranges::all_of(rows[id - 1].accesses,
                               [&](const auto &access) {
                                 return access.access == AccessMode::ReadOnly &&
                                        !access.destructiveTransfer &&
                                        constants.contains(access.symbol);
                               }) &&
           std::ranges::none_of(body.blocks, [](const auto &block) {
             return std::ranges::any_of(
                 block.instructions, [](const auto &instruction) {
                   return instruction.functionPointerFunctionTarget ||
                          instruction.functionPointerLambdaTarget ||
                          instruction.nativeCallbackAdapter ||
                          instruction.threadTaskAdapter;
                 });
           });
  };
  for (const auto &c : mir.constructorInstances()) {
    auto name = keys.constructor(scope, c.id);
    if (name.empty() || mir.packageConstructor(c.id))
      continue;
    if (!seen.insert(name).second)
      ambiguous.insert(name);
    if (c.definitionKind != MirDefinitionKind::Source ||
        !c.mayRaiseDefinedFailure || c.dispatchState ||
        !silent(summaries.constructors, c.id, c.owner, c.body) ||
        std::ranges::any_of(c.parameterTypes,
                            [](const auto &type) {
                              return type.kind == SemanticType::Lambda ||
                                     type.kind == SemanticType::FunctionItem;
                            }) ||
        // A constructor that stores a formal's text in a field, or builds a
        // value that can carry text (its copy and move included): a client
        // verifies text relays against its field initializers, so it stays
        // a source body there.
        mir_detail::constructorStoresTextInputs(mir, c))
      continue;
    const auto retention = carriers.packageConstructor(c.id);
    if (!retention)
      continue;
    if (!retention->empty())
      retentions.emplace(name, *retention);
    entries.constructors.emplace(c.id, std::move(name));
  }
  for (const auto &d : mir.destructorInstances()) {
    auto name = keys.destructor(scope, d.id);
    if (name.empty() || mir.packageDestructor(d.id))
      continue;
    if (!seen.insert(name).second)
      ambiguous.insert(name);
    if (d.definitionKind == MirDefinitionKind::Source &&
        d.mayRaiseDefinedFailure && !d.dispatchState &&
        silent(summaries.destructors, d.id, d.owner, d.body) &&
        carriers.packageDestructor(d.id))
      entries.destructors.emplace(d.id, std::move(name));
  }
  const auto unclear = [&](const auto &row) {
    return ambiguous.contains(row.second);
  };
  std::erase_if(entries.functions, unclear);
  std::erase_if(entries.constructors, unclear);
  std::erase_if(entries.destructors, unclear);
  // A row for every entry: one that is not determined sends the consumer's
  // check to the source body.
  const auto relate = [&](MirBodyKind kind, const auto &rows) {
    for (const auto &[id, name] : rows) {
      const auto *row = mir.regionRelations({kind, id});
      relations.emplace(name, row ? *row : RegionRelations{});
    }
  };
  relate(MirBodyKind::Function, entries.functions);
  relate(MirBodyKind::Constructor, entries.constructors);
  relate(MirBodyKind::Destructor, entries.destructors);
  return entries;
}
namespace {
constexpr std::array scalarTypes{std::pair{SemanticType::Void, "void"},
                                 std::pair{SemanticType::Int8, "int8_t"},
                                 std::pair{SemanticType::Int16, "int16_t"},
                                 std::pair{SemanticType::Int32, "int32_t"},
                                 std::pair{SemanticType::Int64, "int64_t"},
                                 std::pair{SemanticType::UInt8, "uint8_t"},
                                 std::pair{SemanticType::UInt16, "uint16_t"},
                                 std::pair{SemanticType::UInt32, "uint32_t"},
                                 std::pair{SemanticType::UInt64, "uint64_t"},
                                 std::pair{SemanticType::Float, "float"},
                                 std::pair{SemanticType::Double, "double"},
                                 std::pair{SemanticType::Bool, "bool"},
                                 std::pair{SemanticType::Char, "char"}};
}
bool isCompiledScalarResultType(const SemanticType &type) {
  if (type.kind == SemanticType::Class)
    return type.classId && type == SemanticType::classType(type.classId);
  if (type.kind == SemanticType::Enum)
    return type.enumId && type == SemanticType::enumType(type.enumId);
  if (type.kind == SemanticType::Reference) {
    if (type.arguments.size() != 1 ||
        (type.referenceAccess != AccessMode::ReadOnly &&
         type.referenceAccess != AccessMode::Mutable))
      return false;
    const auto &referent = type.arguments.front();
    return referent.kind != SemanticType::Reference &&
           isCompiledScalarValueType(referent) &&
           type == SemanticType::referenceTo(referent, type.referenceAccess);
  }
  return std::any_of(
      scalarTypes.begin(), scalarTypes.end(),
      [&](const auto &entry) { return type == SemanticType(entry.first); });
}
bool isCompiledScalarValueType(const SemanticType &type) {
  return type != SemanticType::Void && isCompiledScalarResultType(type);
}
std::string_view compiledScalarTypeSpelling(const SemanticType &type) {
  for (const auto &[kind, spelling] : scalarTypes)
    if (type == SemanticType(kind))
      return spelling;
  throw std::invalid_argument("unsupported compiled scalar type");
}
namespace {
std::string resultRecipe(const CompiledScalarSignature &signature) {
  return signature.resultRecipe.empty()
             ? writePersistentType(
                   signature.result,
                   compiledInterfaceSyntheticRegistry(signature.typeMetadata))
             : signature.resultRecipe;
}
void appendContract(std::string &out, std::string_view value) {
  out += std::to_string(value.size()) + ":" + std::string(value);
}
std::string nativeSymbol(std::string_view prefix, std::string_view contract) {
  auto digest = llvm::SHA256::hash(llvm::ArrayRef<uint8_t>(
      reinterpret_cast<const uint8_t *>(contract.data()), contract.size()));
  constexpr char hex[] = "0123456789abcdef";
  std::string result(prefix);
  for (auto b : digest) {
    result += hex[b >> 4];
    result += hex[b & 15];
  }
  return result;
}
void retainInterfaceUnit(std::vector<CompiledInterfaceUnit> &units,
                         SourceUnitId sourceUnit,
                         const PersistentDeclarationOwner &owner) {
  for (const auto &unit : units)
    if (unit.sourceUnit == sourceUnit && unit.owner == owner)
      return;
  units.push_back({sourceUnit, owner});
  validateCompiledInterfaceUnits(units);
}
std::vector<CompiledInterfaceUnit>
interfaceUnits(std::span<const CompiledScalarImport> inputs) {
  std::vector<CompiledInterfaceUnit> units;
  for (const auto &input : inputs) {
    const auto registry =
        compiledInterfaceSyntheticRegistry(input.signature.typeMetadata);
    retainInterfaceUnit(
        units, input.sourceUnit,
        readPersistentFunctionKey(input.signature.key, registry).owner);
  }
  return units;
}
} // namespace
void validateCompiledBorrowContract(const SemanticType &result,
                                    std::span<const SemanticType> parameters,
                                    const CompiledBorrowContract &borrow) {
  if (result.kind != SemanticType::Reference) {
    if (borrow != CompiledBorrowContract{})
      throw std::invalid_argument("non-reference result has a borrow contract");
    return;
  }
  if (borrow.origin != BorrowOriginKind::Argument ||
      borrow.parameter >= parameters.size() || result.arguments.size() != 1 ||
      (result.referenceAccess != AccessMode::ReadOnly &&
       result.referenceAccess != AccessMode::Mutable) ||
      borrow.access != result.referenceAccess)
    throw std::invalid_argument(
        "compiled reference result requires one argument origin");
  const auto &source = parameters[borrow.parameter];
  if (source.kind != SemanticType::Reference || source.arguments.size() != 1 ||
      (source.referenceAccess != AccessMode::ReadOnly &&
       source.referenceAccess != AccessMode::Mutable) ||
      source.arguments.front() != result.arguments.front() ||
      (borrow.access == AccessMode::Mutable &&
       source.referenceAccess != AccessMode::Mutable))
    throw std::invalid_argument("compiled reference result must borrow its "
                                "whole compatible reference argument");
}
namespace {
std::string callableSource(const CompiledScalarSignature &signature,
                           std::string_view aliasPrefix,
                           std::size_t *nameOffset = nullptr) {
  const auto registry =
      compiledInterfaceSyntheticRegistry(signature.typeMetadata);
  const auto key = readPersistentFunctionKey(signature.key, registry);
  const auto result = readPersistentType(resultRecipe(signature), registry);
  if (key.sourceLocal || !isCompiledInterfaceName(key.qualifiedName) ||
      !isCompiledScalarResultType(result) ||
      !std::all_of(key.parameters.begin(), key.parameters.end(),
                   isCompiledScalarValueType))
    throw std::invalid_argument("unsupported compiled callable interface");
  validateCompiledBorrowContract(result, key.parameters, signature.borrow);
  if (signature.codegenAttributes.inlining != FunctionInlining::Default &&
      signature.codegenAttributes.inlining != FunctionInlining::Hint &&
      signature.codegenAttributes.inlining != FunctionInlining::Never)
    throw std::invalid_argument("invalid compiled inlining policy");
  // Optimization requests are carried by the authenticated binding, not by
  // bodyless source syntax. Ordinary declarations cannot forge source policy.
  // A borrowed result names its one supplier with a lifetime parameter
  // (RFC 0004): `T&<a> f<lifetime a>(..., T&<a> argN)`.
  const bool borrows = signature.borrow.origin != BorrowOriginKind::None;
  const auto regioned = [](std::string spelling) {
    if (spelling.empty() || spelling.back() != '&')
      throw std::invalid_argument("compiled borrow must spell a reference");
    return spelling + "<a>";
  };
  std::string out = "export ";
  const std::string resultSpelling =
      compiledInterfaceTypeSpelling(result, registry, aliasPrefix);
  out += (borrows ? regioned(resultSpelling) : resultSpelling) + " ";
  const auto offset = out.size();
  out += std::string(compiledInterfaceBaseName(key.qualifiedName)) +
         (borrows ? "<lifetime a>(" : "(");
  for (std::size_t i = 0; i < key.parameters.size(); ++i) {
    if (i)
      out += ", ";
    const std::string spelling =
        compiledInterfaceTypeSpelling(key.parameters[i], registry, aliasPrefix);
    out += (borrows && i == signature.borrow.parameter ? regioned(spelling)
                                                       : spelling) +
           " arg" + std::to_string(i);
  }
  std::size_t declarationStart = 0;
  auto source = compiledInterfaceNamespaceSource(
      key.qualifiedName, out + ");\n", &declarationStart);
  if (nameOffset)
    *nameOffset = declarationStart + offset;
  return source;
}
} // namespace
std::string
compiledInterfaceCallableSource(const CompiledScalarSignature &signature) {
  return callableSource(signature, {});
}
std::string
compiledInterfaceSource(std::span<const CompiledScalarSignature> signatures) {
  std::string source;
  CompiledDeclarationFacts ignored;
  appendCompiledInterfaceSource(source, signatures, ignored);
  return source;
}
void appendCompiledInterfaceSource(
    std::string &source, std::span<const CompiledScalarSignature> signatures,
    CompiledDeclarationFacts &facts) {
  std::set<std::string> identifiers, metadata;
  const auto retain = [&](std::string_view name) {
    if (!isCompiledInterfaceName(name))
      throw std::invalid_argument("invalid qualified interface declaration");
    while (true) {
      const auto separator = name.find("::");
      identifiers.emplace(name.substr(0, separator));
      if (separator == name.npos)
        break;
      name.remove_prefix(separator + 2);
    }
  };
  for (const auto &signature : signatures) {
    const auto registry =
        compiledInterfaceSyntheticRegistry(signature.typeMetadata);
    retain(readPersistentFunctionKey(signature.key, registry).qualifiedName);
    if (metadata.insert(signature.typeMetadata).second)
      for (const auto &name :
           compiledInterfaceDeclarationNames(signature.typeMetadata))
        retain(name);
  }
  // Private aliases are ordinary frontend declarations. Select their prefix
  // against the complete facade inventory, including namespace components,
  // so no relative lookup or user-chosen namespace can capture them.
  std::string prefix;
  for (std::size_t candidate = 0;; ++candidate) {
    prefix = "gtilib_type_" + std::to_string(candidate) + "_";
    const auto next = identifiers.lower_bound(prefix);
    if (next == identifiers.end() || !next->starts_with(prefix))
      break;
  }
  for (const auto &bytes : metadata)
    source += compiledInterfaceTypeSource(bytes, prefix);
  for (const auto &signature : signatures) {
    std::size_t offset = 0;
    auto declaration = callableSource(signature, prefix, &offset);
    if (signature.noAmbientStorage)
      facts.noAmbientStorage.push_back(source.size() + offset);
    if (!signature.relationPositions.empty())
      facts.relationPositions.emplace(source.size() + offset,
                                      signature.relationPositions);
    source += declaration;
  }
}
std::string compiledScalarSymbol(const CompiledScalarSignature &signature) {
  (void)compiledInterfaceCallableSource(signature);
  std::string contract = "gti.callable.4:";
  appendContract(contract, signature.key);
  appendContract(contract, resultRecipe(signature));
  appendContract(contract, signature.typeMetadata);
  appendContract(
      contract, std::to_string(static_cast<unsigned>(signature.borrow.origin)));
  appendContract(contract, std::to_string(signature.borrow.parameter));
  appendContract(
      contract, std::to_string(static_cast<unsigned>(signature.borrow.access)));
  appendContract(contract, std::to_string(static_cast<unsigned>(
                               signature.codegenAttributes.inlining)));
  appendContract(contract, signature.codegenAttributes.cold ? "1" : "0");
  if (signature.noAmbientStorage)
    appendContract(contract, "no-ambient-storage");
  return nativeSymbol("__gtilib_callable_v4_", contract);
}
std::string compiledScalarSymbol(std::string_view key) {
  return compiledScalarSymbol(
      CompiledScalarSignature{std::string(key), SemanticType::Int32});
}
namespace {
CompiledBorrowContract borrowContract(const MirFunctionInstance &function) {
  if (!function.publishedTextFields.empty() || function.dependentTextReturn ||
      function.returnBorrowPlace || function.restoresReferenceResult ||
      !function.restoredBorrowFields.empty() ||
      function.ownedPointeeProjection ||
      !function.returnBorrowParameters.empty())
    throw std::invalid_argument(
        "compiled callable has unsupported ownership dependencies");
  CompiledBorrowContract result;
  if (function.returnType.kind == SemanticType::Reference)
    result = {function.returnBorrowOrigin, function.returnBorrowParameter,
              function.returnBorrowAccess};
  else if (function.returnBorrowOrigin != BorrowOriginKind::None)
    throw std::invalid_argument(
        "compiled value result has unsupported borrowed state");
  validateCompiledBorrowContract(function.returnType, function.parameterTypes,
                                 result);
  const auto simpleMapping = [&](const BorrowedFieldOrigin &mapping) {
    return result.origin == BorrowOriginKind::Argument &&
           mapping.origin == result.origin &&
           mapping.parameter == result.parameter &&
           mapping.access == result.access && !mapping.globalRoot &&
           mapping.resultFields.empty() && mapping.sourceFields.empty() &&
           mapping.resultConditions.empty() && mapping.sourceConditions.empty();
  };
  if (!std::all_of(function.returnBorrowFields.begin(),
                   function.returnBorrowFields.end(), simpleMapping))
    throw std::invalid_argument(
        "compiled borrow field projections require complete metadata");
  if (function.completeReturnBorrow &&
      (!std::all_of(function.completeReturnBorrow->dependencies.begin(),
                    function.completeReturnBorrow->dependencies.end(),
                    simpleMapping) ||
       std::any_of(function.completeReturnBorrow->possibleAlternatives.begin(),
                   function.completeReturnBorrow->possibleAlternatives.end(),
                   [](const auto &path) { return !path.conditions.empty(); })))
    throw std::invalid_argument(
        "compiled conditional borrow dependencies require complete metadata");
  return result;
}
// A scalar interface has no source body to fall back on, and its signature
// cannot say what the body requires of callers.
std::string relationPositions(const MirProgram &mir,
                              const MirFunctionInstance &function) {
  const auto *row = mir.regionRelations({MirBodyKind::Function, function.id});
  if (!row || !row->determined)
    return {};
  if (!row->pairs.empty())
    throw std::invalid_argument(
        "compiled callable stores a borrow that its signature does not "
        "declare");
  return row->positions;
}
bool supportsCompiledStorage(const LoweredProgram &program) {
  // Object data has no startup/retirement ordering to compose. Admit only the
  // already verified passive MIR storage stages; executable initialization,
  // first-use initialization and cleanup need a per-library lifetime plan.
  const auto &storage = program.mir().programInitializationPlan().steps;
  const bool passiveStorage =
      std::all_of(storage.begin(), storage.end(), [](const auto &step) {
        return step.role == ProgramInitializationStepRole::DataOnly &&
               (step.storageKind == ProgramStorageKind::NamespaceGlobal ||
                step.storageKind == ProgramStorageKind::StaticField ||
                step.storageKind == ProgramStorageKind::FunctionLocal) &&
               !step.requiresActiveCleanup &&
               ((step.dataInitialization ==
                     MirProgramDataInitializationKind::ImplicitZero &&
                 step.storageKind != ProgramStorageKind::FunctionLocal &&
                 !step.dataConstant) ||
                (step.dataInitialization ==
                     MirProgramDataInitializationKind::Constant &&
                 step.dataConstant));
      });
  return !program.mir().hostedStartupPlan() && passiveStorage &&
         program.mir().threadLocalStorage().empty();
}
bool requiresScalarImportBinding(const MirFunctionInstance &function) {
  // Dynamic dispatch selects the override. The pure slot has no symbol.
  return function.linkage == LanguageLinkage::Gti &&
         function.definitionKind == MirDefinitionKind::Declaration &&
         !function.pureVirtual;
}
bool scalarFunction(const LoweredProgram &program,
                    const MirFunctionInstance &f) {
  const auto *d = program.findFunctionDeclaration(f.declaration);
  return d && d->explicitlyExported && !f.owner && !d->ownerClass &&
         d->genericParameters.empty() && d->requirements.empty() &&
         !d->hasRequiresClause && !d->parameterPack && !d->internalLinkage &&
         !d->constexprFunction && !d->requiresUnsafe && !d->neverReturns &&
         !d->tracksCaller && !d->compilerPrivate &&
         d->callableParameters.empty() && d->intrinsic == IntrinsicKind::None &&
         d->entryKind == ProgramEntryKind::None &&
         f.linkage == LanguageLinkage::Gti && f.externalSymbol.empty() &&
         isCompiledScalarResultType(f.returnType) &&
         d->requiredParameterCount == d->parameters.size() &&
         std::all_of(f.parameterTypes.begin(), f.parameterTypes.end(),
                     isCompiledScalarValueType);
}
} // namespace
namespace {
const LoweredFunctionInstance *moduleEntry(const LoweredProgram &program,
                                           const MirFunctionInstance &function,
                                           SourceUnitId unit,
                                           std::string_view name) {
  const auto *decl = program.findFunctionDeclaration(function.declaration);
  if (!decl || decl->sourceUnit != unit || decl->qualifiedName != name)
    return nullptr;
  const auto *owner = decl->ownerClass
                          ? program.findClassDeclaration(decl->ownerClass)
                          : nullptr;
  if ((owner &&
       (!owner->genericParameters.empty() || !owner->explicitlyExported)) ||
      (!owner && !decl->explicitlyExported) ||
      !decl->genericParameters.empty() || !function.typeArguments.empty() ||
      !function.valueArguments.empty() ||
      function.definitionKind != MirDefinitionKind::Source ||
      function.linkage != LanguageLinkage::Gti || decl->compilerPrivate ||
      function.proceduralFunction || decl->virtualMethod ||
      decl->parameterPack || !decl->callableParameters.empty() ||
      decl->tracksCaller || decl->entryKind != ProgramEntryKind::None ||
      decl->intrinsic != IntrinsicKind::None)
    return nullptr;
  return program.findFunctionInstance(function.id);
}
} // namespace
std::string compiledModuleSymbol(std::string_view identity,
                                 std::string_view name, std::size_t offset,
                                 bool mayFail) {
  std::string contract("gti.module.native.1");
  appendContract(contract, identity);
  appendContract(contract, name);
  appendContract(contract, std::to_string(offset));
  appendContract(contract, mayFail ? "status" : "value");
  return nativeSymbol(compiledModuleFunctionPrefix, contract);
}
std::vector<CompiledModuleEntry> CompiledScalarUnitBuilder::selectModuleEntries(
    const LoweredProgram &program, SourceUnitId unit,
    std::span<const std::string> names, std::string_view identity) const {
  std::vector<CompiledModuleEntry> entries;
  std::set<std::size_t> offsets;
  for (const auto &name : names) {
    bool found = false;
    for (const auto &function : program.mir().functionInstances()) {
      const auto *decl = moduleEntry(program, function, unit, name);
      if (!decl)
        continue;
      const auto offset = decl->source.start;
      if (!offsets.insert(offset).second || entries.size() >= 256)
        throw std::invalid_argument(
            "duplicate or excessive native module exports");
      entries.push_back(
          {name, offset, function.mayRaiseDefinedFailure,
           compiledModuleSymbol(identity, name, offset,
                                function.mayRaiseDefinedFailure)});
      found = true;
    }
    if (!found)
      throw std::invalid_argument("no concrete native module declaration for " +
                                  name);
  }
  std::ranges::sort(entries, {}, &CompiledModuleEntry::offset);
  return entries;
}
LoweredProgram CompiledScalarUnitBuilder::bindModuleEntries(
    LoweredProgram program, std::span<const CompiledModuleImport> entries,
    bool producer, std::string_view stdlibRoot) const {
  if (entries.empty())
    return program;
  if (!program.compiledModuleBindings_.empty() || program.embeddingPlan() ||
      (producer && !supportsCompiledStorage(program)))
    throw std::invalid_argument(
        "unsupported native module initialization or binding");
  std::map<SourceUnitId, const CompiledModuleScope *> scopes;
  std::set<std::string> permittedData;
  for (const auto &item : entries) {
    if (!item.scope || !item.sourceUnit || item.scope->identity.size() != 64 ||
        !isCompiledInterfaceName(item.entry.name) ||
        item.entry.symbol !=
            compiledModuleSymbol(item.scope->identity, item.entry.name,
                                 item.entry.offset, item.entry.mayFail))
      throw std::invalid_argument("invalid native module identity");
    if (scopes.emplace(item.sourceUnit, item.scope.get()).second)
      permittedData.insert(item.scope->dataSymbols.begin(),
                           item.scope->dataSymbols.end());
  }
  // A native library and code instantiated from its recipe must observe one
  // address for passive storage. Its declaration and initializer are bound
  // to the complete, configuration-checked source snapshot.
  for (const auto &step : program.mir().programInitializationPlan().steps) {
    const auto *symbol = program.findSymbol(step.symbol);
    if (!symbol) {
      if (producer)
        throw std::invalid_argument("missing library storage declaration");
      continue;
    }
    const auto relative =
        std::filesystem::path(symbol->declarationSource.source)
            .lexically_relative(stdlibRoot);
    const bool standard = !relative.empty() && !relative.is_absolute() &&
                          *relative.begin() != "..";
    const auto local = scopes.find(step.sourceUnit);
    if (!standard && local == scopes.end()) {
      if (producer)
        throw std::invalid_argument(
            "native module storage belongs to an unpackaged unit");
      continue;
    }
    if (!producer && step.role != ProgramInitializationStepRole::DataOnly)
      continue;
    std::string scope =
        standard ? "std/" + relative.generic_string() : local->second->identity;
    std::string key;
    appendContract(key, scope);
    if (symbol->generated) {
      const auto *constant =
          step.dataConstant
              ? std::get_if<ConstantAggregateValue>(&*step.dataConstant)
              : nullptr;
      const auto name =
          EmbeddedFile::storageIdentifier(symbol->declarationSource.start);
      if (symbol->name != name || symbol->mutableBinding || !constant ||
          !constant->value ||
          !constant->value->packedBytesMatch(symbol->type)) {
        if (producer)
          throw std::invalid_argument(
              "native module needs an identity for generated storage");
        continue;
      }
      // Generated qualified names can depend on the source-unit layout.
      // The defining module plus the embed site identifies the snapshot in both
      // builds.
      appendContract(key, name);
    } else {
      if (symbol->qualifiedName.empty()) {
        if (producer)
          throw std::invalid_argument(
              "native module needs a named storage declaration");
        continue;
      }
      appendContract(key, symbol->qualifiedName);
    }
    if (standard) {
      std::optional<std::string_view> sourceDigest;
      for (const auto &[id, owner] : scopes) {
        const auto found = owner->dependencies.find(relative.generic_string());
        if (found == owner->dependencies.end())
          continue;
        if (sourceDigest && *sourceDigest != found->second)
          throw std::invalid_argument("inconsistent native storage owner");
        sourceDigest = found->second;
      }
      if (!sourceDigest) {
        if (producer)
          throw std::invalid_argument(
              "missing native storage source identity: " +
              symbol->qualifiedName);
        continue;
      }
      appendContract(key, *sourceDigest);
    }
    appendContract(key, std::to_string(symbol->declarationSource.start));
    auto name = nativeSymbol(compiledModuleDataPrefix, key);
    if (producer || permittedData.contains(name))
      program.compiledModuleStorage_.emplace(step.symbol, std::move(name));
  }
  std::set<LoweredFunctionInstanceId> bound;
  for (const auto &[unit, entry, scope] : entries) {
    bool found = false;
    for (const auto &function : program.mir().functionInstances()) {
      const auto *decl = moduleEntry(program, function, unit, entry.name);
      if (!decl || decl->source.start != entry.offset)
        continue;
      if (found || !bound.insert(function.id).second ||
          function.mayRaiseDefinedFailure != entry.mayFail)
        throw std::invalid_argument(
            "incompatible native module call contract: " + entry.name);
      program.compiledModuleBindings_.push_back(
          {function.id, entry.symbol, !producer});
      found = true;
    }
    if (producer && !found)
      throw std::invalid_argument("missing native module export");
  }
  return program;
}
std::vector<CompiledScalarSignature> CompiledScalarUnitBuilder::selectExports(
    const LoweredProgram &program, SourceUnitId entry,
    const PersistentDeclarationOwner &owner,
    std::span<const std::string> functions,
    std::span<const CompiledScalarImport> imports,
    std::span<const SourceSpan> publicDeclarations,
    std::span<const CompiledInterfaceUnit> producerUnits) const {
  auto units = interfaceUnits(imports);
  for (const auto &unit : producerUnits)
    retainInterfaceUnit(units, unit.sourceUnit, unit.owner);
  retainInterfaceUnit(units, entry, owner);
  std::vector<SemanticType> roots;
  std::vector<CompiledInterfaceAlias> aliases;
  std::vector<std::string> inferred;
  if (functions.empty()) {
    if (!supportsCompiledStorage(program))
      throw std::invalid_argument(
          "library initialization requires a source build");
    std::set<std::string> publicNames;
    // The frontend inventory also includes declarations that have no executable
    // instance. A missing recipe must never silently narrow a library's API.
    for (const auto &span : publicDeclarations) {
      bool represented = false;
      for (const auto &item : program.declarations()) {
        if (item.ownerClass || item.source.source != span.source ||
            item.source.start < span.start || item.source.start >= span.end)
          continue;
        if (const auto *f =
                std::get_if<LoweredFunctionDeclaration>(&item.payload);
            f && f->sourceUnit == entry && f->explicitlyExported) {
          const auto &instances = program.mir().functionInstances();
          if (std::none_of(instances.begin(), instances.end(),
                           [&](const auto &instance) {
                             return instance.declaration == f->id &&
                                    scalarFunction(program, instance);
                           }))
            throw std::invalid_argument(
                "public declaration requires source interface metadata");
          publicNames.insert(f->qualifiedName);
          represented = true;
        } else if (const auto *c =
                       std::get_if<LoweredClassDeclaration>(&item.payload);
                   c && c->sourceUnit == entry && c->explicitlyExported) {
          SemanticType type(SemanticType::Class);
          type.classId = c->id;
          roots.push_back(type);
          represented = true;
        } else if (const auto *e =
                       std::get_if<LoweredEnumDeclaration>(&item.payload);
                   e && e->sourceUnit == entry && e->explicitlyExported) {
          roots.push_back(e->type);
          represented = true;
        } else if (const auto *alias =
                       std::get_if<LoweredTypeAliasDeclaration>(&item.payload);
                   alias && alias->sourceUnit == entry &&
                   alias->explicitlyExported && !alias->compilerPrivate &&
                   !item.generic) {
          aliases.push_back({alias->qualifiedName, alias->type});
          represented = true;
        }
      }
      if (!represented)
        throw std::invalid_argument(
            "public declaration requires source interface metadata");
    }
    inferred.assign(publicNames.begin(), publicNames.end());
    functions = inferred;
  }
  if (functions.empty() || functions.size() > 256)
    throw std::invalid_argument(
        "compiled library requires 1 to 256 selected functions");
  std::vector<const MirFunctionInstance *> selected;
  std::set<std::string> names;
  for (const auto &name : functions) {
    if (!names.insert(name).second)
      throw std::invalid_argument(
          "duplicate compiled library function selection");
    bool found = false;
    for (const auto &function : program.mir().functionInstances()) {
      const auto *declaration =
          program.findFunctionDeclaration(function.declaration);
      if (!declaration || declaration->sourceUnit != entry ||
          declaration->qualifiedName != name ||
          !declaration->explicitlyExported)
        continue;
      if (!scalarFunction(program, function))
        throw std::invalid_argument("unsupported compiled function signature");
      found = true;
      selected.push_back(&function);
      roots.push_back(function.returnType);
      roots.insert(roots.end(), function.parameterTypes.begin(),
                   function.parameterTypes.end());
      if (selected.size() > 256)
        throw std::invalid_argument(
            "compiled library exceeds 256 exported overloads");
    }
    if (!found)
      throw std::invalid_argument("compiled library function must be "
                                  "explicitly exported by the root module: " +
                                  name);
  }
  const auto metadata = projectCompiledInterfaceTypes(program, entry, owner,
                                                      roots, units, aliases);
  const auto registry =
      compiledInterfaceTypeRegistry(program, entry, metadata, units);
  std::vector<CompiledScalarSignature> signatures;
  const auto noAmbientStorage = program.functionsWithoutAmbientStorage();
  for (const auto *function : selected) {
    const auto *declaration =
        program.findFunctionDeclaration(function->declaration);
    PersistentFunctionKey key{.owner = owner,
                              .qualifiedName = declaration->qualifiedName,
                              .parameters = function->parameterTypes};
    signatures.push_back(
        {writePersistentFunctionKey(key, registry), function->returnType,
         metadata, writePersistentType(function->returnType, registry),
         borrowContract(*function), function->codegenAttributes,
         noAmbientStorage.contains(function->id),
         relationPositions(program.mir(), *function)});
  }
  std::sort(signatures.begin(), signatures.end(),
            [](const auto &a, const auto &b) { return a.key < b.key; });
  return signatures;
}
std::vector<std::string>
verifyCompiledScalarUnit(const LoweredProgram &program) {
  std::vector<std::string> errors;
  try {
    validateCompiledInterfaceUnits(program.compiledInterfaceUnits());
  } catch (const std::exception &) {
    errors.push_back("invalid compiled interface unit ownership");
  }
  if (program.compiledScalarBindings().empty() &&
      program.compiledInterfaceUnits().empty()) {
    if (program.compiledScalarProducer())
      errors.push_back("compiled library has no exports");
    return errors;
  }
  if (program.compiledScalarBindings().size() > 256 || program.embeddingPlan())
    errors.push_back("invalid compiled scalar unit profile");
  if (program.compiledScalarProducer() && !supportsCompiledStorage(program))
    errors.push_back(
        "compiled library requires passive program storage without entry, "
        "thread-local initialization or cleanup");
  if (program.compiledScalarProducer() &&
      std::none_of(program.compiledScalarBindings().begin(),
                   program.compiledScalarBindings().end(),
                   [](const auto &binding) { return !binding.imported; }))
    errors.push_back("compiled library has no exports");
  std::set<std::string> keys, symbols;
  std::set<std::size_t> ids;
  const bool carriesExportProof = std::ranges::any_of(
      program.compiledScalarBindings(), [](const auto &binding) {
        return !binding.imported && binding.noAmbientStorage;
      });
  const auto proven = carriesExportProof
                          ? program.functionsWithoutAmbientStorage()
                          : std::unordered_set<HirFunctionInstanceId>{};
  for (const auto &binding : program.compiledScalarBindings()) {
    const auto *f = program.mir().findFunctionInstance(binding.function);
    if (!f || !scalarFunction(program, *f)) {
      errors.push_back("unsupported compiled function signature");
      continue;
    }
    if (binding.optimizationBody &&
        (!binding.imported ||
         binding.codegenAttributes.inlining == FunctionInlining::Never ||
         binding.codegenAttributes.cold ||
         !verifyCompiledMir(
             *binding.optimizationBody, f->parameterTypes, f->returnType,
             compiledMirFields(program.mir(), f->parameterTypes))))
      errors.push_back("invalid reusable MIR for compiled import");
    if ((!binding.imported && !program.compiledScalarProducer()) ||
        f->definitionKind != (binding.imported ? MirDefinitionKind::Declaration
                                               : MirDefinitionKind::Source) ||
        (binding.imported && !f->mayRaiseDefinedFailure))
      errors.push_back("compiled scalar binding direction mismatch or import "
                       "lost failure channel");
    try {
      const auto registry = compiledInterfaceTypeRegistry(
          program, binding.sourceUnit, binding.typeMetadata,
          program.compiledInterfaceUnits(), binding.imported);
      const auto decoded = readPersistentFunctionKey(binding.key, registry);
      if (std::none_of(program.compiledInterfaceUnits().begin(),
                       program.compiledInterfaceUnits().end(),
                       [&](const auto &unit) {
                         return unit.sourceUnit == binding.sourceUnit &&
                                unit.owner == decoded.owner;
                       }))
        errors.push_back("compiled callable has no matching library owner");
      const auto decodedResult =
          readPersistentType(binding.resultRecipe, registry);
      const auto *d = program.findFunctionDeclaration(f->declaration);
      if (decoded.sourceLocal || decoded.qualifiedName != d->qualifiedName ||
          decoded.parameters != f->parameterTypes ||
          binding.result != f->returnType || decodedResult != f->returnType ||
          binding.borrow != borrowContract(*f) || !binding.sourceUnit ||
          (!binding.imported &&
           binding.codegenAttributes != f->codegenAttributes) ||
          (!binding.imported && binding.noAmbientStorage &&
           !proven.contains(f->id)) ||
          (binding.imported &&
           program.mir().importedWithoutAmbientStorage(f->id) &&
           !binding.noAmbientStorage) ||
          binding.sourceUnit != d->sourceUnit ||
          binding.symbol !=
              compiledScalarSymbol({binding.key, binding.result,
                                    binding.typeMetadata, binding.resultRecipe,
                                    binding.borrow, binding.codegenAttributes,
                                    binding.noAmbientStorage}))
        errors.push_back("compiled scalar binding identity mismatch");
    } catch (const std::exception &) {
      errors.push_back("invalid compiled scalar declaration key");
    }
    if (!keys.insert(binding.key).second ||
        !symbols.insert(binding.symbol).second ||
        !ids.insert(binding.function).second)
      errors.push_back("duplicate compiled scalar binding");
  }
  for (const auto &f : program.mir().functionInstances())
    if (requiresScalarImportBinding(f) && !ids.contains(f.id) &&
        !program.packageEntries().contains(f.id))
      errors.push_back("unbound GTI declaration in compiled scalar unit");
  return errors;
}
LoweredProgram CompiledScalarUnitBuilder::bindScoped(
    LoweredProgram program, std::span<const CompiledScalarImport> exports,
    std::span<const CompiledScalarImport> imports) const {
  if (!verifyLoweredProgram(program).empty())
    throw std::invalid_argument(
        "compiled unit requires verified lowered program");
  if (!program.compiledScalarBindings_.empty() ||
      !program.compiledInterfaceUnits_.empty() ||
      exports.size() + imports.size() > 256)
    throw std::invalid_argument("invalid compiled unit binding request");
  program.compiledScalarProducer_ = !exports.empty();
  program.compiledInterfaceUnits_ = interfaceUnits(imports);
  for (const auto &unit : interfaceUnits(exports))
    retainInterfaceUnit(program.compiledInterfaceUnits_, unit.sourceUnit,
                        unit.owner);
  std::set<std::string> keys;
  const auto bindOne = [&](const CompiledScalarImport &input, bool imported) {
    auto signature = input.signature;
    if (!input.sourceUnit || !keys.insert(signature.key).second)
      throw std::invalid_argument("invalid compiled scalar signature request");
    // Validate the complete wire contract even when reachability eliminated
    // its concrete types and callable. Only fresh-session ID lookup may skip.
    (void)compiledScalarSymbol(signature);
    const auto registry = compiledInterfaceTypeRegistry(
        program, input.sourceUnit, signature.typeMetadata,
        program.compiledInterfaceUnits_, imported);
    if (signature.resultRecipe.empty())
      signature.resultRecipe = writePersistentType(signature.result, registry);
    PersistentFunctionKey record;
    SemanticType result;
    try {
      record = readPersistentFunctionKey(signature.key, registry);
      result = readPersistentType(signature.resultRecipe, registry);
    } catch (const std::invalid_argument &) {
      if (imported)
        return;
      throw;
    }
    validateCompiledBorrowContract(result, record.parameters, signature.borrow);
    const MirFunctionInstance *selected = nullptr;
    for (const auto &f : program.mir().functionInstances()) {
      const auto *d = program.findFunctionDeclaration(f.declaration);
      if (d && d->sourceUnit == input.sourceUnit &&
          d->qualifiedName == record.qualifiedName &&
          f.parameterTypes == record.parameters) {
        if (selected)
          throw std::invalid_argument("ambiguous compiled scalar declaration");
        selected = &f;
      }
    }
    if (!selected && imported)
      return;
    if (!selected)
      throw std::invalid_argument("compiled scalar declaration is absent");
    program.compiledScalarBindings_.push_back(
        {selected->id, signature.key, compiledScalarSymbol(signature), imported,
         result, input.sourceUnit, signature.typeMetadata,
         signature.resultRecipe, signature.borrow, signature.codegenAttributes,
         input.optimizationBody, signature.noAmbientStorage});
  };
  for (const auto &input : exports)
    bindOne(input, false);
  for (const auto &input : imports)
    bindOne(input, true);
  for (const auto &function : program.mir().functionInstances())
    if (requiresScalarImportBinding(function) &&
        !program.packageEntries().contains(function.id) &&
        !program.compiledScalarBinding(function.id))
      throw std::invalid_argument(
          "unbound GTI declaration in compiled scalar unit");
  auto errors = verifyCompiledScalarUnit(program);
  if (!errors.empty())
    throw std::invalid_argument(errors.front());
  if (loweredProgramSealValidation())
    program.constructionSeal_ = lowered_detail::constructionSeal(program);
  return program;
}
void CompiledScalarUnitBuilder::addRelations(
    const LoweredProgram &bound,
    std::span<CompiledScalarSignature> signatures) {
  for (const auto &binding : bound.compiledScalarBindings())
    if (!binding.imported)
      for (auto &signature : signatures)
        if (signature.key == binding.key)
          signature.relationPositions = relationPositions(
              bound.mir(), *bound.mir().findFunctionInstance(binding.function));
}
LoweredProgram CompiledScalarUnitBuilder::bindExports(
    LoweredProgram program, SourceUnitId root,
    std::span<const CompiledScalarSignature> signatures) const {
  if (signatures.empty())
    throw std::invalid_argument("compiled library has no exports");
  std::vector<CompiledScalarImport> scoped;
  for (const auto &signature : signatures)
    scoped.push_back({signature, root});
  return bindScoped(std::move(program), scoped, {});
}
LoweredProgram CompiledScalarUnitBuilder::bindImports(
    LoweredProgram program,
    std::span<const CompiledScalarImport> imports) const {
  return bindScoped(std::move(program), {}, imports);
}
LoweredProgram CompiledScalarUnitBuilder::bindCombined(
    LoweredProgram program, SourceUnitId root,
    std::span<const CompiledScalarSignature> exports,
    std::span<const CompiledScalarImport> imports) const {
  if (exports.empty())
    throw std::invalid_argument("compiled library has no exports");
  std::vector<CompiledScalarImport> scoped;
  for (const auto &signature : exports)
    scoped.push_back({signature, root});
  return bindScoped(std::move(program), scoped, imports);
}
LoweredProgram
CompiledScalarUnitBuilder::bind(LoweredProgram program,
                                std::span<const std::string> keys,
                                bool producer) const {
  std::vector<CompiledScalarImport> scoped;
  for (const auto &key : keys) {
    const auto record = readPersistentFunctionKey(key);
    SourceUnitId source = 0;
    for (const auto &declaration : program.declarations()) {
      const auto *d =
          std::get_if<LoweredFunctionDeclaration>(&declaration.payload);
      if (!d || d->qualifiedName != record.qualifiedName ||
          d->parameters.size() != record.parameters.size())
        continue;
      bool matches = true;
      for (std::size_t i = 0; i < d->parameters.size(); ++i)
        matches &= d->parameters[i].type == record.parameters[i];
      if (!matches)
        continue;
      if (source && source != d->sourceUnit)
        throw std::invalid_argument("ambiguous compiled scalar source unit");
      source = d->sourceUnit;
    }
    if (!source)
      throw std::invalid_argument("compiled scalar declaration is absent");
    scoped.push_back({{key, SemanticType::Int32}, source});
  }
  return producer ? bindScoped(std::move(program), scoped,
                               std::span<const CompiledScalarImport>{})
                  : bindScoped(std::move(program),
                               std::span<const CompiledScalarImport>{}, scoped);
}
} // namespace lang
