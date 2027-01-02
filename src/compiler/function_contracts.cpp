#include "gti/function_contracts.h"

#include "diagnostic_registry.h"
#include "gti/build_identity_config.h"
#include "gti/frontend.h"
#include "gti/lexer.h"
#include "semantic_spelling.h"

#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <map>
#include <set>
#include <span>
#include <tuple>
#include <type_traits>

namespace lang {
namespace {

constexpr std::size_t maxModules = 256;
constexpr std::size_t maxContracts = 4096;
constexpr unsigned maxTypeDepth = 96;
constexpr std::size_t maxTypeNodes = 65536;

void frame(std::string &output, std::string_view input) {
  output += std::to_string(input.size());
  output += ':';
  output += input;
}

void number(std::string &output, std::uint64_t value) {
  frame(output, std::to_string(value));
}

std::string stableDigest(std::string_view contents) {
  return llvm::toHex(
      llvm::SHA256::hash(llvm::ArrayRef<std::uint8_t>(
          reinterpret_cast<const std::uint8_t *>(contents.data()),
          contents.size())),
      true);
}

SourceSpan entrySpan(const FrontendResult &frontend) {
  const auto *entry =
      frontend.sourceGraph.findUnit(frontend.sourceGraph.entryUnit());
  return entry ? SourceSpan{entry->path.string(), 0, 1, 1} : SourceSpan{};
}

Diagnostic discoveryError(SourceSpan span, std::string message) {
  return makeDiagnostic("GTI-S2153", DiagnosticPhase::Semantics,
                        std::move(span), std::move(message));
}

Diagnostic typeError(SourceSpan span, std::string message) {
  return makeDiagnostic("GTI-S2154", DiagnosticPhase::Semantics,
                        std::move(span), std::move(message));
}

Diagnostic compatibilityError(SourceSpan span, std::string message) {
  return makeDiagnostic("GTI-S2155", DiagnosticPhase::Semantics,
                        std::move(span), std::move(message));
}

bool checked(const FrontendResult &frontend) {
  return frontend.sourceValid && frontend.syntaxValid &&
         frontend.environmentValid && frontend.semanticValid &&
         !frontend.cancelled && !frontend.hadSuppressedDiagnostics &&
         !hasErrorDiagnostics(frontend.diagnostics);
}

std::optional<ContractNominalType>
nominal(const SourceGraph &graph, SourceUnitId unit, std::string_view name) {
  const auto *owner = graph.findUnit(unit);
  if (!owner)
    return std::nullopt;
  if (const auto *module = graph.findModule(owner->moduleId))
    return ContractNominalType{module->ownerIdentity, module->name,
                               std::string(name)};
  if (owner->standardLibraryName)
    return ContractNominalType{"std", *owner->standardLibraryName,
                               std::string(name)};
  // Standalone non-interfaces have no portable nominal type identity.
  return std::nullopt;
}

void encodeNominal(std::string &output, const ContractNominalType &type) {
  frame(output, type.package);
  frame(output, type.module);
  frame(output, type.name);
}

using NominalInfo =
    std::variant<std::monostate, const ClassTypeInfo *, const EnumTypeInfo *>;

SourceUnitId sourceUnit(NominalInfo info) {
  if (const auto *record = std::get_if<const ClassTypeInfo *>(&info))
    return (*record)->sourceUnit;
  if (const auto *enumeration = std::get_if<const EnumTypeInfo *>(&info))
    return (*enumeration)->sourceUnit;
  return 0;
}

const Token *typeNameToken(NominalInfo info) {
  if (const auto *record = std::get_if<const ClassTypeInfo *>(&info))
    return (*record)->declaration ? &(*record)->declaration->name() : nullptr;
  if (const auto *enumeration = std::get_if<const EnumTypeInfo *>(&info))
    return (*enumeration)->declaration ? &(*enumeration)->declaration->name()
                                       : nullptr;
  return nullptr;
}

std::string_view qualifiedName(NominalInfo info) {
  if (const auto *record = std::get_if<const ClassTypeInfo *>(&info))
    return (*record)->qualifiedName;
  if (const auto *enumeration = std::get_if<const EnumTypeInfo *>(&info))
    return (*enumeration)->qualifiedName;
  return {};
}

bool compilerPrivate(NominalInfo info) {
  if (const auto *record = std::get_if<const ClassTypeInfo *>(&info))
    return (*record)->compilerPrivate;
  if (const auto *enumeration = std::get_if<const EnumTypeInfo *>(&info))
    return (*enumeration)->compilerPrivate;
  return true;
}

NominalInfo nominalInfo(const SemanticModel &model, const SemanticType &type) {
  if (type.kind == SemanticType::Class) {
    if (const auto *found = model.findClassType(type.classId))
      return found;
  } else if (type.kind == SemanticType::Enum) {
    if (const auto *found = model.findEnumType(type.enumId))
      return found;
  }
  return {};
}

bool publicType(const SourceGraph &graph, NominalInfo info,
                SourceUnitId viewer) {
  const Token *name = typeNameToken(info);
  if (!name || name->generated || name->expansion || compilerPrivate(info))
    return false;
  const auto *unit = graph.findUnit(sourceUnit(info));
  if (!unit)
    return false;
  const auto *module = graph.findModule(unit->moduleId);
  if (module && module->interfaceUnit != unit->id)
    return false;
  if (!module && !unit->standardLibraryName)
    return false;
  return graph.isExported(unit->id, name->position) &&
         graph.isDeclarationVisible(viewer, unit->id, name->position);
}

void encodeRegions(std::string &output, const TypeRef &type,
                   const std::map<std::string, std::size_t> &enclosing,
                   std::size_t nextIndex);

void fieldVisibility(std::span<const StmtPtr> members, AccessModifier &access,
                     const TargetInfo &target,
                     std::map<const VariableDecl *, AccessModifier> &fields) {
  for (const auto &member : members) {
    if (const auto *specifier = stmtAs<AccessSpecifierDecl>(member.get())) {
      access = specifier->modifier();
    } else if (const auto *conditional =
                   stmtAs<ConditionalStmt>(member.get())) {
      if (const auto *branch = conditional->activeBranch(target))
        fieldVisibility(*branch, access, target, fields);
    } else if (const auto *group =
                   stmtAs<MutableFieldGroupDecl>(member.get())) {
      fieldVisibility(group->members(), access, target, fields);
    } else if (const auto *field = stmtAs<VariableDecl>(member.get())) {
      fields.emplace(field, access);
    }
  }
}

// An exact, declaration-owned representation comparison. Follow stored types
// and bases recursively, using stable names to close recursive shapes. Class,
// enum and generic IDs are allocated per analysis and do not leave this walk.
class TypeShape {
public:
  TypeShape(const SourceGraph &graph, const SemanticModel &semantics)
      : graph(graph), semantics(semantics) {}

  std::optional<std::string> fingerprint(NominalInfo info) {
    std::string shape;
    if (!appendNominal(shape, info, 0))
      return std::nullopt;
    return stableDigest(shape);
  }

private:
  using Parameters = std::map<GenericParameterId, std::size_t>;
  const SourceGraph &graph;
  const SemanticModel &semantics;
  std::map<ContractNominalType, NominalInfo> seen;
  std::size_t visitedNodes = 0;

