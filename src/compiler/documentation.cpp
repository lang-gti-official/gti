#include "gti/documentation.h"

#include "gti/language_queries.h"
#include "gti/lexer.h"
#include "gti/source_owner.h"

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lang {
namespace {

void collectConformanceOperations(
    const StmtList &statements,
    std::unordered_set<const FunctionDecl *> &operations) {
  for (const StmtPtr &statement : statements) {
    if (const auto *space = stmtAs<NamespaceDecl>(statement.get())) {
      collectConformanceOperations(space->declarations(), operations);
    } else if (const auto *conditional =
                   stmtAs<ConditionalStmt>(statement.get())) {
      // Only active declarations have semantic records. Collecting identities
      // from every branch cannot hide an unrelated active declaration.
      for (const ConditionalBranch &branch : conditional->branches())
        collectConformanceOperations(branch.statements, operations);
    } else if (const auto *block = stmtAs<ConformanceDecl>(statement.get())) {
      for (const StmtPtr &member : block->members())
        if (const auto *function = stmtAs<FunctionDecl>(member.get()))
          operations.insert(function);
    }
  }
}

[[nodiscard]] std::optional<DocumentationKind>
documentationKind(const SymbolRecord &symbol,
                  const SemanticOccurrence *declaration,
                  const SemanticModel &semantics) {
  switch (symbol.kind) {
  case SymbolKind::Namespace:
    return DocumentationKind::Namespace;
  case SymbolKind::NamespaceAlias:
    return DocumentationKind::NamespaceAlias;
  case SymbolKind::Concept:
    return DocumentationKind::Concept;
  case SymbolKind::TypeAlias:
    return DocumentationKind::TypeAlias;
  case SymbolKind::Class:
  case SymbolKind::Struct:
    if (declaration != nullptr && declaration->classType != nullptr) {
      if (const ClassTypeInfo *type =
              semantics.findClassType(*declaration->classType)) {
        switch (type->kind) {
        case ClassKind::Class:
          return DocumentationKind::Class;
        case ClassKind::Struct:
          return DocumentationKind::Struct;
        case ClassKind::Interface:
          return DocumentationKind::Interface;
        case ClassKind::Union:
          return DocumentationKind::Union;
        }
      }
    }
    return symbol.kind == SymbolKind::Struct ? DocumentationKind::Struct
                                             : DocumentationKind::Class;
  case SymbolKind::Enum:
    return DocumentationKind::Enum;
  case SymbolKind::Enumerator:
    return DocumentationKind::Enumerator;
  case SymbolKind::Constructor:
    return DocumentationKind::Constructor;
  case SymbolKind::Destructor:
    return DocumentationKind::Destructor;
  case SymbolKind::Function:
    return DocumentationKind::Function;
  case SymbolKind::Macro:
    return DocumentationKind::Macro;
  case SymbolKind::Method:
    return DocumentationKind::Method;
  case SymbolKind::Operator:
    return DocumentationKind::Operator;
  case SymbolKind::Field:
    return DocumentationKind::Field;
  case SymbolKind::GlobalVariable:
    return DocumentationKind::GlobalVariable;
  case SymbolKind::LocalVariable:
  case SymbolKind::Parameter:
  case SymbolKind::RequirementParameter:
  case SymbolKind::TypeParameter:
  case SymbolKind::LifetimeParameter:
  case SymbolKind::ValueParameter:
  case SymbolKind::LambdaCapture:
    return std::nullopt;
  }
  return std::nullopt;
}

// The first declaration occurrence of every symbol, in source order. Asking
// the database per symbol would scan every occurrence each time.
class DeclarationOccurrences {
public:
  explicit DeclarationOccurrences(const FrontendResult &snapshot) {
    const SemanticDatabase &database = snapshot.semantics.database();
    for (const SourceUnit &unit : snapshot.sourceGraph.sourceUnits())
      for (const SemanticOccurrence &occurrence :
           database.occurrences(unit.id)) {
        if (occurrence.symbol == 0 ||
            !hasRole(occurrence.roles, OccurrenceRole::Declaration))
          continue;
        const auto [known, added] =
            bySymbol.emplace(occurrence.symbol, &occurrence);
        if (!added && order(occurrence) < order(*known->second))
          known->second = &occurrence;
      }
  }

  [[nodiscard]] const SemanticOccurrence *find(SymbolId symbol) const {
    const auto found = bySymbol.find(symbol);
    return found == bySymbol.end() ? nullptr : found->second;
  }

private:
  [[nodiscard]] static std::tuple<SourceUnitId, std::size_t, std::size_t>
  order(const SemanticOccurrence &occurrence) {
    return {occurrence.sourceUnit, occurrence.span.start, occurrence.span.end};
  }

  std::unordered_map<SymbolId, const SemanticOccurrence *> bySymbol;
};

[[nodiscard]] bool requiresDeclarationOccurrence(SymbolKind kind) {
  switch (kind) {
  case SymbolKind::Concept:
  case SymbolKind::TypeAlias:
  case SymbolKind::Class:
  case SymbolKind::Struct:
  case SymbolKind::Enum:
  case SymbolKind::Enumerator:
  case SymbolKind::Constructor:
  case SymbolKind::Destructor:
  case SymbolKind::Function:
  case SymbolKind::Method:
  case SymbolKind::Operator:
  case SymbolKind::Field:
  case SymbolKind::GlobalVariable:
  case SymbolKind::Macro:
    return true;
  case SymbolKind::Namespace:
  case SymbolKind::NamespaceAlias:
  case SymbolKind::LocalVariable:
  case SymbolKind::Parameter:
  case SymbolKind::RequirementParameter:
  case SymbolKind::TypeParameter:
  case SymbolKind::LifetimeParameter:
  case SymbolKind::ValueParameter:
  case SymbolKind::LambdaCapture:
    return false;
  }
  return false;
}

[[nodiscard]] std::optional<std::string>
ownerQualifiedName(const SymbolRecord &symbol,
                   const SemanticOccurrence *declaration,
                   const SemanticModel &semantics) {
  if (declaration != nullptr && declaration->function != nullptr) {
    if (const FunctionInfo *function =
            semantics.findFunction(*declaration->function);
        function != nullptr && function->ownerClass != 0) {
      if (const ClassTypeInfo *owner =
              semantics.findClassType(function->ownerClass)) {
        return owner->qualifiedName;
      }
    }
  }
  if (declaration != nullptr && declaration->constructor != nullptr) {
    if (const ConstructorInfo *constructor =
            semantics.findConstructor(*declaration->constructor)) {
      if (const ClassTypeInfo *owner =
              semantics.findClassType(constructor->owner)) {
        return owner->qualifiedName;
      }
    }
  }
  if (declaration != nullptr && declaration->destructor != nullptr) {
    if (const DestructorInfo *destructor =
            semantics.findDestructor(*declaration->destructor)) {
      if (const ClassTypeInfo *owner =
              semantics.findClassType(destructor->owner)) {
        return owner->qualifiedName;
      }
    }
  }
  if (symbol.kind == SymbolKind::Enumerator &&
      symbol.type.kind == SemanticType::Enum) {
    if (const EnumTypeInfo *owner =
            semantics.findEnumType(symbol.type.enumId)) {
      return owner->qualifiedName;
    }
  }
  switch (symbol.kind) {
  case SymbolKind::Method:
  case SymbolKind::Operator:
  case SymbolKind::Field:
  case SymbolKind::Constructor:
  case SymbolKind::Destructor:
  case SymbolKind::Enumerator: {
    const std::size_t separator = symbol.qualifiedName.rfind("::");
    if (separator != std::string::npos) {
      return symbol.qualifiedName.substr(0, separator);
    }
    break;
  }
  default:
    break;
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<std::string>
signature(const SymbolRecord &symbol, const SemanticOccurrence *declaration,
          const SemanticModel &semantics, const SignaturePrinter &signatures) {
  switch (symbol.kind) {
  case SymbolKind::Namespace:
    return "namespace " + symbol.qualifiedName;
  case SymbolKind::NamespaceAlias:
    // The semantic database retains the resolved alias identity but not an
    // exact alias-target presentation record. Preserve the entity without
    // manufacturing a declaration; the schema permits a missing signature.
    return std::nullopt;
  case SymbolKind::Concept:
    return signatures.conceptSignature(
        symbol,
        declaration == nullptr ? nullptr : declaration->conceptDeclaration);
  case SymbolKind::TypeAlias:
    if (declaration != nullptr && declaration->typeAlias != nullptr) {
      if (const TypeAliasInfo *alias =
              semantics.findTypeAlias(*declaration->typeAlias)) {
        return signatures.typeAlias(*alias);
      }
    }
    return std::nullopt;
  case SymbolKind::Class:
  case SymbolKind::Struct:
    if (declaration != nullptr && declaration->classType != nullptr) {
      if (const ClassTypeInfo *type =
              semantics.findClassType(*declaration->classType)) {
        return signatures.classType(*type);
      }
    }
    return std::nullopt;
  case SymbolKind::Enum:
    if (declaration != nullptr && declaration->enumType != nullptr) {
      if (const EnumTypeInfo *type =
              semantics.findEnumType(*declaration->enumType)) {
        return signatures.enumType(*type);
      }
    }
    return std::nullopt;
  case SymbolKind::Enumerator:
    if (symbol.type.kind == SemanticType::Enum) {
      if (const EnumTypeInfo *owner =
              semantics.findEnumType(symbol.type.enumId)) {
        return signatures.enumerator(*owner, symbol.qualifiedName);
      }
    }
    return std::nullopt;
  case SymbolKind::Constructor:
    if (declaration != nullptr && declaration->constructor != nullptr) {
      if (const ConstructorInfo *constructor =
              semantics.findConstructor(*declaration->constructor)) {
        if (const ClassTypeInfo *owner =
                semantics.findClassType(constructor->owner)) {
          return signatures.constructor(*owner, *constructor);
        }
      }
    }
    return std::nullopt;
  case SymbolKind::Destructor:
    if (declaration != nullptr && declaration->destructor != nullptr) {
      if (const DestructorInfo *destructor =
              semantics.findDestructor(*declaration->destructor)) {
        return signatures.destructor(*destructor);
      }
    }
    return std::nullopt;
  case SymbolKind::Function:
  case SymbolKind::Macro:
  case SymbolKind::Method:
  case SymbolKind::Operator:
    if (declaration != nullptr && declaration->function != nullptr) {
      if (const FunctionInfo *function =
              semantics.findFunction(*declaration->function)) {
        return signatures.function(*function);
      }
    }
    return std::nullopt;
  case SymbolKind::Field:
  case SymbolKind::GlobalVariable:
    if (declaration != nullptr) {
      return signatures.binding(*declaration);
    }
    return std::nullopt;
  case SymbolKind::LocalVariable:
  case SymbolKind::Parameter:
  case SymbolKind::RequirementParameter:
  case SymbolKind::TypeParameter:
  case SymbolKind::LifetimeParameter:
  case SymbolKind::ValueParameter:
  case SymbolKind::LambdaCapture:
    return std::nullopt;
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<std::string>
signature(const SymbolRecord &symbol, const SemanticOccurrence *declaration,
          const SemanticModel &semantics) {
  return signature(symbol, declaration, semantics, SignaturePrinter(semantics));
}

[[nodiscard]] std::string ownershipName(OwnershipKind ownership) {
  switch (ownership) {
  case OwnershipKind::Value:
    return "value";
  case OwnershipKind::Borrowed:
    return "borrowed";
  case OwnershipKind::Unique:
    return "unique";
  case OwnershipKind::Shared:
    return "shared";
  }
  return "value";
}

[[nodiscard]] std::string dropName(DropKind drop) {
  switch (drop) {
  case DropKind::Trivial:
    return "trivial";
  case DropKind::Lexical:
    return "lexical";
  }
  return "trivial";
}

[[nodiscard]] bool presentsTraits(DocumentationKind kind) {
  switch (kind) {
  case DocumentationKind::TypeAlias:
  case DocumentationKind::Class:
  case DocumentationKind::Struct:
  case DocumentationKind::Interface:
  case DocumentationKind::Union:
  case DocumentationKind::Enum:
  case DocumentationKind::Enumerator:
  case DocumentationKind::Field:
  case DocumentationKind::GlobalVariable:
    return true;
  case DocumentationKind::Namespace:
  case DocumentationKind::NamespaceAlias:
  case DocumentationKind::Concept:
  case DocumentationKind::Constructor:
  case DocumentationKind::Destructor:
  case DocumentationKind::Function:
  case DocumentationKind::Macro:
  case DocumentationKind::Method:
  case DocumentationKind::Operator:
    return false;
  }
  return false;
}

[[nodiscard]] DocumentationTraits
documentationTraits(const SemanticTypeTraits &traits) {
  return {.ownership = ownershipName(traits.ownership),
          .drop = dropName(traits.drop),
          .copyable = traits.copyable,
          .movable = traits.movable,
          .copyAssignable = traits.copyAssignable,
          .moveAssignable = traits.moveAssignable,
          .containsBorrowedState = traits.containsBorrowedState,
          .transferCapable = traits.transferCapable,
          .shareCapable = traits.shareCapable};
}

[[nodiscard]] SemanticTypeTraits
effectiveDocumentationTraits(const SymbolRecord &symbol,
                             const SemanticOccurrence *declaration,
                             const SemanticModel &semantics) {
  if (declaration != nullptr && declaration->classType != nullptr) {
    if (const ClassLifecycleInfo *lifecycle =
            semantics.findClassLifecycle(*declaration->classType)) {
      return lifecycle->traits;
    }
  }
  return symbol.traits;
}

[[nodiscard]] std::string makeGroupKey(std::string_view unit,
                                       DocumentationKind kind,
                                       std::string_view qualifiedName) {
  return std::string(unit) + '|' + std::string(documentationKindName(kind)) +
         '|' + std::string(qualifiedName);
}

[[nodiscard]] std::string makeKey(std::string_view groupKey,
                                  const std::optional<std::string> &signature) {
  return std::string(groupKey) + '|' + signature.value_or("<no-signature>");
}

[[nodiscard]] std::string presentedName(const SymbolRecord &symbol,
                                        const SemanticOccurrence *declaration) {
  if (symbol.kind == SymbolKind::Operator && declaration != nullptr &&
      !declaration->name.empty()) {
    return declaration->name;
  }
  return symbol.name;
}

[[nodiscard]] std::string
presentedQualifiedName(const SymbolRecord &symbol,
                       const SemanticOccurrence *declaration,
                       const std::optional<std::string> &owner) {
  if (symbol.kind != SymbolKind::Operator || declaration == nullptr ||
      declaration->name.empty()) {
    return symbol.qualifiedName;
  }
  if (owner) {
    return *owner + "::" + declaration->name;
  }
  const std::size_t separator = symbol.qualifiedName.rfind("::");
  return separator == std::string::npos
             ? declaration->name
             : symbol.qualifiedName.substr(0, separator + 2) +
                   declaration->name;
}

void appendEscapedJsonString(std::string &result, std::string_view value) {
  static constexpr std::array<char, 16> hexadecimal = {
      '0', '1', '2', '3', '4', '5', '6', '7',
      '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
  result += '"';
  for (const unsigned char character : value) {
    switch (character) {
    case '"':
      result += "\\\"";
      break;
    case '\\':
      result += "\\\\";
      break;
    case '\b':
      result += "\\b";
      break;
    case '\f':
      result += "\\f";
      break;
    case '\n':
      result += "\\n";
      break;
    case '\r':
      result += "\\r";
      break;
    case '\t':
      result += "\\t";
      break;
    default:
      if (character < 0x20U) {
        result += "\\u00";
        result += hexadecimal[character >> 4U];
        result += hexadecimal[character & 0x0fU];
      } else {
        result += static_cast<char>(character);
      }
      break;
    }
  }
  result += '"';
}

void appendOptionalString(std::string &result,
                          const std::optional<std::string> &value) {
  if (!value) {
    result += "null";
    return;
  }
  appendEscapedJsonString(result, *value);
}

void appendBoolean(std::string &result, bool value) {
  result += value ? "true" : "false";
}

} // namespace

std::string_view documentationKindName(DocumentationKind kind) {
  switch (kind) {
  case DocumentationKind::Namespace:
    return "namespace";
  case DocumentationKind::NamespaceAlias:
    return "namespace-alias";
  case DocumentationKind::Concept:
    return "concept";
  case DocumentationKind::TypeAlias:
    return "type-alias";
  case DocumentationKind::Class:
    return "class";
  case DocumentationKind::Struct:
    return "struct";
  case DocumentationKind::Interface:
    return "interface";
  case DocumentationKind::Union:
    return "union";
  case DocumentationKind::Enum:
    return "enum";
  case DocumentationKind::Enumerator:
    return "enumerator";
  case DocumentationKind::Constructor:
    return "constructor";
  case DocumentationKind::Destructor:
    return "destructor";
  case DocumentationKind::Function:
    return "function";
  case DocumentationKind::Macro:
    return "macro";
  case DocumentationKind::Method:
    return "method";
  case DocumentationKind::Operator:
    return "operator";
  case DocumentationKind::Field:
    return "field";
  case DocumentationKind::GlobalVariable:
    return "global-variable";
  }
  return "global-variable";
}

namespace {
// Marks one nominal name inside text under construction. The marks are
// control bytes, which never occur in GTI spellings or in sanitized source.
class ReferenceMarks {
public:
  [[nodiscard]] std::string mark(std::string key, std::string_view name) {
    keys.push_back(std::move(key));
    return '\x01' + std::to_string(keys.size() - 1) + '\x02' +
           std::string(name) + '\x03';
  }

  [[nodiscard]] DocumentationText text(std::string_view marked) const {
    DocumentationText result;
    for (std::size_t index = 0; index < marked.size(); ++index) {
      if (marked[index] == '\x01') {
        std::size_t reference = 0;
        while (marked[++index] != '\x02')
          reference =
              reference * 10 + static_cast<std::size_t>(marked[index] - '0');
        result.references.push_back(
            {.offset = result.text.size(), .targetKey = keys[reference]});
      } else if (marked[index] == '\x03') {
        result.references.back().length =
            result.text.size() - result.references.back().offset;
      } else {
        result.text += marked[index];
      }
    }
    return result;
  }

private:
  std::vector<std::string> keys;
};

[[nodiscard]] bool isNominalSymbol(SymbolKind kind) {
  return kind == SymbolKind::Class || kind == SymbolKind::Struct ||
         kind == SymbolKind::Enum || kind == SymbolKind::Concept ||
         kind == SymbolKind::TypeAlias;
}

[[nodiscard]] std::string accessName(AccessModifier access) {
  switch (access) {
  case AccessModifier::Private:
    return "private";
  case AccessModifier::Protected:
    return "protected";
  case AccessModifier::Public:
    return "public";
  }
  return "public";
}

[[nodiscard]] std::string constantSpelling(const EnumConstant &value) {
  return (value.negative ? "-" : "") + std::to_string(value.magnitude);
}

[[nodiscard]] bool declarationOrder(const DocumentationDeclaration &left,
                                    const DocumentationDeclaration &right) {
  return std::tie(left.source.unit, left.qualifiedName, left.kind,
                  left.signature, left.source.start, left.key) <
         std::tie(right.source.unit, right.qualifiedName, right.kind,
                  right.signature, right.source.start, right.key);
}

void appendDocumentation(std::optional<std::string> &target,
                         const std::optional<std::string> &addition) {
  if (!addition || addition->empty())
    return;
  if (!target || target->empty())
    target = addition;
  else
    *target += "\n\n" + *addition;
}

class PackageProjection {
public:
  PackageProjection(const FrontendResult &snapshot, std::string_view selected,
                    bool includePrivate, bool includeDependencies,
                    const std::optional<DocumentationProgram> &program)
      : snapshot(snapshot), semantics(snapshot.semantics),
        database(semantics.database()), declarations(snapshot),
        graph(snapshot.sourceGraph), selected(selected),
        includePrivate(includePrivate),
        includeDependencies(includeDependencies), program(program) {}

  [[nodiscard]] DocumentationIndexResult project() {
    collectModules();
    AccessModifier access = AccessModifier::Public;
    collectDeclarations(snapshot.program.declarations(), nullptr, access);
    for (const SymbolRecord &symbol : database.symbols())
      addDeclaration(symbol);
    presentation.nominal = [this](const SemanticType &type, std::string name) {
      return marks.mark(typeKey(type), name);
    };
    presentation.conceptName = [this](const NamePath &name) {
      return conceptName(name);
    };
    presentation.defaultArgument = [this](const Expr &expression) {
      const auto &origin = expression.writtenOrigin();
      return origin ? shortened(sourceText(origin->source, origin->start,
                                           origin->end))
                    : std::string(elided);
    };
    const SignaturePrinter printer(semantics, &presentation);
    collectPayloadOwners();
    for (Pending &pending : entries)
      describe(pending, printer);
    for (const ConformanceDecl *conformance : conformances)
      addConformance(*conformance);
    for (Pending &pending : entries)
      result.index.declarations.push_back(std::move(pending.entry));
    std::sort(result.index.declarations.begin(),
              result.index.declarations.end(), declarationOrder);
    std::sort(result.errors.begin(), result.errors.end());
    result.errors.erase(std::unique(result.errors.begin(), result.errors.end()),
                        result.errors.end());
    return std::move(result);
  }

private:
  static constexpr std::string_view elided = "\xE2\x80\xA6";
  static constexpr std::size_t longestValue = 80;

  // Where a member is written: its class and the access in force there.
  struct Placement {
    const ClassDecl *owner = nullptr;
    AccessModifier access = AccessModifier::Public;
    const VariableDecl *variable = nullptr;
  };
  using NamePosition = std::tuple<std::string, std::size_t, std::string>;
  struct Pending {
    DocumentationDeclaration entry;
    const SymbolRecord *symbol = nullptr;
    const SemanticOccurrence *declaration = nullptr;
    Placement placement;
  };

  [[nodiscard]] bool inScope(const SourceUnit &unit) const {
    return unit.packageIdentity &&
           (includeDependencies || *unit.packageIdentity == selected);
  }

  [[nodiscard]] bool showsPrivate(const SourceUnit &unit) const {
    return includePrivate && unit.packageIdentity == selected;
  }

  [[nodiscard]] static std::string unitName(const SourceUnit &unit) {
    return *unit.packageIdentity + "/" + unit.packageRelativePath.value_or("");
  }

  // The interface unit of the module a source unit belongs to, or itself.
  [[nodiscard]] SourceUnitId interfaceUnit(SourceUnitId unit) const {
    const SourceModule *module = graph.findModule(graph.moduleForUnit(unit));
    return module == nullptr ? unit : module->interfaceUnit;
  }

  [[nodiscard]] std::string moduleName(SourceUnitId unit) const {
    const SourceUnit *owner = graph.findUnit(interfaceUnit(unit));
    if (owner != nullptr && owner->moduleDeclaration)
      return owner->moduleDeclaration->lexeme;
    return program && unit == graph.entryUnit() ? program->name : std::string();
  }

  [[nodiscard]] std::string moduleKey(SourceUnitId unit) const {
    const SourceUnit *owner = graph.findUnit(interfaceUnit(unit));
    return owner == nullptr ? std::string() : unitName(*owner);
  }

  // The given units and everything they re-export, directly or not.
  [[nodiscard]] std::unordered_set<SourceUnitId>
  reexportClosure(std::vector<SourceUnitId> pending) const {
    std::unordered_set<SourceUnitId> result;
    while (!pending.empty()) {
      const SourceUnitId unit = pending.back();
      pending.pop_back();
      if (!result.insert(unit).second)
        continue;
      for (const SourceImport &import : graph.imports())
        if (import.requester == unit && import.reexport && import.target)
          pending.push_back(*import.target);
    }
    return result;
  }

  void collectModules() {
    std::unordered_map<SourceUnitId, std::string> importNames;
    std::vector<SourceUnitId> defaults;
    std::unordered_set<SourceUnitId> reexported;
    if (const auto &owners = graph.sourceOwners()) {
      for (const PackageSourceRoot &owner : owners->owners()) {
        std::string alias = owner.name;
        std::replace(alias.begin(), alias.end(), '-', '_');
        for (const auto &[name, path] : owner.modules) {
          const SourceUnitId unit = graph.sourceUnitForPath(path.string());
          const SourceUnit *loaded = graph.findUnit(unit);
          if (loaded == nullptr || loaded->packageIdentity != owner.identity)
            continue;
          const bool isDefault = name == owner.defaultModule;
          importNames.emplace(unit, isDefault ? alias : alias + "." + name);
          if (isDefault)
            defaults.push_back(unit);
        }
      }
    }
    const SourceUnitId entry = graph.entryUnit();
    // A consumer that imports the package itself already has what its default
    // module re-exports, so only the other modules need their own spelling.
    for (const SourceUnitId unit : reexportClosure(defaults))
      if (std::find(defaults.begin(), defaults.end(), unit) == defaults.end())
        reexported.insert(unit);
    std::vector<SourceUnitId> roots;
    for (const auto &[unit, name] : importNames)
      roots.push_back(unit);
    if (program)
      roots.push_back(entry);
    publicUnits = reexportClosure(std::move(roots));

    std::unordered_map<SourceUnitId, std::vector<SourceUnitId>> implementations;
    for (const SourceImplementation &body : graph.moduleImplementations())
      implementations[body.interfaceUnit].push_back(body.implementationUnit);
    for (const SourceUnit &unit : graph.sourceUnits()) {
      if (!inScope(unit) || !unit.packageRelativePath ||
          unit.implementationDeclaration || (unit.id == entry && !program) ||
          (!publicUnits.contains(unit.id) && !showsPrivate(unit)))
        continue;
      documentedUnits.insert(unit.id);
      DocumentationModule module;
      module.key = unitName(unit);
      module.packageIdentity = *unit.packageIdentity;
      if (unit.moduleDeclaration) {
        module.name = unit.moduleDeclaration->lexeme;
        if (const auto &documentation =
                unit.moduleDeclaration->leadingDocumentationMarkdown)
          module.documentationMarkdown = *documentation;
      } else if (unit.id == entry) {
        module.name = program->name;
      }
      module.executable = unit.id == entry && program && program->executable;
      if (module.executable)
        module.targets.push_back(program->name);
      if (const auto found = importNames.find(unit.id);
          found != importNames.end() && !reexported.contains(unit.id))
        module.importName = found->second;
      std::vector<SourceUnitId> units{unit.id};
      for (const SourceUnitId body : implementations[unit.id])
        units.push_back(body);
      for (const SourceUnitId part : units) {
        const SourceUnit *source = graph.findUnit(part);
        if (source == nullptr || !source->packageRelativePath)
          continue;
        documentedUnits.insert(part);
        module.units.push_back(unitName(*source));
        const std::string *text = snapshot.sources.find(source->path.string());
        if (text != nullptr && source->packageIdentity == selected)
          result.index.sources.push_back(
              {.unit = unitName(*source),
               .packageIdentity = *source->packageIdentity,
               .relativePath = *source->packageRelativePath,
               .text = *text});
      }
      for (const SourceImport &import : graph.imports()) {
        if (import.requester != unit.id || !import.reexport || !import.target)
          continue;
        const std::string name = moduleName(*import.target);
        if (!name.empty() &&
            std::find(module.reexports.begin(), module.reexports.end(), name) ==
                module.reexports.end())
          module.reexports.push_back(name);
      }
      result.index.modules.push_back(std::move(module));
    }
  }

  void place(const void *declaration, const Token &name, const ClassDecl *owner,
             AccessModifier access, const VariableDecl *variable = nullptr) {
    const Placement placement{owner, access, variable};
    placements.emplace(declaration, placement);
    named.emplace(NamePosition(name.source.text(), name.position, name.lexeme),
                  placement);
    if (owner != nullptr && access != AccessModifier::Public)
      partialTypes.insert(owner);
  }

  // Inactive conditional branches have no semantic records, so placing their
  // declarations is harmless.
  void collectDeclarations(const StmtList &statements, const ClassDecl *owner,
                           AccessModifier &access) {
    for (const StmtPtr &pointer : statements) {
      const Stmt *statement = pointer.get();
      if (const auto *space = stmtAs<NamespaceDecl>(statement)) {
        collectDeclarations(space->declarations(), nullptr, access);
      } else if (const auto *conditional = stmtAs<ConditionalStmt>(statement)) {
        for (const ConditionalBranch &branch : conditional->branches())
          collectDeclarations(branch.statements, owner, access);
      } else if (const auto *foreign = stmtAs<ExternCDecl>(statement)) {
        collectDeclarations(foreign->declarations(), owner, access);
      } else if (const auto *group = stmtAs<MutableFieldGroupDecl>(statement)) {
        collectDeclarations(group->members(), owner, access);
      } else if (const auto *specifier =
                     stmtAs<AccessSpecifierDecl>(statement)) {
        access = specifier->modifier();
      } else if (const auto *type = stmtAs<ClassDecl>(statement)) {
        place(type, type->name(), owner, access);
        AccessModifier inner = type->kind() == ClassKind::Class
                                   ? AccessModifier::Private
                                   : AccessModifier::Public;
        collectDeclarations(type->members(), type, inner);
      } else if (const auto *enumeration = stmtAs<EnumDecl>(statement)) {
        place(enumeration, enumeration->name(), owner, access);
      } else if (const auto *alias = stmtAs<TypeAliasDecl>(statement)) {
        place(alias, alias->name(), owner, access);
      } else if (const auto *function = stmtAs<FunctionDecl>(statement)) {
        place(function, function->name(), owner, access);
      } else if (const auto *constructor = stmtAs<ConstructorDecl>(statement)) {
        place(constructor, constructor->name(), owner, access);
      } else if (const auto *destructor = stmtAs<DestructorDecl>(statement)) {
        place(destructor, destructor->name(), owner, access);
      } else if (const auto *variable = stmtAs<VariableDecl>(statement)) {
        place(variable, variable->name(), owner, access, variable);
      } else if (const auto *block = stmtAs<ConformanceDecl>(statement)) {
        conformances.push_back(block);
        for (const StmtPtr &member : block->members())
          if (const auto *operation = stmtAs<FunctionDecl>(member.get()))
            conformanceOperations.insert(operation);
      } else if (const auto *contract = stmtAs<ConceptDecl>(statement)) {
        if (contract->isProtocol())
          for (const ProtocolAssociatedType &type :
               contract->protocolBody()->associatedTypes)
            associatedTypes.emplace(type.name.source.text(), type.name.position,
                                    type.name.lexeme);
      }
    }
  }

  [[nodiscard]] Placement
  placementOf(const SymbolRecord &symbol,
              const SemanticOccurrence *declaration) const {
    if (declaration != nullptr) {
      for (const void *node :
           {static_cast<const void *>(declaration->classType),
            static_cast<const void *>(declaration->enumType),
            static_cast<const void *>(declaration->typeAlias),
            static_cast<const void *>(declaration->function),
            static_cast<const void *>(declaration->constructor),
            static_cast<const void *>(declaration->destructor)}) {
        if (node == nullptr)
          continue;
        if (const auto found = placements.find(node); found != placements.end())
          return found->second;
      }
    }
    const auto found = named.find(NamePosition(
        symbol.nameSpan.source, symbol.nameSpan.start, symbol.name));
    return found == named.end() ? Placement{.access = symbol.access}
                                : found->second;
  }

  [[nodiscard]] bool isPrivate(const Placement &placement) const {
    AccessModifier access = placement.access;
    for (const ClassDecl *owner = placement.owner; owner != nullptr;) {
      if (access != AccessModifier::Public)
        return true;
      const auto found = placements.find(owner);
      if (found == placements.end())
        return false;
      access = found->second.access;
      owner = found->second.owner;
    }
    return false;
  }

  void addDeclaration(const SymbolRecord &symbol) {
    const SourceUnit *unit = graph.findUnit(symbol.sourceUnit);
    if (unit == nullptr || !documentedUnits.contains(symbol.sourceUnit) ||
        symbol.generated || symbol.compilerPrivate ||
        associatedTypes.contains(NamePosition(
            symbol.nameSpan.source, symbol.nameSpan.start, symbol.name)))
      return;
    const SemanticOccurrence *declaration = declarations.find(symbol.id);
    // A block operation is reached through its concept, not as a public
    // namespace function.
    if (declaration != nullptr &&
        conformanceOperations.contains(declaration->function))
      return;
    const std::optional<DocumentationKind> kind =
        documentationKind(symbol, declaration, semantics);
    if (!kind)
      return;
    Placement placement = placementOf(symbol, declaration);
    if (symbol.kind == SymbolKind::Enumerator)
      if (const EnumTypeInfo *owner =
              semantics.findEnumType(symbol.type.enumId))
        if (const auto found = placements.find(owner->declaration);
            found != placements.end())
          placement = found->second;
    const bool exported =
        publicUnits.contains(interfaceUnit(symbol.sourceUnit)) &&
        graph.isExported(symbol.sourceUnit, symbol.nameSpan.start) &&
        !symbol.internalLinkage;
    if (!showsPrivate(*unit) &&
        (!exported || symbol.access != AccessModifier::Public ||
         isPrivate(placement)))
      return;
    if (declaration == nullptr && requiresDeclarationOccurrence(symbol.kind)) {
      result.errors.emplace_back(
          "Missing tooling declaration occurrence for '" +
          symbol.qualifiedName + "'.");
      return;
    }

    DocumentationDeclaration entry;
    entry.kind = *kind;
    entry.ownerQualifiedName =
        ownerQualifiedName(symbol, declaration, semantics);
    entry.name = presentedName(symbol, declaration);
    entry.qualifiedName =
        presentedQualifiedName(symbol, declaration, entry.ownerQualifiedName);
    if (!entry.ownerQualifiedName && placement.owner != nullptr)
      if (const ClassTypeInfo *owner =
              semantics.findClassType(*placement.owner))
        entry.ownerQualifiedName = owner->qualifiedName;
    entry.signature = signature(symbol, declaration, semantics);
    entry.documentationMarkdown = symbol.documentationMarkdown;
    if (presentsTraits(*kind))
      entry.traits = documentationTraits(
          effectiveDocumentationTraits(symbol, declaration, semantics));
    entry.source = {.unit = unitName(*unit),
                    .line = snapshot.sources.locate(symbol.nameSpan).line,
                    .start = symbol.nameSpan.start,
                    .end = symbol.nameSpan.end};
    entry.mutableBinding = symbol.mutableBinding;
    entry.staticMember = symbol.staticMember;
    entry.groupKey =
        makeGroupKey(entry.source.unit, entry.kind, entry.qualifiedName);
    entry.key = makeKey(entry.groupKey, entry.signature);

    const auto [known, added] = entryByKey.emplace(entry.key, entries.size());
    recordKey(symbol, declaration, entry.key);
    if (!added) {
      if (symbol.kind == SymbolKind::Namespace)
        appendDocumentation(entries[known->second].entry.documentationMarkdown,
                            entry.documentationMarkdown);
      return;
    }
    DocumentationPackageFacts facts;
    facts.packageIdentity = *unit->packageIdentity;
    facts.module = moduleName(symbol.sourceUnit);
    facts.moduleKey = moduleKey(symbol.sourceUnit);
    facts.access =
        accessName(symbol.access != AccessModifier::Public ? symbol.access
                                                           : placement.access);
    facts.exported = exported;
    entry.package = std::move(facts);
    entries.push_back({.entry = std::move(entry),
                       .symbol = &symbol,
                       .declaration = declaration,
                       .placement = placement});
  }

  void recordKey(const SymbolRecord &symbol,
                 const SemanticOccurrence *declaration,
                 const std::string &key) {
    symbolKeys.emplace(symbol.id, key);
    if (declaration == nullptr)
      return;
    if (declaration->classType != nullptr) {
      if (const auto *type = semantics.findClassType(*declaration->classType))
        classKeys.emplace(type->id, key);
    } else if (declaration->enumType != nullptr) {
      if (const auto *type = semantics.findEnumType(*declaration->enumType))
        enumKeys.emplace(type->id, key);
    }
  }

  template <typename Keys, typename Id>
  [[nodiscard]] static std::string lookup(const Keys &keys, Id id) {
    const auto found = keys.find(id);
    return found == keys.end() ? std::string() : found->second;
  }

  // Remembers a declaration this index deliberately leaves out, so a
  // conformance that names it can be left out as well.
  [[nodiscard]] std::string keyOrOmitted(std::string key,
                                         SourceUnitId declared) {
    if (key.empty())
      if (const SourceUnit *unit = graph.findUnit(declared);
          unit != nullptr && inScope(*unit))
        namesOmitted = true;
    return key;
  }

  [[nodiscard]] std::string typeKey(const SemanticType &type) {
    if (type.kind == SemanticType::Enum) {
      const EnumTypeInfo *info = semantics.findEnumType(type.enumId);
      return keyOrOmitted(lookup(enumKeys, type.enumId),
                          info == nullptr ? 0 : info->sourceUnit);
    }
    const ClassTypeInfo *info = semantics.findClassType(type.classId);
    return keyOrOmitted(lookup(classKeys, type.classId),
                        info == nullptr ? 0 : info->sourceUnit);
  }

  // The nominal declaration that source semantics selected at one name.
  [[nodiscard]] std::optional<std::string> referenceAt(SourceUnitId unit,
                                                       std::size_t position) {
    const SemanticOccurrence *occurrence =
        database.findOccurrence(unit, position);
    if (occurrence == nullptr || occurrence->span.start != position)
      return std::nullopt;
    const SymbolRecord *symbol = database.findSymbol(occurrence->symbol);
    if (symbol == nullptr)
      return std::nullopt;
    if (isNominalSymbol(symbol->kind))
      return keyOrOmitted(lookup(symbolKeys, symbol->id), symbol->sourceUnit);
    if (symbol->kind == SymbolKind::Constructor &&
        occurrence->type.kind == SemanticType::Class)
      return typeKey(occurrence->type);
    return std::nullopt;
  }

  [[nodiscard]] std::string conceptName(const NamePath &name) {
    std::string spelling;
    for (const Token &segment : name.segments)
      spelling += (spelling.empty() ? "" : "::") + segment.lexeme;
    const auto key =
        referenceAt(graph.sourceUnitForPath(name.last().source.text()),
                    name.last().position);
    return key ? marks.mark(*key, spelling) : spelling;
  }

  enum class SourceEnd { Range, Semicolon, Body };

  // Written source on one line without comments, with its nominal names
  // marked. Empty when the range is not available.
  [[nodiscard]] std::string sourceText(std::string_view source,
                                       std::size_t start, std::size_t end,
                                       SourceEnd stop = SourceEnd::Range) {
    const std::string *text = snapshot.sources.find(source);
    if (text == nullptr || start >= end || end > text->size())
      return {};
    const std::string_view range =
        std::string_view(*text).substr(start, end - start);
    Lexer lexer;
    std::vector<Token> tokens = lexer.scan(std::string(range));
    if (lexer.hadError())
      return std::string(elided);
    std::size_t count = 0;
    std::size_t body = 0;
    for (int depth = 0;
         count < tokens.size() && tokens[count].kind != TokenKind::END_OF_FILE;
         ++count) {
      const TokenKind kind = tokens[count].kind;
      if (depth == 0 && kind == TokenKind::LEFT_BRACE)
        body = count;
      if (depth == 0 && stop == SourceEnd::Semicolon &&
          kind == TokenKind::SEMICOLON)
        break;
      if (kind == TokenKind::LEFT_BRACE || kind == TokenKind::LEFT_PAREN ||
          kind == TokenKind::LEFT_BRACKET)
        ++depth;
      else if (kind == TokenKind::RIGHT_BRACE ||
               kind == TokenKind::RIGHT_PAREN ||
               kind == TokenKind::RIGHT_BRACKET)
        --depth;
    }
    if (stop == SourceEnd::Body)
      count = body;

    struct Mark {
      std::size_t start = 0;
      std::size_t end = 0;
      std::string key;
    };
    std::string plain;
    std::vector<Mark> found;
    std::vector<std::size_t> starts;
    const SourceUnitId unit = graph.sourceUnitForPath(source);
    std::size_t previousEnd = 0;
    for (std::size_t index = 0; index < count; ++index) {
      const Token &token = tokens[index];
      const std::size_t length =
          std::min(token.lexeme.size(), range.size() - token.position);
      if (index != 0 && token.position > previousEnd)
        plain += ' ';
      previousEnd = token.position + length;
      starts.push_back(plain.size());
      for (const char character : range.substr(token.position, length))
        plain +=
            static_cast<unsigned char>(character) < 0x20U ? ' ' : character;
      if (token.kind != TokenKind::IDENTIFIER)
        continue;
      auto key = referenceAt(unit, start + token.position);
      if (!key)
        continue;
      std::size_t first = index;
      while (first >= 2 && tokens[first - 1].kind == TokenKind::SCOPE &&
             tokens[first - 2].kind == TokenKind::IDENTIFIER)
        first -= 2;
      // `Type::member` types link each part they name on its own.
      while (!found.empty() && found.back().end > starts[first])
        first += 2;
      if (first <= index)
        found.push_back({starts[first], plain.size(), std::move(*key)});
    }
    std::string marked;
    std::size_t copied = 0;
    for (Mark &mark : found) {
      marked.append(plain, copied, mark.start - copied);
      marked += marks.mark(
          std::move(mark.key),
          std::string_view(plain).substr(mark.start, mark.end - mark.start));
      copied = mark.end;
    }
    return marked.append(plain, copied);
  }

  [[nodiscard]] std::string shortened(std::string marked) const {
    return marked.empty() || marks.text(marked).text.size() > longestValue
               ? std::string(elided)
               : marked;
  }

  void describe(Pending &pending, const SignaturePrinter &printer) {
    const SymbolRecord &symbol = *pending.symbol;
    const SemanticOccurrence *declaration = pending.declaration;
    DocumentationPackageFacts &facts = *pending.entry.package;
    std::string text = symbol.kind == SymbolKind::Namespace ||
                               symbol.kind == SymbolKind::NamespaceAlias
                           ? "namespace " + symbol.name
                           : signature(symbol, declaration, semantics, printer)
                                 .value_or(pending.entry.name);
    // An attribute that stands on its own line in the canonical signature.
    std::replace(text.begin(), text.end(), '\n', ' ');
    if (pending.placement.owner != nullptr)
      if (const auto *owner = semantics.findClassType(*pending.placement.owner))
        facts.ownerKey = lookup(classKeys, owner->id);
    if (symbol.kind == SymbolKind::Enumerator) {
      facts.ownerKey = lookup(enumKeys, symbol.type.enumId);
      describeEnumerator(symbol, facts, text);
    } else if (symbol.kind == SymbolKind::Field && facts.ownerKey.empty()) {
      facts.ownerKey = lookup(payloadOwners, symbol.id);
    }
    if (declaration != nullptr) {
      if (declaration->classType != nullptr)
        describeClass(*declaration->classType, facts, printer);
      if (declaration->function != nullptr) {
        const FunctionDecl &function = *declaration->function;
        facts.constant = function.isConstexpr();
        facts.overriding = function.isOverride();
        if (const FunctionInfo *info = semantics.findFunction(function)) {
          facts.virtualMember = info->virtualMethod;
          facts.pureVirtual = info->pureVirtual;
        }
      }
      if (declaration->constructor != nullptr)
        facts.constant = declaration->constructor->isConstexpr();
      if (declaration->conceptDeclaration != nullptr)
        describeConcept(*declaration->conceptDeclaration, facts);
    }
    if (pending.placement.variable != nullptr)
      describeVariable(*pending.placement.variable, facts, text);
    facts.presentation = marks.text(text);
  }

  void describeEnumerator(const SymbolRecord &symbol,
                          DocumentationPackageFacts &facts, std::string &text) {
    const EnumTypeInfo *owner = semantics.findEnumType(symbol.type.enumId);
    if (owner == nullptr || owner->payload)
      return;
    for (const EnumeratorInfo &candidate : owner->enumerators) {
      if (candidate.declaration == nullptr ||
          candidate.declaration->name.lexeme != symbol.name)
        continue;
      facts.value = constantSpelling(candidate.value);
      if (candidate.explicitValue)
        text += " = " + *facts.value;
    }
  }

  void describeClass(const ClassDecl &declaration,
                     DocumentationPackageFacts &facts,
                     const SignaturePrinter &printer) {
    const ClassTypeInfo *info = semantics.findClassType(declaration);
    if (info == nullptr)
      return;
    facts.abstractType = info->abstract;
    facts.hiddenMembers =
        !(includePrivate && facts.packageIdentity == selected) &&
        partialTypes.contains(&declaration);
    for (const ClassBaseTypeInfo &base : info->bases)
      facts.bases.push_back(marks.text(printer.baseType(base)));
  }

  void describeConcept(const ConceptDecl &declaration,
                       DocumentationPackageFacts &facts) {
    if (!declaration.isProtocol())
      return;
    const ProtocolConceptBody &body = *declaration.protocolBody();
    const auto documented =
        [](DocumentationText text,
           const std::shared_ptr<const std::string> &documentation) {
          if (documentation)
            text.documentationMarkdown = *documentation;
          return text;
        };
    for (const ProtocolAssociatedType &type : body.associatedTypes) {
      const std::string_view source = type.keyword.source.text();
      const std::string *text = snapshot.sources.find(source);
      facts.associatedTypes.push_back(
          documented(marks.text(sourceText(source, type.keyword.position,
                                           text == nullptr ? 0 : text->size(),
                                           SourceEnd::Semicolon)),
                     type.keyword.leadingDocumentationMarkdown));
    }
    for (const StmtPtr &statement : body.operations) {
      if (!statement->extent())
        continue;
      const SourceSpan &extent = *statement->extent();
      DocumentationText operation = marks.text(sourceText(
          extent.source, extent.start, extent.end, SourceEnd::Semicolon));
      operation.documentationMarkdown = statement->documentationMarkdown();
      facts.operations.push_back(std::move(operation));
    }
  }

  void describeVariable(const VariableDecl &variable,
                        DocumentationPackageFacts &facts, std::string &text) {
    facts.constant = variable.isConstexpr();
    if (facts.constant)
      text = "constexpr " + text;
    const Token &name = variable.name();
    if (!variable.extent() || name.generated || name.expansion != 0 ||
        variable.extent()->source != name.source.text())
      return;
    const std::string initializer =
        sourceText(name.source.text(), name.position + name.lexeme.size(),
                   variable.extent()->end, SourceEnd::Semicolon);
    if (initializer.starts_with("= ") || initializer.starts_with("=")) {
      const std::string value =
          shortened(initializer.substr(initializer.starts_with("= ") ? 2 : 1));
      text += " = " + value;
      if (facts.constant && value != elided)
        facts.value = marks.text(value).text;
    } else if (initializer.starts_with('{') && initializer != "{}") {
      text += shortened(initializer);
    }
  }

  void addConformance(const ConformanceDecl &declaration) {
    const Token &keyword = declaration.forKeyword();
    const SourceUnitId unitId = graph.sourceUnitForPath(keyword.source.text());
    const SourceUnit *unit = graph.findUnit(unitId);
    if (unit == nullptr || !inScope(*unit) || !unit->packageRelativePath ||
        !declaration.extent())
      return;
    const Token &target = declaration.target().name.last();
    const SemanticOccurrence *occurrence =
        database.findOccurrence(unitId, target.position);
    const SymbolRecord *contract =
        occurrence == nullptr ? nullptr
                              : database.findSymbol(occurrence->symbol);
    // An inactive or unregistered block selects no concept.
    if (contract == nullptr || contract->kind != SymbolKind::Concept)
      return;
    namesOmitted = false;
    DocumentationConformance entry;
    entry.packageIdentity = *unit->packageIdentity;
    entry.module = moduleName(unitId);
    entry.moduleKey = moduleKey(unitId);
    entry.conceptKey = lookup(symbolKeys, contract->id);
    entry.presentation =
        marks.text(sourceText(keyword.source.text(), keyword.position,
                              declaration.extent()->end, SourceEnd::Body));
    for (const TypeRef &argument : declaration.target().arguments) {
      const auto key = referenceAt(unitId, argument.name.last().position);
      if (key && !key->empty() &&
          std::find(entry.argumentKeys.begin(), entry.argumentKeys.end(),
                    *key) == entry.argumentKeys.end())
        entry.argumentKeys.push_back(*key);
    }
    if (namesOmitted ||
        (entry.conceptKey.empty() && entry.argumentKeys.empty()))
      return;
    entry.documentationMarkdown = declaration.documentationMarkdown();
    const SourceSpan span = tokenSpan(keyword);
    entry.source = {.unit = unitName(*unit),
                    .line = snapshot.sources.locate(span).line,
                    .start = span.start,
                    .end = span.end};
    result.index.conformances.push_back(std::move(entry));
  }

  void collectPayloadOwners() {
    for (const Pending &pending : entries) {
      const SymbolRecord &symbol = *pending.symbol;
      if (symbol.kind != SymbolKind::Enumerator)
        continue;
      const EnumTypeInfo *owner = semantics.findEnumType(symbol.type.enumId);
      if (owner == nullptr)
        continue;
      for (const EnumeratorInfo &candidate : owner->enumerators)
        if (candidate.declaration != nullptr &&
            candidate.declaration->name.position == symbol.nameSpan.start)
          for (const SymbolId payload : candidate.payloadSymbols)
            payloadOwners.emplace(payload, pending.entry.key);
    }
  }

  const FrontendResult &snapshot;
  const SemanticModel &semantics;
  const SemanticDatabase &database;
  const DeclarationOccurrences declarations;
  const SourceGraph &graph;
  const std::string selected;
  const bool includePrivate;
  const bool includeDependencies;
  const std::optional<DocumentationProgram> &program;
  DocumentationIndexResult result;
  ReferenceMarks marks;
  SignaturePresentation presentation;
  std::unordered_set<SourceUnitId> publicUnits;
  std::unordered_set<SourceUnitId> documentedUnits;
  std::unordered_map<const void *, Placement> placements;
  std::map<NamePosition, Placement> named;
  std::unordered_set<const ClassDecl *> partialTypes;
  std::set<NamePosition> associatedTypes;
  std::vector<const ConformanceDecl *> conformances;
  std::unordered_set<const FunctionDecl *> conformanceOperations;
  std::vector<Pending> entries;
  std::unordered_map<std::string, std::size_t> entryByKey;
  std::unordered_map<SymbolId, std::string> symbolKeys;
  std::unordered_map<SymbolId, std::string> payloadOwners;
  std::unordered_map<ClassId, std::string> classKeys;
  std::unordered_map<EnumId, std::string> enumKeys;
  bool namesOmitted = false;
};

[[nodiscard]] bool requireValid(const FrontendResult &snapshot,
                                DocumentationIndexResult &result) {
  if (snapshot.sourceValid && snapshot.syntaxValid && snapshot.semanticValid)
    return true;
  result.errors.emplace_back(
      "Documentation indexing requires a valid semantic frontend snapshot.");
  return false;
}

DocumentationIndexResult
projectStandardLibrary(const FrontendResult &snapshot) {
  DocumentationIndexResult result;
  if (!requireValid(snapshot, result))
    return result;

  const SemanticModel &semantics = snapshot.semantics;
  const SemanticDatabase &database = semantics.database();
  std::unordered_set<const FunctionDecl *> conformanceOperations;
  collectConformanceOperations(snapshot.program.declarations(),
                               conformanceOperations);
  const DeclarationOccurrences declarations(snapshot);
  std::unordered_set<std::string> seenKeys;
  for (const SymbolRecord &symbol : database.symbols()) {
    if (!symbol.defaultLibrary || symbol.access != AccessModifier::Public ||
        symbol.generated || symbol.compilerPrivate || symbol.internalLinkage) {
      continue;
    }
    const SourceUnit *unit = snapshot.sourceGraph.findUnit(symbol.sourceUnit);
    if (unit == nullptr || !unit->standardLibraryName) {
      continue;
    }
    const SemanticOccurrence *declaration = declarations.find(symbol.id);
    // A block operation is reached through its concept, not as a public
    // namespace function. Its authored declaration still serves editor queries.
    if (declaration != nullptr &&
        conformanceOperations.contains(declaration->function))
      continue;
    const std::optional<DocumentationKind> kind =
        documentationKind(symbol, declaration, semantics);
    if (!kind) {
      continue;
    }
    if (declaration == nullptr && requiresDeclarationOccurrence(symbol.kind)) {
      result.errors.emplace_back(
          "Missing tooling declaration occurrence for '" +
          symbol.qualifiedName + "'.");
      continue;
    }

    DocumentationDeclaration entry;
    entry.kind = *kind;
    entry.ownerQualifiedName =
        ownerQualifiedName(symbol, declaration, semantics);
    entry.name = presentedName(symbol, declaration);
    entry.qualifiedName =
        presentedQualifiedName(symbol, declaration, entry.ownerQualifiedName);
    entry.signature = signature(symbol, declaration, semantics);
    entry.documentationMarkdown = symbol.documentationMarkdown;
    if (presentsTraits(*kind)) {
      entry.traits = documentationTraits(
          effectiveDocumentationTraits(symbol, declaration, semantics));
    }
    const SourceLocation location = snapshot.sources.locate(symbol.nameSpan);
    entry.source = {.unit = *unit->standardLibraryName,
                    .line = location.line,
                    .start = symbol.nameSpan.start,
                    .end = symbol.nameSpan.end};
    entry.mutableBinding = symbol.mutableBinding;
    entry.staticMember = symbol.staticMember;
    entry.groupKey =
        makeGroupKey(entry.source.unit, entry.kind, entry.qualifiedName);
    entry.key = makeKey(entry.groupKey, entry.signature);
    if (!seenKeys.insert(entry.key).second) {
      continue;
    }
    result.index.declarations.push_back(std::move(entry));
  }

  std::sort(result.index.declarations.begin(), result.index.declarations.end(),
            [](const DocumentationDeclaration &left,
               const DocumentationDeclaration &right) {
              if (left.source.unit != right.source.unit) {
                return left.source.unit < right.source.unit;
              }
              if (left.qualifiedName != right.qualifiedName) {
                return left.qualifiedName < right.qualifiedName;
              }
              if (left.kind != right.kind) {
                return left.kind < right.kind;
              }
              if (left.signature != right.signature) {
                return left.signature < right.signature;
              }
              if (left.source.start != right.source.start) {
                return left.source.start < right.source.start;
              }
              return left.key < right.key;
            });
  std::sort(result.errors.begin(), result.errors.end());
  result.errors.erase(std::unique(result.errors.begin(), result.errors.end()),
                      result.errors.end());
  return result;
}
} // namespace

DocumentationIndexResult DocumentationQueries::standardLibraryIndex(
    const FrontendResult &snapshot) const {
  return projectStandardLibrary(snapshot);
}

DocumentationIndexResult DocumentationQueries::packageIndex(
    const FrontendResult &snapshot, std::string_view selectedIdentity,
    bool includePrivate, bool includeDependencies,
    const std::optional<DocumentationProgram> &program) const {
  DocumentationIndexResult result;
  if (!requireValid(snapshot, result))
    return result;
  return PackageProjection(snapshot, selectedIdentity, includePrivate,
                           includeDependencies, program)
      .project();
}

DocumentationIndex
combinePackageIndexes(std::vector<DocumentationIndex> indexes) {
  DocumentationIndex result;
  std::unordered_set<std::string> keys;
  std::map<std::string, std::size_t> modules;
  std::set<std::pair<std::string, std::size_t>> conformances;
  std::set<std::string> sources;
  for (DocumentationIndex &index : indexes) {
    for (DocumentationDeclaration &entry : index.declarations)
      if (keys.insert(entry.key).second)
        result.declarations.push_back(std::move(entry));
    for (DocumentationModule &module : index.modules) {
      const auto [known, added] =
          modules.emplace(module.key, result.modules.size());
      if (added) {
        result.modules.push_back(std::move(module));
        continue;
      }
      // Several targets can start from one file.
      DocumentationModule &first = result.modules[known->second];
      first.executable = first.executable || module.executable;
      first.targets.insert(first.targets.end(), module.targets.begin(),
                           module.targets.end());
    }
    for (DocumentationConformance &entry : index.conformances)
      if (conformances.emplace(entry.source.unit, entry.source.start).second)
        result.conformances.push_back(std::move(entry));
    for (DocumentationSourceFile &source : index.sources)
      if (sources.insert(source.unit).second)
        result.sources.push_back(std::move(source));
  }
  std::sort(result.declarations.begin(), result.declarations.end(),
            declarationOrder);
  std::map<std::pair<std::string, std::string>, std::size_t> namespaces;
  std::vector<DocumentationDeclaration> declarations;
  declarations.reserve(result.declarations.size());
  for (DocumentationDeclaration &entry : result.declarations) {
    if (entry.kind == DocumentationKind::Namespace && entry.package) {
      const auto [first, added] = namespaces.emplace(
          std::pair(entry.package->packageIdentity, entry.qualifiedName),
          declarations.size());
      if (!added) {
        appendDocumentation(declarations[first->second].documentationMarkdown,
                            entry.documentationMarkdown);
        continue;
      }
    }
    declarations.push_back(std::move(entry));
  }
  result.declarations = std::move(declarations);
  for (DocumentationModule &module : result.modules)
    std::sort(module.targets.begin(), module.targets.end());
  std::sort(
      result.modules.begin(), result.modules.end(),
      [](const DocumentationModule &left, const DocumentationModule &right) {
        return std::tie(left.packageIdentity, left.name, left.key) <
               std::tie(right.packageIdentity, right.name, right.key);
      });
  std::sort(result.conformances.begin(), result.conformances.end(),
            [](const DocumentationConformance &left,
               const DocumentationConformance &right) {
              return std::tie(left.source.unit, left.source.start) <
                     std::tie(right.source.unit, right.source.start);
            });
  std::sort(result.sources.begin(), result.sources.end(),
            [](const DocumentationSourceFile &left,
               const DocumentationSourceFile &right) {
              return left.unit < right.unit;
            });
  return result;
}

namespace {
// Package-only JSON. The standard-library index never reaches these writers.
template <typename Items, typename Append>
void appendArray(std::string &result, const Items &items, Append append) {
  result += '[';
  bool first = true;
  for (const auto &item : items) {
    result += first ? "" : ", ";
    first = false;
    append(item);
  }
  result += ']';
}

void appendText(std::string &result, const DocumentationText &text) {
  result += "{\"text\": ";
  appendEscapedJsonString(result, text.text);
  result += ", \"references\": ";
  appendArray(result, text.references,
              [&](const DocumentationReference &reference) {
                result += "{\"offset\": " + std::to_string(reference.offset) +
                          ", \"length\": " + std::to_string(reference.length) +
                          ", \"targetKey\": ";
                appendEscapedJsonString(result, reference.targetKey);
                result += '}';
              });
  if (text.documentationMarkdown) {
    result += ", \"documentationMarkdown\": ";
    appendEscapedJsonString(result, *text.documentationMarkdown);
  }
  result += '}';
}

class JsonFields {
public:
  JsonFields(std::string &result, std::string_view indent)
      : result(result), indent(indent) {}

  void string(std::string_view name, std::string_view value) {
    begin(name);
    appendEscapedJsonString(result, value);
  }
  void optional(std::string_view name,
                const std::optional<std::string> &value) {
    begin(name);
    appendOptionalString(result, value);
  }
  void boolean(std::string_view name, bool value) {
    begin(name);
    appendBoolean(result, value);
  }
  void text(std::string_view name, const DocumentationText &value) {
    begin(name);
    appendText(result, value);
  }
  void source(const DocumentationSource &value) {
    begin("source");
    result += "{\"unit\": ";
    appendEscapedJsonString(result, value.unit);
    result += ", \"line\": " + std::to_string(value.line) +
              ", \"start\": " + std::to_string(value.start) +
              ", \"end\": " + std::to_string(value.end) + '}';
  }
  void strings(std::string_view name, const std::vector<std::string> &values) {
    begin(name);
    appendArray(result, values, [&](const std::string &value) {
      appendEscapedJsonString(result, value);
    });
  }
  void texts(std::string_view name,
             const std::vector<DocumentationText> &values) {
    begin(name);
    appendArray(result, values, [&](const DocumentationText &value) {
      appendText(result, value);
    });
  }

private:
  void begin(std::string_view name) {
    result += first ? "\n" : ",\n";
    first = false;
    result += indent;
    result += '"';
    result += name;
    result += "\": ";
  }

  std::string &result;
  std::string_view indent;
  bool first = true;
};

void appendPackageFacts(std::string &result,
                        const DocumentationPackageFacts &facts) {
  result += ",\n      \"package\": {";
  JsonFields fields(result, "        ");
  fields.string("packageIdentity", facts.packageIdentity);
  fields.string("module", facts.module);
  fields.string("moduleKey", facts.moduleKey);
  fields.string("ownerKey", facts.ownerKey);
  fields.string("access", facts.access);
  fields.boolean("exported", facts.exported);
  fields.text("presentation", facts.presentation);
  fields.texts("bases", facts.bases);
  fields.optional("value", facts.value);
  fields.texts("associatedTypes", facts.associatedTypes);
  fields.texts("operations", facts.operations);
  fields.boolean("constant", facts.constant);
  fields.boolean("virtualMember", facts.virtualMember);
  fields.boolean("pureVirtual", facts.pureVirtual);
  fields.boolean("overriding", facts.overriding);
  fields.boolean("abstractType", facts.abstractType);
  fields.boolean("hiddenMembers", facts.hiddenMembers);
  result += "\n      }";
}

template <typename Items, typename Append>
void appendObjects(std::string &result, std::string_view name,
                   const Items &items, Append append) {
  result += ",\n  \"" + std::string(name) + "\": [";
  bool first = true;
  for (const auto &item : items) {
    result += first ? "\n    {" : ",\n    {";
    first = false;
    JsonFields fields(result, "      ");
    append(fields, item);
    result += "\n    }";
  }
  result += items.empty() ? "]" : "\n  ]";
}

void appendPackageIndex(std::string &result, const DocumentationIndex &index) {
  appendObjects(result, "packages", index.packages,
                [](JsonFields &fields, const DocumentationPackage &package) {
                  fields.string("identity", package.identity);
                  fields.string("name", package.name);
                  fields.string("version", package.version);
                  fields.string("description", package.description);
                  fields.string("license", package.license);
                  fields.string("readmeMarkdown", package.readmeMarkdown);
                  fields.strings("dependencies", package.dependencies);
                  fields.boolean("selected", package.selected);
                });
  appendObjects(result, "modules", index.modules,
                [](JsonFields &fields, const DocumentationModule &module) {
                  fields.string("key", module.key);
                  fields.string("packageIdentity", module.packageIdentity);
                  fields.string("name", module.name);
                  fields.string("importName", module.importName);
                  fields.strings("units", module.units);
                  fields.optional("documentationMarkdown",
                                  module.documentationMarkdown);
                  fields.strings("reexports", module.reexports);
                  fields.boolean("executable", module.executable);
                  fields.strings("targets", module.targets);
                });
  appendObjects(result, "conformances", index.conformances,
                [](JsonFields &fields, const DocumentationConformance &entry) {
                  fields.string("packageIdentity", entry.packageIdentity);
                  fields.string("module", entry.module);
                  fields.string("moduleKey", entry.moduleKey);
                  fields.string("conceptKey", entry.conceptKey);
                  fields.strings("argumentKeys", entry.argumentKeys);
                  fields.text("presentation", entry.presentation);
                  fields.optional("documentationMarkdown",
                                  entry.documentationMarkdown);
                  fields.source(entry.source);
                });
}
} // namespace

std::string serializeDocumentationIndexJson(const DocumentationIndex &index) {
  std::string result;
  result += "{\n  \"schema\": ";
  appendEscapedJsonString(result, documentationIndexSchema);
  result += ",\n  \"version\": " + std::to_string(index.version);
  if (!index.packageName.empty()) {
    result += ",\n  \"packageName\": ";
    appendEscapedJsonString(result, index.packageName);
    result += ",\n  \"packageVersion\": ";
    appendEscapedJsonString(result, index.packageVersion);
  }
  result += ",\n  \"declarations\": [";
  for (std::size_t declarationIndex = 0;
       declarationIndex < index.declarations.size(); ++declarationIndex) {
    const DocumentationDeclaration &entry =
        index.declarations[declarationIndex];
    result += declarationIndex == 0 ? "\n" : ",\n";
    result += "    {\n      \"key\": ";
    appendEscapedJsonString(result, entry.key);
    result += ",\n      \"groupKey\": ";
    appendEscapedJsonString(result, entry.groupKey);
    result += ",\n      \"kind\": ";
    appendEscapedJsonString(result, documentationKindName(entry.kind));
    result += ",\n      \"name\": ";
    appendEscapedJsonString(result, entry.name);
    result += ",\n      \"qualifiedName\": ";
    appendEscapedJsonString(result, entry.qualifiedName);
    result += ",\n      \"ownerQualifiedName\": ";
    appendOptionalString(result, entry.ownerQualifiedName);
    result += ",\n      \"signature\": ";
    appendOptionalString(result, entry.signature);
    result += ",\n      \"documentationMarkdown\": ";
    appendOptionalString(result, entry.documentationMarkdown);
    result += ",\n      \"traits\": ";
    if (!entry.traits) {
      result += "null";
    } else {
      result += "{\n        \"ownership\": ";
      appendEscapedJsonString(result, entry.traits->ownership);
      result += ",\n        \"drop\": ";
      appendEscapedJsonString(result, entry.traits->drop);
      result += ",\n        \"copyable\": ";
      appendBoolean(result, entry.traits->copyable);
      result += ",\n        \"movable\": ";
      appendBoolean(result, entry.traits->movable);
      result += ",\n        \"copyAssignable\": ";
      appendBoolean(result, entry.traits->copyAssignable);
      result += ",\n        \"moveAssignable\": ";
      appendBoolean(result, entry.traits->moveAssignable);
      result += ",\n        \"containsBorrowedState\": ";
      appendBoolean(result, entry.traits->containsBorrowedState);
      result += ",\n        \"transferCapable\": ";
      appendBoolean(result, entry.traits->transferCapable);
      result += ",\n        \"shareCapable\": ";
      appendBoolean(result, entry.traits->shareCapable);
      result += "\n      }";
    }
    result += ",\n      \"source\": {\n        \"unit\": ";
    appendEscapedJsonString(result, entry.source.unit);
    result += ",\n        \"line\": " + std::to_string(entry.source.line) +
              ",\n        \"start\": " + std::to_string(entry.source.start) +
              ",\n        \"end\": " + std::to_string(entry.source.end) +
              "\n      },\n      \"mutableBinding\": ";
    appendBoolean(result, entry.mutableBinding);
    result += ",\n      \"staticMember\": ";
    appendBoolean(result, entry.staticMember);
    if (entry.package)
      appendPackageFacts(result, *entry.package);
    result += "\n    }";
  }
  if (!index.declarations.empty()) {
    result += '\n';
  }
  result += "  ]";
  if (!index.packageName.empty())
    appendPackageIndex(result, index);
  result += "\n}\n";
  return result;
}

} // namespace lang