  bool appendNominal(std::string &output, NominalInfo info, unsigned depth) {
    auto id = nominal(graph, sourceUnit(info), qualifiedName(info));
    if (!id || depth >= maxTypeDepth || ++visitedNodes > maxTypeNodes)
      return false;
    number(output, info.index());
    encodeNominal(output, *id);
    auto [it, inserted] = seen.try_emplace(std::move(*id), info);
    number(output, inserted);
    if (!inserted)
      return it->second == info;
    if (const auto *record = std::get_if<const ClassTypeInfo *>(&info))
      return appendClass(output, **record, depth + 1);
    if (const auto *enumeration = std::get_if<const EnumTypeInfo *>(&info))
      return appendEnum(output, **enumeration, depth + 1);
    return false;
  }

  bool appendParameter(std::string &output, const Parameters &parameters,
                       GenericParameterId parameter) {
    const auto found = parameters.find(parameter);
    if (found == parameters.end())
      return false;
    number(output, found->second);
    return true;
  }

  bool appendType(std::string &output, const SemanticType &type,
                  const Parameters &parameters, unsigned depth) {
    if (depth >= maxTypeDepth || ++visitedNodes > maxTypeNodes)
      return false;
    number(output, type.kind);
    number(output, static_cast<unsigned>(type.nativeCScalar));
    number(output, static_cast<unsigned>(type.referenceAccess));
    number(output, static_cast<unsigned>(type.pointerAccess));
    number(output, static_cast<unsigned>(type.signatureReceiver));
    number(output, type.arrayLength);
    if (type.arrayLengthParameterId &&
        !appendParameter(output, parameters, type.arrayLengthParameterId))
      return false;
    number(output, type.arrayLengthParameterId == 0);
    switch (type.kind) {
    case SemanticType::Class:
    case SemanticType::Enum:
      if (!appendNominal(output, nominalInfo(semantics, type), depth + 1))
        return false;
      break;
    case SemanticType::TypeParameter:
    case SemanticType::TypePack:
      if (type.projectionConcept ||
          !appendParameter(output, parameters, type.genericParameterId))
        return false;
      number(output, type.concretePack);
      break;
    case SemanticType::Unknown:
    case SemanticType::Function:
    case SemanticType::FunctionItem:
    case SemanticType::Lambda:
    case SemanticType::TypeName:
      return false;
    default:
      break;
    }
    number(output, type.arguments.size());
    for (const auto &argument : type.arguments)
      if (!appendType(output, argument, parameters, depth + 1))
        return false;
    number(output, type.valueArguments.size());
    for (const auto &value : type.valueArguments) {
      number(output, value.kind);
      if (value.expression)
        return false;
      if (value.kind == CompileTimeValue::Parameter) {
        if (!appendParameter(output, parameters, value.parameterId))
          return false;
      } else if (value.kind == CompileTimeValue::UInt64) {
        number(output, value.value);
      } else {
        return false;
      }
    }
    return true;
  }

  Parameters parameterShape(std::string &output,
                            const std::vector<GenericParameterInfo> &generic) {
    Parameters parameters;
    number(output, generic.size());
    for (const auto &parameter : generic) {
      parameters.emplace(parameter.id, parameters.size());
      number(output, parameter.value);
      number(output, parameter.pack);
      number(output, parameter.constraints);
      frame(output, parameter.constraintName ? semantic_spelling::pathSpelling(
                                                   *parameter.constraintName)
                                             : std::string{});
    }
    return parameters;
  }

  bool appendClass(std::string &output, const ClassTypeInfo &record,
                   unsigned depth) {
    // These definitions require an exact specialization catalogue in both
    // contexts. A primary's declaration alone is insufficient evidence.
    if (record.exactSpecializationPrimary || record.definitionFamilyPrimary ||
        !record.genericArgumentPatterns.empty() || !record.declaration ||
        record.declaration->isForwardDeclaration())
      return false;
    const auto parameters = parameterShape(output, record.genericParameters);
    number(output, static_cast<unsigned>(record.kind));
    number(output, record.unsafeOwned);
    number(output, record.unobservedDrop);
    number(output, record.notAcrossAwait);
    number(output, record.polymorphic);
    number(output, record.abstract);
    number(output, record.cAbiRecord);
    number(output, record.cOpaqueHandle);
    number(output, record.lifecycleBoundBorrowCarrier);
    number(output, static_cast<unsigned>(record.transferPolicy));
    number(output, static_cast<unsigned>(record.sharePolicy));
    number(output, static_cast<unsigned>(record.traits.ownership));
    number(output, static_cast<unsigned>(record.traits.drop));
    number(output, record.traits.copyable);
    number(output, record.traits.movable);
    number(output, record.traits.copyAssignable);
    number(output, record.traits.moveAssignable);
    number(output, record.traits.containsBorrowedState);
    number(output, static_cast<unsigned>(record.traits.relocation));
    number(output, record.storedReference.has_value());
    if (record.storedReference) {
      number(output, static_cast<unsigned>(record.storedReference->access));
      if (!appendType(output, record.storedReference->type, parameters, depth))
        return false;
    }

    std::map<std::string, std::size_t> lifetimeNames;
    for (const auto &parameter : record.declaration->lifetimeParameters())
      lifetimeNames.try_emplace(parameter.name.lexeme, lifetimeNames.size());
    number(output, lifetimeNames.size());
    number(output, record.bases.size());
    for (const auto &base : record.bases) {
      number(output, base.interface);
      frame(output, base.syntax && base.syntax->access
                        ? base.syntax->access->lexeme
                        : "");
      if (base.syntax)
        encodeRegions(output, base.syntax->type, lifetimeNames,
                      lifetimeNames.size());
      if (!appendType(output, base.type, parameters, depth))
        return false;
    }
    std::map<const VariableDecl *, AccessModifier> visibility;
    AccessModifier defaultAccess = record.kind == ClassKind::Class
                                       ? AccessModifier::Private
                                       : AccessModifier::Public;
    fieldVisibility(record.declaration->members(), defaultAccess,
                    semantics.analysisSeal().target, visibility);
    number(output, record.fields.size());
    for (const auto &field : record.fields) {
      const auto access = visibility.find(field.declaration);
      if (access == visibility.end())
        return false;
      frame(output, field.declaration->name().lexeme);
      number(output, static_cast<unsigned>(access->second));
      number(output, field.declaration->isMutable());
      number(output, field.staticText);
      encodeRegions(output, field.declaration->type(), lifetimeNames,
                    lifetimeNames.size());
      if (!appendType(output, field.type, parameters, depth))
        return false;
    }
    return true;
  }

  bool appendEnum(std::string &output, const EnumTypeInfo &record,
                  unsigned depth) {
    const auto parameters = parameterShape(output, record.genericParameters);
    number(output, record.payload);
    if (!appendType(output, record.underlyingType, parameters, depth))
      return false;
    number(output, record.enumerators.size());
    for (const auto &enumerator : record.enumerators) {
      frame(output,
            enumerator.declaration ? enumerator.declaration->name.lexeme : "");
      number(output, enumerator.value.negative);
      number(output, enumerator.value.magnitude);
      number(output, enumerator.variantIndex);
      number(output, enumerator.payloadTypes.size());
      for (const auto &item : enumerator.payloadTypes)
        if (!appendType(output, item, parameters, depth))
          return false;
      number(output, enumerator.payloadStaticText.size());
      for (bool item : enumerator.payloadStaticText)
        number(output, item);
    }
    return true;
  }
};

class Adapter {
public:
  Adapter(const SourceGraph &graph, const SemanticModel &semantics)
      : graph(graph), semantics(semantics) {}

  std::optional<ContractType> type(const SemanticType &checkedType,
                                   SourceUnitId viewer, unsigned depth = 0) {
    if (depth >= maxTypeDepth || ++visitedNodes > maxTypeNodes)
      return std::nullopt;
    switch (checkedType.kind) {
    case SemanticType::Unknown:
    case SemanticType::TypeName:
    case SemanticType::TypeParameter:
    case SemanticType::TypePack:
    case SemanticType::Function:
    case SemanticType::FunctionItem:
    case SemanticType::Lambda:
      return std::nullopt;
    default:
      break;
    }
    ContractType result{.kind = checkedType.kind,
                        .nativeScalar = checkedType.nativeCScalar,
                        .referenceAccess = checkedType.referenceAccess,
                        .pointerAccess = checkedType.pointerAccess,
                        .receiver = checkedType.signatureReceiver,
                        .arrayLength = checkedType.arrayLength};
    SemanticType reconstructed(checkedType.kind);
    reconstructed.nativeCScalar = checkedType.nativeCScalar;
    reconstructed.referenceAccess = checkedType.referenceAccess;
    reconstructed.pointerAccess = checkedType.pointerAccess;
    reconstructed.signatureReceiver = checkedType.signatureReceiver;
    reconstructed.arrayLength = checkedType.arrayLength;
    reconstructed.arguments = checkedType.arguments;
    reconstructed.valueArguments = checkedType.valueArguments;
    if (checkedType.kind == SemanticType::Class ||
        checkedType.kind == SemanticType::Enum) {
      const auto info = nominalInfo(semantics, checkedType);
      if (!publicType(graph, info, viewer))
        return std::nullopt;
      auto name = nominal(graph, sourceUnit(info), qualifiedName(info));
      if (!name)
        return std::nullopt;
      auto found = requirements.find(*name);
      if (found == requirements.end()) {
        const auto shape = TypeShape(graph, semantics).fingerprint(info);
        if (!shape)
          return std::nullopt;
        found = requirements.emplace(*name, std::pair{info, *shape}).first;
      }
      if (found->second.first != info)
        return std::nullopt;
      result.nominal = std::move(name);
      if (checkedType.kind == SemanticType::Class) {
        if (semantics.resolveExactClassSpecialization(checkedType) !=
            checkedType)
          return std::nullopt;
        reconstructed.classId = checkedType.classId;
      } else {
        reconstructed.enumId = checkedType.enumId;
      }
    }
    for (const auto &argument : checkedType.arguments) {
      auto nested = type(argument, viewer, depth + 1);
      if (!nested)
        return std::nullopt;
      result.arguments.push_back(std::move(*nested));
    }
    for (const auto &value : checkedType.valueArguments) {
      if (value != CompileTimeValue::uint64(value.value))
        return std::nullopt;
      result.values.push_back(value.value);
    }
    return reconstructed == checkedType ? std::optional{std::move(result)}
                                        : std::nullopt;
  }

  std::optional<ContractConstant> constant(const ConstantValue &value,
                                           SourceUnitId viewer,
                                           unsigned depth = 0) {
    if (depth >= maxTypeDepth || ++visitedNodes > maxTypeNodes)
      return std::nullopt;
    return std::visit(
        [&](const auto &item) -> std::optional<ContractConstant> {
          using T = std::remove_cvref_t<decltype(item)>;
          if constexpr (std::same_as<T, ConstantText>) {
            return ContractConstant{.scalar = item.bytes()
                                                  ? std::string(*item.bytes())
                                                  : std::string{}};
          } else if constexpr (std::same_as<T, ConstantEnum>) {
            auto enumeration =
                type(SemanticType::enumType(item.enumId), viewer);
            if (!enumeration)
              return std::nullopt;
            return ContractConstant{.kind = ContractConstant::Kind::Enum,
                                    .scalar = item.value,
                                    .type = std::move(enumeration)};
          } else if constexpr (std::same_as<T, ConstantAggregateValue>) {
            if (!item.value)
              return std::nullopt;
            return aggregate(*item.value, viewer, depth + 1);
          } else {
            return ContractConstant{.scalar = item};
          }
        },
        value);
  }

  std::vector<ContractTypeRequirement> typeRequirements() const {
    std::vector<ContractTypeRequirement> output;
    for (const auto &[identity, entry] : requirements)
      output.push_back({identity, entry.second});
    return output;
  }

private:
  const SourceGraph &graph;
  const SemanticModel &semantics;
  std::size_t visitedNodes = 0;
  std::map<ContractNominalType, std::pair<NominalInfo, std::string>>
      requirements;

  std::optional<ContractConstant> aggregate(const ConstantAggregate &object,
                                            SourceUnitId viewer,
                                            unsigned depth) {
    ContractConstant result;
    switch (object.kind) {
    case ConstantAggregateKind::Array:
      result.kind = ContractConstant::Kind::Array;
      break;
    case ConstantAggregateKind::Object:
      result.kind = ContractConstant::Kind::Object;
      break;
    case ConstantAggregateKind::PayloadEnum:
      result.kind = ContractConstant::Kind::PayloadEnum;
      result.variant = object.variant;
      break;
    default:
      return std::nullopt;
    }
    if (object.exactType) {
      result.type = type(*object.exactType, viewer);
      if (!result.type)
        return std::nullopt;
    } else if (object.kind != ConstantAggregateKind::Array) {
      return std::nullopt;
    }
    if (object.packedBytes) {
      if (object.packedBytes->size() > maxTypeNodes - visitedNodes)
        return std::nullopt;
      for (unsigned char byte : *object.packedBytes) {
        ++visitedNodes;
        result.elements.push_back(
            {.scalar =
                 ConstantInteger{.magnitude = byte, .domain = {.width = 8}}});
      }
    }
    for (const auto &item : object.elements) {
      auto projected = constant(item, viewer, depth);
      if (!projected)
        return std::nullopt;
      result.elements.push_back(std::move(*projected));
    }
    for (const auto &field : object.fields) {
      const auto *symbol = semantics.database().findSymbol(field.symbol);
      if (!symbol)
        return std::nullopt;
      auto projected = constant(field.value, viewer, depth);
      if (!projected)
        return std::nullopt;
      result.names.push_back(symbol->name);
      result.elements.push_back(std::move(*projected));
    }
    return result;
  }
};

template <typename Visitor>
void visitNamespaceDeclarations(std::span<const StmtPtr> statements,
                                const TargetInfo &target,
                                const Visitor &visit) {
  for (const auto &statement : statements) {
    if (const auto *scope = stmtAs<NamespaceDecl>(statement.get())) {
      visitNamespaceDeclarations(scope->declarations(), target, visit);
    } else if (const auto *conditional =
                   stmtAs<ConditionalStmt>(statement.get())) {
      if (const auto *branch = conditional->activeBranch(target))
        visitNamespaceDeclarations(*branch, target, visit);
    } else {
      visit(*statement);
    }
  }
}

std::span<const StmtPtr> moduleDeclarations(const FrontendResult &frontend,
                                            const SourceModule &module) {
  const auto *unit = frontend.sourceGraph.findUnit(module.interfaceUnit);
  const auto declarations =
      std::span<const StmtPtr>(frontend.program.declarations());
  if (!unit || unit->declarationStart > declarations.size() ||
      unit->declarationCount > declarations.size() - unit->declarationStart)
    return {};
  return declarations.subspan(unit->declarationStart, unit->declarationCount);
}

const SourceModule *selectModule(const FrontendResult &frontend,
                                 std::string_view name,
                                 std::vector<Diagnostic> &diagnostics) {
  const auto &graph = frontend.sourceGraph;
  const SourceUnitId entry = graph.entryUnit();
  std::set<ModuleId> direct;
  std::set<ModuleId> canonical;
  if (const auto *module = graph.findModule(graph.moduleForUnit(entry));
      module && module->interfaceUnit == entry && module->name == name)
    canonical.insert(module->id);
  for (const auto &import : graph.imports()) {
    if (import.requester != entry || !import.target)
      continue;
    const auto *module = graph.findModule(graph.moduleForUnit(*import.target));
    if (!module || module->interfaceUnit != *import.target)
      continue;
    if (import.spelling == name)
      direct.insert(module->id);
    if (module->name == name)
      canonical.insert(module->id);
  }
  const auto &candidates = direct.empty() ? canonical : direct;
  if (candidates.size() == 1)
    return graph.findModule(*candidates.begin());
  diagnostics.push_back(discoveryError(
      entrySpan(frontend),
      candidates.empty()
          ? "Contract module '" + std::string(name) +
                "' is not a directly selected interface."
          : "Contract module '" + std::string(name) +
                "' is ambiguous. Use the authored direct import spelling."));
  return nullptr;
}

const ClassTypeInfo *selectAttribute(const FrontendResult &frontend,
                                     const SourceModule &module,
                                     std::string_view name) {
  const ClassTypeInfo *found = nullptr;
  bool conflict = false;
  visitNamespaceDeclarations(
      moduleDeclarations(frontend, module),
      frontend.semantics.analysisSeal().target, [&](const Stmt &statement) {
        const auto *declaration = stmtAs<ClassDecl>(&statement);
        if (!declaration || !std::ranges::any_of(declaration->attributes(),
                                                 [](const auto &attr) {
                                                   return attr.name.lexeme ==
                                                          "attribute";
                                                 }))
          return;
        const auto *info = frontend.semantics.findClassType(*declaration);
        if (!info || info->sourceUnit != module.interfaceUnit ||
            info->qualifiedName != name ||
            !publicType(frontend.sourceGraph, NominalInfo{info},
                        frontend.sourceGraph.entryUnit()))
          return;
        if (found && found->id != info->id)
          conflict = true;
        found = info;
      });
  return conflict ? nullptr : found;
}

void encodeType(std::string &output, const ContractType &type) {
  number(output, type.kind);
  number(output, static_cast<unsigned>(type.nativeScalar));
  number(output, static_cast<unsigned>(type.referenceAccess));
  number(output, static_cast<unsigned>(type.pointerAccess));
  number(output, static_cast<unsigned>(type.receiver));
  number(output, type.arrayLength);
  number(output, type.nominal.has_value());
  if (type.nominal)
    encodeNominal(output, *type.nominal);
  number(output, type.arguments.size());
  for (const auto &argument : type.arguments)
    encodeType(output, argument);
  number(output, type.values.size());
  for (auto value : type.values)
    number(output, value);
}

void encodeRegions(std::string &output, const TypeRef &type,
                   const std::map<std::string, std::size_t> &enclosing,
                   std::size_t nextIndex) {
  auto names = enclosing;
  number(output, type.lifetimeBinder.has_value());
  if (type.lifetimeBinder) {
    number(output, type.lifetimeBinder->parameters.size());
    for (const auto &parameter : type.lifetimeBinder->parameters)
      names[parameter.name.lexeme] = nextIndex++;
  }
  const auto encodeName = [&](std::string_view name) {
    if (const auto found = names.find(std::string(name)); found != names.end())
      frame(output, "$" + std::to_string(found->second));
    else
      frame(output, name);
  };
  number(output, type.referenceLifetime.has_value());
  if (type.referenceLifetime)
    encodeName(type.referenceLifetime->name.lexeme);
  number(output, type.lifetimeArguments.size());
  for (const auto &argument : type.lifetimeArguments)
    encodeName(argument.name.last().lexeme);
  number(output, bool(type.qualifiedOwner));
  if (type.qualifiedOwner)
    encodeRegions(output, *type.qualifiedOwner, names, nextIndex);
  number(output, type.arguments.size());
  for (const auto &argument : type.arguments)
    encodeRegions(output, argument, names, nextIndex);
}

std::string declarationRegions(const FunctionDecl &declaration) {
  std::string encoded = "region-v1";
  std::map<std::string, std::size_t> names;
  for (const auto &parameter : declaration.lifetimeParameters())
    names.try_emplace(parameter.name.lexeme, names.size());
  number(encoded, names.size());
  for (const auto &parameter : declaration.parameters())
    encodeRegions(encoded, parameter.type, names, names.size());
  encodeRegions(encoded, declaration.returnType(), names, names.size());
  const auto appendRelations = [&](const auto &relations) {
    number(encoded, relations.size());
    for (const auto &relation : relations) {
      frame(encoded, relation.name.last().lexeme);
      number(encoded, relation.lifetimeArguments.size());
      for (const auto &argument : relation.lifetimeArguments) {
        const auto found = names.find(argument.name.last().lexeme);
        if (found == names.end())
          frame(encoded, argument.name.last().lexeme);
        else
          frame(encoded, "$" + std::to_string(found->second));
      }
    }
  };
  if (declaration.requiresClause()) {
    const auto &expression = declaration.requiresClause()->expression;
    appendRelations(expression.lifetimeRequirements);
    number(encoded, expression.lifetimeAlternatives.size());
    for (const auto &alternative : expression.lifetimeAlternatives)
      appendRelations(alternative);
  } else {
    number(encoded, 0);
    number(encoded, 0);
  }
  return encoded;
}

// The provider reuses the written signature, including its compiler-owned
// effect and region syntax, but cannot republish the producer's marker.
std::string providerSignatureSource(const FrontendResult &frontend,
                                    const FunctionDecl &declaration) {
  if (!declaration.extent() || declaration.isMacro() ||
      declaration.isStatic() || declaration.hasCLinkage() ||
      declaration.definitionOwner() || declaration.operatorName() ||
      declaration.runtimeBinding() || declaration.name().lexeme == "main" ||
      std::ranges::any_of(declaration.parameters(), [](const auto &parameter) {
        return parameter.hasDefault() || parameter.pack.has_value();
      }))
    return {};
  const auto &extent = *declaration.extent();
  const auto *source = frontend.sources.find(extent.source);
  if (!source || extent.end > source->size() || extent.start >= extent.end)
    return {};
  std::size_t end = extent.end;
  if (const auto &body = declaration.body()) {
    if (!body->extent() || body->extent()->source != extent.source)
      return {};
    end = body->extent()->start;
  } else if ((*source)[--end] != ';') {
    return {};
  }
  if (end <= extent.start || end > extent.end)
    return {};
  std::string signature = source->substr(extent.start, end - extent.start);
  Lexer lexer;
  const auto tokens = lexer.scan(signature, extent.source);
  if (lexer.hadError())
    return {};
  std::set<std::size_t> excluded;
  for (const auto &attribute : declaration.declarationAttributes())
    excluded.insert(attribute.open.position);
  const auto *environment = declaration.environmentAttribute();
  for (std::size_t i = 0; i + 2 < tokens.size(); ++i) {
    if (tokens[i].kind != TokenKind::LEFT_BRACKET ||
        tokens[i + 1].kind != TokenKind::LEFT_BRACKET)
      continue;
    if (!excluded.contains(extent.start + tokens[i].position) &&
        (!environment ||
         environment->name.position != extent.start + tokens[i + 2].position))
      continue;
    const auto first = tokens[i].position;
    auto group = balancedSyntax(tokens, i);
    if (!group.complete)
      return {};
    i = group.end;
    const auto end = tokens[i].position + tokens[i].lexeme.size();
    std::fill(signature.begin() + static_cast<std::ptrdiff_t>(first),
              signature.begin() + static_cast<std::ptrdiff_t>(end), ' ');
  }
  if (!declaration.exportKeyword())
    signature.insert(0, "export ");
  return signature;
}

std::optional<FunctionContract>
projectFunction(const FrontendResult &frontend, const SemanticModel &semantics,
                const SourceModule &module, const FunctionInfo &info,
                const std::vector<ResolvedDeclarationAttribute> &attributes,
                Adapter &adapter, std::vector<Diagnostic> &diagnostics) {
  const auto &declaration = *info.declaration;
  const auto source = tokenSpan(declaration.name());
  FunctionContract output{
      .owner = {module.ownerIdentity, module.name, info.qualifiedName},
      .async = info.isAsync,
      .requiresUnsafe = info.requiresUnsafe,
      .constexprFunction = info.constexprFunction,
      .neverReturns = info.neverReturns,
      .tracksCaller = info.tracksCaller,
      .discardableResult = info.discardableResult,
      .source = source,
      .hasSourceImplementation = info.bodyDeclaration()->body() != nullptr};
  const auto resultType =
      info.isAsync ? info.asyncResultType() : info.returnType;
  auto result = adapter.type(resultType, module.interfaceUnit);
  if (!result) {
    diagnostics.push_back(
        typeError(tokenSpan(declaration.returnType().name.last()),
                  "Contract '" + info.qualifiedName +
                      "' has a result type without a portable, public checked "
                      "declaration."));
    return std::nullopt;
  }
  output.result = std::move(*result);
  if (declaration.parameters().size() != info.parameterTypes.size()) {
    diagnostics.push_back(
        typeError(source, "Contract requires a fixed checked parameter list."));
    return std::nullopt;
  }
  std::string identity = "gti-function-v1";
  encodeNominal(identity, output.owner);
  number(identity, info.parameterTypes.size());
  output.signature = info.qualifiedName + '(';
  for (std::size_t index = 0; index < info.parameterTypes.size(); ++index) {
    const auto &parameter = declaration.parameters()[index];
    auto type = adapter.type(info.parameterTypes[index], module.interfaceUnit);
    if (!type) {
      diagnostics.push_back(
          typeError(tokenSpan(parameter.sourceAnchor()),
                    "Contract '" + info.qualifiedName +
                        "' has a parameter type without a portable, public "
                        "checked declaration."));
      return std::nullopt;
    }
    encodeType(identity, *type);
    if (index != 0)
      output.signature += ", ";
    const auto spelling =
        semantic_spelling::typeSpelling(semantics, info.parameterTypes[index]);
    output.signature += spelling;
    output.parameters.push_back({parameter.name.lexeme, std::move(*type),
                                 parameter.hasDefault(), spelling});
  }
  output.resultSpelling =
      semantic_spelling::typeSpelling(semantics, resultType);
  output.signature += ") -> " + output.resultSpelling;
  output.identity = stableDigest(identity);
  output.borrow.origin = info.returnBorrowOrigin;
  output.borrow.explicitOrigin = info.explicitReturnBorrowOrigin;
  output.borrow.access = info.returnBorrowAccess;
  output.borrow.parameters = info.returnBorrowParameters;
  if (output.borrow.parameters.empty() &&
      info.returnBorrowOrigin == BorrowOriginKind::Argument)
    output.borrow.parameters.push_back(info.returnBorrowParameter);
  output.borrow.storedOnlyParameters = info.storedOnlyResultParameters;
  output.borrow.unborrowedParameters = declaration.unborrowedParameters();
  output.borrow.stores = info.declaredStores;
  output.borrow.regions = declarationRegions(declaration);
  if (const auto *unit = frontend.sourceGraph.findUnit(module.interfaceUnit)) {
    const auto restriction = std::ranges::find_if(
        unit->environmentDeclarations,
        [&](const EnvironmentDeclaration &entry) {
          return entry.available && entry.declaration == source;
        });
    if (restriction != unit->environmentDeclarations.end())
      output.availability = restriction->roles;
  }
  for (const auto &attribute : attributes) {
    auto attrType = adapter.type(attribute.exactType, module.interfaceUnit);
    auto value = adapter.constant(attribute.value, module.interfaceUnit);
    if (!attrType || !attrType->nominal || !value) {
      diagnostics.push_back(typeError(
          attribute.span, "Contract attribute has a type or value without a "
                          "portable checked representation."));
      return std::nullopt;
    }
    output.attributes.push_back(
        {std::move(*attrType->nominal), std::move(*value), attribute.span});
  }
  std::ranges::sort(output.attributes, {}, &FunctionContractAttribute::type);
  return output;
}

using llvm::json::Array;
using llvm::json::Object;
using llvm::json::Value;

Object jsonNominal(const ContractNominalType &type) {
  return Object{
      {"package", type.package}, {"module", type.module}, {"name", type.name}};
}

Object jsonSpan(const SourceSpan &span) {
  return Object{{"file", span.source},
                {"start", span.start},
                {"end", span.end},
                {"line", span.line}};
}

std::string_view typeKind(SemanticType::Kind kind) {
  switch (kind) {
  case SemanticType::Void:
    return "void";
  case SemanticType::Int8:
    return "int8";
  case SemanticType::Int16:
    return "int16";
  case SemanticType::Int32:
    return "int32";
  case SemanticType::Int64:
    return "int64";
  case SemanticType::UInt8:
    return "uint8";
  case SemanticType::UInt16:
    return "uint16";
  case SemanticType::UInt32:
    return "uint32";
  case SemanticType::UInt64:
    return "uint64";
  case SemanticType::Float:
    return "float";
  case SemanticType::Double:
    return "double";
  case SemanticType::Bool:
    return "bool";
  case SemanticType::Char:
    return "char";
  case SemanticType::StringView:
    return "string_view";
  case SemanticType::CString:
    return "cstring";
  case SemanticType::NullPtr:
    return "nullptr";
  case SemanticType::RawPointer:
    return "pointer";
  case SemanticType::Array:
    return "array";
  case SemanticType::Class:
    return "class";
  case SemanticType::Enum:
    return "enum";
  case SemanticType::Reference:
    return "reference";
  case SemanticType::UniqueOwner:
    return "unique";
  case SemanticType::SharedPointer:
    return "shared";
  case SemanticType::NativeFunction:
    return "native_function";
  case SemanticType::FunctionSignature:
    return "signature";
  default:
    return "unknown";
  }
}

Object jsonType(const ContractType &type) {
  Object output{{"kind", std::string(typeKind(type.kind))}};
  if (type.nominal)
    output["nominal"] = jsonNominal(*type.nominal);
  if (!type.arguments.empty()) {
    Array arguments;
    for (const auto &argument : type.arguments)
      arguments.push_back(jsonType(argument));
    output["arguments"] = std::move(arguments);
  }
  if (!type.values.empty()) {
    Array values;
    for (auto value : type.values)
      values.push_back(value);
    output["values"] = std::move(values);
  }
  if (type.kind == SemanticType::Array)
    output["length"] = type.arrayLength;
  if (type.nativeScalar != NativeCScalarKind::None)
    output["native_scalar"] = static_cast<unsigned>(type.nativeScalar);
  if (type.kind == SemanticType::Reference)
    output["mutable"] = type.referenceAccess == AccessMode::Mutable;
  if (type.kind == SemanticType::RawPointer)
    output["mutable"] = type.pointerAccess == AccessMode::Mutable;
  if (type.kind == SemanticType::FunctionSignature)
    output["receiver"] = static_cast<unsigned>(type.receiver);
  return output;
}

Object jsonConstant(const ContractConstant &value) {
  Object output;
  if (value.type)
    output["type"] = jsonType(*value.type);
  if (value.kind == ContractConstant::Kind::Array ||
      value.kind == ContractConstant::Kind::Object ||
      value.kind == ContractConstant::Kind::PayloadEnum) {
    Array values;
    for (std::size_t index = 0; index < value.elements.size(); ++index) {
      Object item = jsonConstant(value.elements[index]);
      if (index < value.names.size())
        item["name"] = value.names[index];
      values.push_back(std::move(item));
    }
    if (value.kind == ContractConstant::Kind::Object) {
      output["kind"] = "object";
      output["fields"] = std::move(values);
    } else {
      output["kind"] = value.kind == ContractConstant::Kind::Array
                           ? "array"
                           : "payload_enum";
      output["elements"] = std::move(values);
    }
    if (value.kind == ContractConstant::Kind::PayloadEnum)
      output["variant"] = value.variant;
    return output;
  }
  std::visit(
      [&](const auto &item) {
        using T = std::remove_cvref_t<decltype(item)>;
        if constexpr (std::same_as<T, ConstantInteger>) {
          output["kind"] =
              value.kind == ContractConstant::Kind::Enum ? "enum" : "integer";
          output["negative"] = item.negative;
          output["magnitude"] = item.magnitude;
          output["width"] = static_cast<unsigned>(item.domain.width);
          output["signed"] = item.domain.signedValue;
        } else if constexpr (std::same_as<T, BinaryFloat>) {
          output["kind"] = "float";
          output["bits"] = item.bits;
          output["width"] = binaryFloatWidth(item.format).value_or(0);
        } else if constexpr (std::same_as<T, CharacterLiteral>) {
          output["kind"] = "char";
          output["value"] = static_cast<unsigned>(item.value);
        } else if constexpr (std::same_as<T, std::string>) {
          output["kind"] = "text";
          if (llvm::json::isUTF8(item))
            output["value"] = item;
          else
            output["bytes_hex"] = llvm::toHex(item, true);
        } else if constexpr (std::same_as<T, bool>) {
          output["kind"] = "bool";
          output["value"] = item;
        } else {
          output["kind"] = "null";
        }
      },
      value.scalar);
  return output;
}

Array jsonNumbers(const std::vector<std::size_t> &numbers) {
  Array output;
  for (auto value : numbers)
    output.push_back(value);
  return output;
}

Object jsonFunction(const FunctionContract &function, bool origins) {
  Array parameters, attributes, availability, stores;
  for (const auto &parameter : function.parameters)
    parameters.push_back(Object{{"name", parameter.name},
                                {"type", jsonType(parameter.type)},
                                {"has_default", parameter.hasDefault}});
  for (const auto &attribute : function.attributes) {
    Object record{{"type", jsonNominal(attribute.type)},
                  {"value", jsonConstant(attribute.value)}};
    if (origins)
      record["source"] = jsonSpan(attribute.source);
    attributes.push_back(std::move(record));
  }
  for (const auto &role : function.availability)
    availability.push_back(role);
  for (const auto &store : function.borrow.stores)
    stores.push_back(Object{{"source", store.source},
                            {"destination", store.destination},
                            {"assumed", store.assumed},
                            {"permitted", store.permitted},
                            {"referent", store.referent}});
  Object borrow{
      {"origin", static_cast<unsigned>(function.borrow.origin)},
      {"mutable", function.borrow.access == AccessMode::Mutable},
      {"explicit", function.borrow.explicitOrigin},
      {"parameters", jsonNumbers(function.borrow.parameters)},
      {"stored_only", jsonNumbers(function.borrow.storedOnlyParameters)},
      {"unborrowed", jsonNumbers(function.borrow.unborrowedParameters)},
      {"stores", std::move(stores)},
      {"regions", function.borrow.regions}};
  Object record{{"package", function.owner.package},
                {"module", function.owner.module},
                {"name", function.owner.name},
                {"signature", function.signature},
                {"identity", function.identity},
                {"parameters", std::move(parameters)},
                {"result", jsonType(function.result)},
                {"async", function.async},
                {"unsafe", function.requiresUnsafe},
                {"constexpr", function.constexprFunction},
                {"never_returns", function.neverReturns},
                {"tracks_caller", function.tracksCaller},
                {"discardable_result", function.discardableResult},
                {"borrow", std::move(borrow)},
                {"attributes", std::move(attributes)},
                {"availability", std::move(availability)}};
  if (origins)
    record["source"] = jsonSpan(function.source);
  return record;
}

Object jsonSnapshot(const FunctionContractSnapshot &snapshot, bool origins) {
  Array functions, types, modules;
  for (const auto &item : snapshot.modules)
    modules.push_back(
        Object{{"package", item.package}, {"module", item.module}});
  for (const auto &type : snapshot.types)
    types.push_back(
        Object{{"identity", jsonNominal(type.type)}, {"shape", type.shape}});
  for (const auto &function : snapshot.functions)
    functions.push_back(jsonFunction(function, origins));
  Object result{{"version", snapshot.version},
                {"environment", snapshot.environment},
                {"toolchain", snapshot.toolchain},
                {"marker", jsonNominal(snapshot.marker)},
                {"modules", std::move(modules)},
                {"functions", std::move(functions)},
                {"types", std::move(types)}};
  if (origins)
    result["key"] = snapshot.key;
  return result;
}

std::string render(Object object) {
  std::string result;
  llvm::raw_string_ostream stream(result);
  stream << Value(std::move(object));
  return result;
}

std::string toolchainIdentity() {
  return GTI_COMPILER_SOURCE_COMMIT ":" GTI_COMPILER_SOURCE_STATE;
}

using ConsumerTypes = std::map<ContractNominalType, std::vector<NominalInfo>>;

std::optional<SemanticType> rebind(const ContractType &contract,
                                   const ConsumerTypes &types,
                                   const SemanticModel &semantics,
                                   unsigned depth = 0) {
  if (depth >= maxTypeDepth)
    return std::nullopt;
  SemanticType result(contract.kind);
  result.nativeCScalar = contract.nativeScalar;
  result.referenceAccess = contract.referenceAccess;
  result.pointerAccess = contract.pointerAccess;
  result.signatureReceiver = contract.receiver;
  result.arrayLength = contract.arrayLength;
  if (contract.nominal) {
    const auto found = types.find(*contract.nominal);
    if (found == types.end() || found->second.size() != 1)
      return std::nullopt;
    const auto info = found->second.front();
    if (const auto *record = std::get_if<const ClassTypeInfo *>(&info)) {
      if (contract.kind != SemanticType::Class)
        return std::nullopt;
      result.classId = (*record)->id;
    } else if (const auto *enumeration =
                   std::get_if<const EnumTypeInfo *>(&info)) {
      if (contract.kind != SemanticType::Enum)
        return std::nullopt;
      result.enumId = (*enumeration)->id;
    } else {
      return std::nullopt;
    }
  } else if (contract.kind == SemanticType::Class ||
             contract.kind == SemanticType::Enum) {
    return std::nullopt;
  }
  for (const auto &argument : contract.arguments) {
    auto rebound = rebind(argument, types, semantics, depth + 1);
    if (!rebound)
      return std::nullopt;
    result.arguments.push_back(std::move(*rebound));
  }
  for (auto value : contract.values)
    result.valueArguments.push_back(CompileTimeValue::uint64(value));
  if (result.kind == SemanticType::Class &&
      semantics.resolveExactClassSpecialization(result) != result)
    return std::nullopt;
  return result;
}

bool rebindConstant(const ContractConstant &value, const ConsumerTypes &types,
                    const SemanticModel &semantics) {
  if (value.type && !rebind(*value.type, types, semantics))
    return false;
  return std::ranges::all_of(value.elements, [&](const auto &element) {
    return rebindConstant(element, types, semantics);
  });
}

} // namespace

FunctionContractResult
discoverFunctionContracts(const FrontendResult &frontend,
                          const FunctionContractQuery &query) {
  FunctionContractResult result;
  if (!checked(frontend)) {
    result.diagnostics.push_back(discoveryError(
        entrySpan(frontend), "Contract discovery needs a checked interface."));
    return result;
  }
  if (query.modules.empty() || query.modules.size() > maxModules ||
      query.attributeModule.empty() || query.attributeName.empty()) {
    result.diagnostics.push_back(discoveryError(
        entrySpan(frontend),
        "Select between one and 256 interfaces and one declared attribute."));
    return result;
  }
  const SourceModule *const attributeModule =
      selectModule(frontend, query.attributeModule, result.diagnostics);
  if (!attributeModule)
    return result;
  const auto *marker =
      selectAttribute(frontend, *attributeModule, query.attributeName);
  if (!marker) {
    result.diagnostics.push_back(discoveryError(
        entrySpan(frontend),
        "Contract marker '" + query.attributeName +
            "' must name an exported declared attribute in interface '" +
            attributeModule->name + "'."));
    return result;
  }

  std::map<std::pair<std::string, std::string>, const SourceModule *> selected;
  for (const auto &name : query.modules) {
    if (const auto *module = selectModule(frontend, name, result.diagnostics))
      selected.try_emplace(std::pair{module->ownerIdentity, module->name},
                           module);
  }
  if (!result.diagnostics.empty())
    return result;

  FunctionContractSnapshot snapshot{
      .environment = frontend.sourceGraph.selectedEnvironment(),
      .toolchain = toolchainIdentity(),
      .marker = {attributeModule->ownerIdentity, attributeModule->name,
                 query.attributeName}};
  Adapter adapter(frontend.sourceGraph, frontend.semantics);
  if (!adapter.type(SemanticType::classType(marker->id),
                    attributeModule->interfaceUnit)) {
    result.diagnostics.push_back(
        typeError(tokenSpan(marker->declaration->name()),
                  "Contract marker needs a portable, public checked type."));
    return result;
  }
  std::map<std::string, FunctionId> identities;
  std::optional<std::map<FunctionId, std::vector<SourceSpan>>> originalSites;
  for (const auto &[owner, module] : selected) {
    snapshot.modules.push_back({owner.first, owner.second, {}});
    visitNamespaceDeclarations(
        moduleDeclarations(frontend, *module),
        frontend.semantics.analysisSeal().target, [&](const Stmt &statement) {
          if (!result.diagnostics.empty())
            return;
          const auto *declaration = stmtAs<FunctionDecl>(&statement);
          if (!declaration || declaration->name().generated ||
              declaration->name().expansion ||
              !frontend.sourceGraph.isExported(module->interfaceUnit,
                                               declaration->name().position))
            return;
          const auto *info = frontend.semantics.findFunction(*declaration);
          if (!info || info->declaration != declaration ||
              info->sourceUnit != module->interfaceUnit)
            return;
          const auto *attributes =
              frontend.semantics.findDeclarationAttributes(*declaration);
          if (!attributes ||
              !std::ranges::any_of(*attributes, [&](const auto &attr) {
                return attr.type == marker->id;
              }))
            return;
          if (snapshot.functions.size() >= maxContracts) {
            result.diagnostics.push_back(
                discoveryError(tokenSpan(declaration->name()),
                               "Contract selection exceeds 4096 functions."));
            return;
          }
          auto function =
              projectFunction(frontend, frontend.semantics, *module, *info,
                              *attributes, adapter, result.diagnostics);
          if (!function)
            return;
          function->signatureSource =
              providerSignatureSource(frontend, *declaration);
          if (!originalSites) {
            auto &sites = originalSites.emplace();
            visitNamespaceDeclarations(
                frontend.program.declarations(),
                frontend.semantics.analysisSeal().target,
                [&](const Stmt &statement) {
                  if (const auto *candidate = stmtAs<FunctionDecl>(&statement))
                    if (const auto *resolved =
                            frontend.semantics.findFunction(*candidate))
                      sites[resolved->id].push_back(
                          tokenSpan(candidate->name()));
                });
          }
          function->originalDeclarations = (*originalSites)[info->id];
          const auto [existing, unique] =
              identities.try_emplace(function->identity, info->id);
          if (unique) {
            snapshot.functions.push_back(std::move(*function));
          } else if (existing->second != info->id) {
            result.diagnostics.push_back(discoveryError(
                function->source,
                "Two checked declarations share contract identity '" +
                    function->signature + "'."));
          }
        });
  }
  if (!result.diagnostics.empty())
    return result;
  std::ranges::sort(
      snapshot.functions, [](const auto &left, const auto &right) {
        return std::tie(left.owner, left.signature, left.identity) <
               std::tie(right.owner, right.signature, right.identity);
      });
  snapshot.types = adapter.typeRequirements();
  snapshot.key = stableDigest(render(jsonSnapshot(snapshot, false)));
  result.snapshot = std::move(snapshot);
  return result;
}

std::vector<Diagnostic>
validateFunctionContracts(const FrontendResult &consumer,
                          const FunctionContractSnapshot &snapshot) {
  std::vector<Diagnostic> diagnostics;
  const auto entry = entrySpan(consumer);
  if (!checked(consumer)) {
    diagnostics.push_back(compatibilityError(
        entry, "Contract validation needs a checked consumer interface."));
    return diagnostics;
  }
  if (snapshot.version != FunctionContractSnapshot::currentVersion ||
      snapshot.toolchain != toolchainIdentity()) {
    diagnostics.push_back(compatibilityError(
        entry,
        "Contract snapshot schema or toolchain does not match the consumer."));
    return diagnostics;
  }
  if (snapshot.key != stableDigest(render(jsonSnapshot(snapshot, false)))) {
    diagnostics.push_back(compatibilityError(
        entry, "Contract snapshot does not match its checked contents."));
    return diagnostics;
  }

  const auto &graph = consumer.sourceGraph;
  ConsumerTypes visibleTypes;
  for (const auto *declaration : consumer.semantics.declarations()) {
    NominalInfo info;
    if (const auto *record = stmtAs<ClassDecl>(declaration)) {
      if (const auto *type = consumer.semantics.findClassType(*record))
        info = type;
    } else if (const auto *enumeration = stmtAs<EnumDecl>(declaration)) {
      if (const auto *type = consumer.semantics.findEnumType(*enumeration))
        info = type;
    }
    if (!publicType(graph, info, graph.entryUnit()))
      continue;
    const auto name = nominal(graph, sourceUnit(info), qualifiedName(info));
    if (!name)
      continue;
    auto &candidates = visibleTypes[*name];
    if (std::ranges::find(candidates, info) == candidates.end())
      candidates.push_back(info);
  }
  for (const auto &requirement : snapshot.types) {
    const auto found = visibleTypes.find(requirement.type);
    const auto label = requirement.type.module + ":" + requirement.type.name;
    if (found == visibleTypes.end()) {
      diagnostics.push_back(compatibilityError(
          entry, "Contract type '" + label +
                     "' is unavailable in the consumer plan."));
      continue;
    }
    if (found->second.size() != 1) {
      diagnostics.push_back(compatibilityError(
          entry,
          "Contract type '" + label + "' is ambiguous in the consumer plan."));
      continue;
    }
    const auto info = found->second.front();
    const auto shape = TypeShape(graph, consumer.semantics).fingerprint(info);
    if (!shape || *shape != requirement.shape) {
      diagnostics.push_back(compatibilityError(
          tokenSpan(*typeNameToken(info)),
          "Contract type '" + label +
              "' is incompatible with its producer declaration."));
    }
  }
  if (!diagnostics.empty())
    return diagnostics;
  for (const auto &function : snapshot.functions) {
    const bool signature =
        rebind(function.result, visibleTypes, consumer.semantics) &&
        std::ranges::all_of(function.parameters, [&](const auto &parameter) {
          return rebind(parameter.type, visibleTypes, consumer.semantics)
              .has_value();
        });
    const bool values =
        std::ranges::all_of(function.attributes, [&](const auto &attribute) {
          return rebindConstant(attribute.value, visibleTypes,
                                consumer.semantics);
        });
    if (!signature || !values) {
      auto diagnostic = compatibilityError(
          entry, "The consumer cannot reproduce the exact types of contract '" +
                     function.signature + "'.");
      diagnostic.related.push_back(
          {function.source, "The producer declared the contract here."});
      diagnostics.push_back(std::move(diagnostic));
    }
  }
  return diagnostics;
}

std::string functionContractsJson(const FunctionContractSnapshot &snapshot) {
  return render(jsonSnapshot(snapshot, true)) + '\n';
}

std::string functionContractJson(const FunctionContract &contract) {
  return render(jsonFunction(contract, false));
}

bool currentFunctionContractSnapshot(const FunctionContractSnapshot &snapshot) {
  return snapshot.version == FunctionContractSnapshot::currentVersion &&
         snapshot.toolchain == toolchainIdentity() &&
         snapshot.key == stableDigest(render(jsonSnapshot(snapshot, false)));
}

std::vector<Diagnostic> validateGeneratedFunctionContract(
    const FrontendResult &frontend, const SemanticModel &semantics,
    const FunctionDecl &generated, const FunctionContract &producer,
    std::span<const ContractTypeRequirement> producerTypes) {
  const auto error = [&](std::string text) {
    auto diagnostic = makeDiagnostic(DiagnosticId::DeclarationGeneration,
                                     generated.name(), {std::move(text)});
    diagnostic.related.push_back(
        {producer.source, "The producer declared this contract here."});
    return std::vector<Diagnostic>{std::move(diagnostic)};
  };
  const auto *info = semantics.findFunction(generated);
  if (!info || info->declaration != &generated ||
      info->bodyDeclaration() != &generated)
    return error("The provider for '" + producer.signature +
                 "' collides with an active declaration.");
  const auto &graph = frontend.sourceGraph;
  const auto *module = graph.findModule(graph.moduleForUnit(info->sourceUnit));
  if (!module)
    return error("A generated provider must belong to a named interface.");

  Adapter adapter(graph, semantics);
  std::vector<Diagnostic> diagnostics;
  const auto actual = projectFunction(frontend, semantics, *module, *info, {},
                                      adapter, diagnostics);
  if (!actual)
    return diagnostics;
  auto expectedRecord = jsonFunction(producer, false);
  auto actualRecord = jsonFunction(*actual, false);
  expectedRecord.erase("attributes");
  expectedRecord.erase("availability");
  actualRecord.erase("attributes");
  actualRecord.erase("availability");
  if (render(std::move(expectedRecord)) != render(std::move(actualRecord)))
    return error("The provider must preserve the exact checked contract '" +
                 producer.signature + "'.");

  for (const auto &type : adapter.typeRequirements()) {
    const auto expected = std::ranges::find(producerTypes, type.type,
                                            &ContractTypeRequirement::type);
    if (expected == producerTypes.end() || type.shape != expected->shape)
      return error("Provider type '" + type.type.name +
                   "' differs from its producer declaration.");
  }
  return {};
}

} // namespace lang
