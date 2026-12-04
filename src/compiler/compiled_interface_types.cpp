#include "gti/compiled_interface_types.h"
#include "gti/compiled_interface_names.h"
#include "gti/compiled_mir.h"
#include "gti/compiled_scalar_signature.h"
#include "gti/lowered_program.h"
#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
namespace lang {
namespace {
constexpr std::string_view magic = "gti.nominal-interface.2:";
constexpr std::string_view aliasMagic = "gti.nominal-interface.3:";
constexpr std::size_t limit = 1024 * 1024;
struct Field {
  std::string name, type, initial;
  AccessModifier access = AccessModifier::Public;
  bool mutableBinding = false;
};
struct Nominal {
  std::string name;
  PersistentDeclarationOwner owner;
  bool enumeration = false, exported = false;
  ClassKind kind = ClassKind::Struct;
  bool defaultDeclared = false;
  AccessModifier defaultAccess = AccessModifier::Public;
  std::string underlying;
  std::vector<Field> fields;
  std::vector<std::pair<std::string, EnumConstant>> values;
};
struct Interface {
  PersistentDeclarationOwner owner;
  std::vector<Nominal> types;
  std::map<std::string, std::string> aliases;
};
[[noreturn]] void invalid(std::string_view message) {
  throw std::invalid_argument("compiled nominal interface: " +
                              std::string(message));
}
void identifier(std::string_view name) {
  auto alpha = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
  };
  if (name.empty() || name.size() > 1024 || !alpha(name.front()) ||
      !std::all_of(name.begin(), name.end(),
                   [&](char c) { return alpha(c) || (c >= '0' && c <= '9'); }))
    invalid("requires unqualified identifiers");
}
void put(std::string &out, std::string_view value) {
  if (value.size() > 16384 || out.size() + value.size() + 8 > limit)
    invalid("metadata size limit exceeded");
  out += std::to_string(value.size()) + ":" + std::string(value);
}
struct Reader {
  std::string_view bytes;
  std::string get() {
    const auto colon = bytes.find(':');
    std::size_t size = 0;
    if (colon == bytes.npos || colon == 0 || colon > 5)
      invalid("malformed field");
    auto parsed = std::from_chars(bytes.data(), bytes.data() + colon, size);
    if (parsed.ec != std::errc{} || parsed.ptr != bytes.data() + colon ||
        size > 16384 || size > bytes.size() - colon - 1)
      invalid("malformed field length");
    bytes.remove_prefix(colon + 1);
    std::string result(bytes.substr(0, size));
    bytes.remove_prefix(size);
    return result;
  }
  std::uint64_t number(std::uint64_t maximum) {
    const auto value = get();
    std::uint64_t result = 0;
    auto parsed =
        std::from_chars(value.data(), value.data() + value.size(), result);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() ||
        result > maximum || std::to_string(result) != value)
      invalid("invalid integer field");
    return result;
  }
};
std::string encode(const Interface &value) {
  if (value.types.empty() && value.aliases.empty())
    return {};
  std::string out(value.aliases.empty() ? magic : aliasMagic);
  put(out, value.owner.package);
  put(out, value.owner.target);
  put(out, value.owner.module);
  put(out, std::to_string(value.types.size()));
  for (const auto &type : value.types) {
    put(out, type.name);
    put(out, type.owner.package);
    put(out, type.owner.target);
    put(out, type.owner.module);
    put(out, type.enumeration ? "enum" : "class");
    put(out, type.exported ? "1" : "0");
    put(out, std::to_string(static_cast<unsigned>(type.kind)));
    put(out, type.defaultDeclared ? "1" : "0");
    put(out, std::to_string(static_cast<unsigned>(type.defaultAccess)));
    put(out, type.underlying);
    put(out, std::to_string(type.fields.size()));
    for (const auto &f : type.fields) {
      put(out, f.name);
      put(out, f.type);
      put(out, std::to_string(static_cast<unsigned>(f.access)));
      put(out, f.mutableBinding ? "1" : "0");
      put(out, f.initial);
    }
    put(out, std::to_string(type.values.size()));
    for (const auto &[name, constant] : type.values) {
      put(out, name);
      put(out, constant.negative ? "1" : "0");
      put(out, std::to_string(constant.magnitude));
    }
  }
  if (!value.aliases.empty()) {
    put(out, std::to_string(value.aliases.size()));
    for (const auto &[name, target] : value.aliases) {
      put(out, name);
      put(out, target);
    }
  }
  return out;
}
Interface decode(std::string_view bytes) {
  if (bytes.empty())
    return {};
  const bool hasAliases = bytes.starts_with(aliasMagic);
  if (bytes.size() > limit || (!hasAliases && !bytes.starts_with(magic)))
    invalid("unsupported metadata");
  Reader reader{bytes.substr((hasAliases ? aliasMagic : magic).size())};
  Interface result;
  result.owner = {reader.get(), reader.get(), reader.get(), {}};
  const auto count = reader.number(64);
  std::size_t fields = 0;
  for (std::size_t i = 0; i < count; ++i) {
    Nominal t;
    t.name = reader.get();
    t.owner = {reader.get(), reader.get(), reader.get(), {}};
    if (!isCompiledInterfaceName(t.name))
      invalid("invalid qualified declaration name");
    if (!result.types.empty() && result.types.back().name >= t.name)
      invalid("duplicate or unordered type");
    const auto kind = reader.get();
    if (kind != "enum" && kind != "class")
      invalid("unknown declaration kind");
    t.enumeration = kind == "enum";
    t.exported = reader.number(1);
    t.kind = static_cast<ClassKind>(
        reader.number(static_cast<unsigned>(ClassKind::Struct)));
    t.defaultDeclared = reader.number(1);
    t.defaultAccess = static_cast<AccessModifier>(
        reader.number(static_cast<unsigned>(AccessModifier::Public)));
    if ((!t.defaultDeclared && t.defaultAccess != AccessModifier::Public) ||
        (t.enumeration && t.defaultDeclared))
      invalid("invalid default constructor contract");
    t.underlying = reader.get();
    const auto size = reader.number(256);
    fields += size;
    if (fields > 1024)
      invalid("too many fields");
    std::set<std::string> names;
    for (std::size_t n = 0; n < size; ++n) {
      Field f;
      f.name = reader.get();
      identifier(f.name);
      if (!names.insert(f.name).second)
        invalid("duplicate field");
      f.type = reader.get();
      f.access = static_cast<AccessModifier>(
          reader.number(static_cast<unsigned>(AccessModifier::Public)));
      f.mutableBinding = reader.number(1);
      f.initial = reader.get();
      t.fields.push_back(std::move(f));
    }
    const auto values = reader.number(256);
    for (std::size_t n = 0; n < values; ++n) {
      auto name = reader.get();
      identifier(name);
      if (!names.insert(name).second)
        invalid("duplicate enumerator");
      const bool negative = reader.number(1);
      const auto magnitude = reader.number(UINT64_MAX);
      if (negative && !magnitude)
        invalid("negative zero enumerator");
      t.values.push_back({std::move(name), {negative, magnitude}});
    }
    if ((t.enumeration && (t.underlying.empty() || !t.fields.empty())) ||
        (!t.enumeration && (!t.underlying.empty() || !t.values.empty())))
      invalid("inconsistent declaration shape");
    result.types.push_back(std::move(t));
  }
  if (hasAliases) {
    const auto aliasCount = reader.number(256);
    for (std::size_t i = 0; i < aliasCount; ++i) {
      auto name = reader.get();
      if (!isCompiledInterfaceName(name) ||
          std::any_of(result.types.begin(), result.types.end(),
                      [&](const auto &n) { return n.name == name; }) ||
          !result.aliases.emplace(std::move(name), reader.get()).second)
        invalid("invalid or duplicate public alias");
    }
  }
  if (!reader.bytes.empty() || encode(result) != bytes)
    invalid("noncanonical metadata");
  return result;
}
void bind(PersistentTypeRegistry &registry, const Nominal &n,
          const PersistentDeclarationOwner &owner, std::size_t id) {
  if (n.enumeration) {
    EnumTypeInfo info;
    info.id = id;
    info.qualifiedName = n.name;
    registry.bind(info, owner);
  } else {
    ClassTypeInfo info;
    info.id = id;
    info.qualifiedName = n.name;
    info.kind = n.kind;
    registry.bind(info, owner);
  }
}
PersistentTypeRegistry synthetic(const Interface &value) {
  PersistentTypeRegistry registry;
  for (std::size_t i = 0; i < value.types.size(); ++i)
    bind(registry, value.types[i], value.types[i].owner, i + 1);
  return registry;
}
SemanticType nominalType(const Nominal &n, std::size_t id) {
  SemanticType t(n.enumeration ? SemanticType::Enum : SemanticType::Class);
  if (n.enumeration)
    t.enumId = id;
  else
    t.classId = id;
  return t;
}
bool primitive(const SemanticType &t) {
  return t.kind != SemanticType::Class && t.kind != SemanticType::Enum &&
         t.kind != SemanticType::Reference && isCompiledScalarResultType(t);
}
bool plainValue(const SemanticType &t) {
  if (t != SemanticType::Void && primitive(t))
    return true;
  if (t.kind != SemanticType::Class && t.kind != SemanticType::Enum)
    return false;
  return t == nominalType(Nominal{.enumeration = t.kind == SemanticType::Enum},
                          t.kind == SemanticType::Class ? t.classId : t.enumId);
}
const LoweredDeclaration &declaration(const LoweredProgram &program,
                                      const SemanticType &type) {
  for (const auto &d : program.declarations()) {
    if (const auto *c = std::get_if<LoweredClassDeclaration>(&d.payload);
        c && type.kind == SemanticType::Class && c->id == type.classId)
      return d;
    if (const auto *e = std::get_if<LoweredEnumDeclaration>(&d.payload);
        e && type.kind == SemanticType::Enum && e->id == type.enumId)
      return d;
  }
  invalid("missing nominal declaration");
}
SourceUnitId sourceUnit(const LoweredProgram &program,
                        const SemanticType &type) {
  const auto &d = declaration(program, type);
  if (const auto *c = std::get_if<LoweredClassDeclaration>(&d.payload))
    return c->sourceUnit;
  return std::get<LoweredEnumDeclaration>(d.payload).sourceUnit;
}
PersistentDeclarationOwner
ownerFor(SourceUnitId unit, SourceUnitId root,
         const PersistentDeclarationOwner &owner,
         std::span<const CompiledInterfaceUnit> units) {
  if (unit == root)
    return owner;
  for (const auto &binding : units)
    if (binding.sourceUnit == unit)
      return binding.owner;
  invalid("nominal declaration has no compiled library owner");
}
SourceUnitId unitFor(const PersistentDeclarationOwner &owner, SourceUnitId root,
                     const PersistentDeclarationOwner &rootOwner,
                     std::span<const CompiledInterfaceUnit> units) {
  if (owner == rootOwner)
    return root;
  for (const auto &binding : units)
    if (binding.owner == owner)
      return binding.sourceUnit;
  invalid("missing defining compiled library for nominal declaration");
}
std::string initializer(const LoweredProgram &program,
                        const LoweredStorageDeclaration &storage) {
  if (!storage.hasInitializer)
    return {};
  if (storage.emptyRecordInitializer)
    return "{}";
  if (!storage.initializerConstant)
    invalid("field default requires a resolved scalar constant");
  const auto &value = *storage.initializerConstant;
  if (const auto *i = std::get_if<ConstantInteger>(&value))
    return "i" + std::string(i->negative ? "-" : "") +
           std::to_string(i->magnitude);
  if (const auto *b = std::get_if<bool>(&value))
    return *b ? "b1" : "b0";
  if (const auto *f = std::get_if<BinaryFloat>(&value))
    return "f" + std::to_string(f->bits);
  if (const auto *c = std::get_if<CharacterLiteral>(&value))
    return "c" + std::to_string(c->value);
  if (const auto *e = std::get_if<ConstantEnum>(&value)) {
    const auto &owner = std::get<LoweredEnumDeclaration>(
        declaration(program, storage.type).payload);
    for (const auto &item : owner.enumerators)
      if (item.value.negative == e->value.negative &&
          item.value.magnitude == e->value.magnitude)
        return "e" + item.name;
  }
  invalid("unsupported field default constant");
}
Nominal project(const LoweredProgram &program,
                const PersistentDeclarationOwner &owner,
                const SemanticType &type,
                const PersistentTypeRegistry &registry) {
  const auto &d = declaration(program, type);
  Nominal result;
  result.owner = owner;
  if (d.ownerClass)
    invalid("nested class-owned declarations require owner metadata");
  if (const auto *c = std::get_if<LoweredClassDeclaration>(&d.payload)) {
    if (c->declaresOtherConstructors || c->declaresMemberFunctions ||
        c->declaresDestructor || c->declaresNestedTypes ||
        c->kind == ClassKind::Union || c->kind == ClassKind::Interface ||
        !c->genericParameters.empty() || !c->bases.empty() ||
        c->definitionFamilyPrimary || c->exactSpecializationPrimary ||
        c->forwardDeclaration || c->polymorphic || c->compilerPrivate ||
        c->reflectPrivate || c->cAbiRecord || c->cOpaqueHandle ||
        c->requiresActiveDropState || c->traits.containsBorrowedState ||
        c->compilerCapability != CompilerCapabilityTypeKind::None ||
        c->computedTypeProjection != ComputedTypeProjectionKind::None ||
        c->transferPolicy != ConcurrencyCapabilityPolicy::Structural ||
        c->sharePolicy != ConcurrencyCapabilityPolicy::Structural ||
        c->defaultConstructor == SpecialMemberStatus::Declared ||
        c->copyConstructor != SpecialMemberStatus::Generated ||
        c->moveConstructor != SpecialMemberStatus::Generated ||
        c->copyAssignment == SpecialMemberStatus::Declared ||
        c->moveAssignment == SpecialMemberStatus::Declared ||
        c->destructor != SpecialMemberStatus::Generated)
      invalid("record requires concrete generated value lifecycle without "
              "bases or custom policy");
    result.name = c->qualifiedName;
    result.kind = c->kind;
    result.exported = c->explicitlyExported;
    result.defaultDeclared = c->defaultedDefaultAccess.has_value();
    result.defaultAccess =
        c->defaultedDefaultAccess.value_or(AccessModifier::Public);
    for (const auto &member : program.declarations()) {
      if (member.ownerClass != c->id)
        continue;
      // Source constructor policy comes from the declaration-complete class
      // record. This inventory contains only reached executable instances,
      // including consumer-local designated construction.
      if (std::get_if<LoweredConstructorDeclaration>(&member.payload))
        continue;
      if (std::get_if<LoweredFunctionDeclaration>(&member.payload) ||
          std::get_if<LoweredDestructorDeclaration>(&member.payload))
        invalid("record methods require callable member metadata");
      const auto *storage =
          std::get_if<LoweredStorageDeclaration>(&member.payload);
      if (!storage) {
        if (!std::get_if<LoweredAccessDeclaration>(&member.payload))
          invalid("record member requires additional interface metadata");
        continue;
      }
      if (storage->staticStorage || !plainValue(storage->type))
        invalid("record fields require plain values without static storage");
      const auto *symbol = program.findSymbol(storage->symbol);
      if (!symbol)
        invalid("missing field symbol");
      result.fields.push_back({symbol->name,
                               writePersistentType(storage->type, registry),
                               initializer(program, *storage), symbol->access,
                               symbol->mutableBinding});
    }
  } else {
    const auto &e = std::get<LoweredEnumDeclaration>(d.payload);
    if (e.payload || e.compilerPrivate || !e.genericParameters.empty())
      invalid("requires concrete integral enum");
    result.name = e.qualifiedName;
    result.enumeration = true;
    result.exported = e.explicitlyExported;
    result.underlying = writePersistentType(e.underlyingType, registry);
    for (const auto &v : e.enumerators)
      result.values.push_back({v.name, v.value});
  }
  if (!isCompiledInterfaceName(result.name))
    invalid("invalid qualified declaration name");
  return result;
}
std::uint64_t number(std::string_view text) {
  std::uint64_t value = 0;
  auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
  if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
      std::to_string(value) != text)
    invalid("noncanonical field default");
  return value;
}
std::string initialSource(const Field &field, const Interface &interface,
                          const PersistentTypeRegistry &registry,
                          std::string_view aliasPrefix) {
  const auto type = readPersistentType(field.type, registry);
  // Omitted initializers must remain absent in the consumer. Its ordinary
  // construction checks then require the same fields as the producer.
  if (field.initial.empty())
    return {};
  if (field.initial == "{}" && type.kind == SemanticType::Class)
    return "{}";
  const char kind = field.initial.front();
  auto payload = std::string_view(field.initial).substr(1);
  if (kind == 'i') {
    const bool negative = payload.starts_with('-');
    if (negative)
      payload.remove_prefix(1);
    const auto magnitude = number(payload);
    const auto domain = constantIntegerDomain(type);
    if (!domain || (negative && magnitude == 0) ||
        !convertConstantToType(ConstantInteger{negative, magnitude, *domain},
                               type)
             .value)
      invalid("integer default does not fit field");
    return " = " + field.initial.substr(1);
  }
  if (kind == 'b' && type == SemanticType::Bool &&
      (payload == "0" || payload == "1"))
    return payload == "1" ? " = true" : " = false";
  if (kind == 'e' && type.kind == SemanticType::Enum) {
    const auto name = registry.qualifiedName(type);
    for (const auto &nominal : interface.types)
      if (nominal.name == name)
        for (const auto &[enumerator, value] : nominal.values)
          if (enumerator == payload)
            return " = " + compiledInterfaceAliasName(name, aliasPrefix) +
                   "::" + enumerator;
    invalid("unknown default enumerator");
  }
  if (kind == 'f' &&
      (type == SemanticType::Float || type == SemanticType::Double)) {
    const auto bits = number(payload);
    const bool wide = type == SemanticType::Double;
    if (!wide && bits > UINT32_MAX)
      invalid("float default width mismatch");
    const auto value = wide ? std::bit_cast<double>(bits)
                            : static_cast<double>(std::bit_cast<float>(
                                  static_cast<std::uint32_t>(bits)));
    if (!std::isfinite(value))
      invalid("nonfinite field default");
    char buffer[1024];
    const auto converted = std::to_chars(buffer, buffer + sizeof(buffer), value,
                                         std::chars_format::fixed);
    if (converted.ec != std::errc{})
      invalid("float default spelling failed");
    std::string spelling(buffer, converted.ptr);
    if (spelling.find_first_of(".eE") == std::string::npos)
      spelling += ".0";
    return " = " + spelling + (wide ? "d" : "");
  }
  if (kind == 'c' && type == SemanticType::Char) {
    const auto value = number(payload);
    std::string spelling;
    switch (value) {
    case 0:
      spelling = "\\0";
      break;
    case '\n':
      spelling = "\\n";
      break;
    case '\r':
      spelling = "\\r";
      break;
    case '\t':
      spelling = "\\t";
      break;
    case '\\':
      spelling = "\\\\";
      break;
    case '\'':
      spelling = "\\'";
      break;
    default:
      if (value < 32 || value > 126)
        invalid("character default requires a source literal");
      spelling = static_cast<char>(value);
    }
    return " = '" + spelling + "'";
  }
  invalid("default kind does not match field type");
}
} // namespace
void validateCompiledInterfaceUnits(
    std::span<const CompiledInterfaceUnit> units) {
  if (units.size() > 65)
    invalid("too many compiled interface units");
  std::set<SourceUnitId> sources;
  std::set<std::string> owners;
  for (const auto &unit : units) {
    const auto key = writePersistentFunctionKey(
        {.owner = unit.owner, .qualifiedName = "owner"});
    if (!unit.sourceUnit || !unit.owner.unit.empty() ||
        !sources.insert(unit.sourceUnit).second || !owners.insert(key).second)
      invalid("conflicting compiled interface unit ownership");
  }
}
std::string compiledInterfaceNamespaceSource(std::string_view name,
                                             std::string declaration,
                                             std::size_t *declarationStart) {
  if (!isCompiledInterfaceName(name))
    invalid("invalid qualified declaration name");
  std::string source;
  std::size_t depth = 0;
  for (auto separator = name.find("::"); separator != name.npos;
       separator = name.find("::")) {
    source += "namespace " + std::string(name.substr(0, separator)) + " {\n";
    name.remove_prefix(separator + 2);
    ++depth;
  }
  if (declarationStart)
    *declarationStart = source.size();
  source += declaration;
  for (std::size_t i = 0; i < depth; ++i)
    source += "}\n";
  return source;
}
std::string
compiledInterfaceTypeSpelling(const SemanticType &type,
                              const PersistentTypeRegistry &registry,
                              std::string_view aliasPrefix) {
  if (primitive(type))
    return std::string(compiledScalarTypeSpelling(type));
  if (type.kind == SemanticType::Reference && type.arguments.size() == 1)
    return (type.referenceAccess == AccessMode::Mutable ? "mut " : "") +
           compiledInterfaceTypeSpelling(type.arguments.front(), registry,
                                         aliasPrefix) +
           "&";
  if (plainValue(type))
    return compiledInterfaceAliasName(registry.qualifiedName(type),
                                      aliasPrefix);
  invalid("unsupported type recipe");
}
std::string
projectCompiledInterfaceTypes(const LoweredProgram &program, SourceUnitId root,
                              const PersistentDeclarationOwner &owner,
                              std::span<const SemanticType> roots,
                              std::span<const CompiledInterfaceUnit> units,
                              std::span<const CompiledInterfaceAlias> aliases) {
  validateCompiledInterfaceUnits(units);
  std::map<std::string, SemanticType> closure;
  std::function<void(const SemanticType &)> collect =
      [&](const SemanticType &t) {
        if (t.kind == SemanticType::Reference && t.arguments.size() == 1) {
          collect(t.arguments.front());
          return;
        }
        if (primitive(t))
          return;
        if (!plainValue(t))
          invalid("unsupported nominal type arguments");
        const auto &d = declaration(program, t);
        const auto name =
            t.kind == SemanticType::Class
                ? std::get<LoweredClassDeclaration>(d.payload).qualifiedName
                : std::get<LoweredEnumDeclaration>(d.payload).qualifiedName;
        if (closure.contains(name)) {
          if (closure.at(name) != t)
            invalid("conflicting nominal names");
          return;
        }
        if (closure.size() >= 64)
          invalid("too many nominal declarations");
        closure.emplace(name, t);
        if (t.kind == SemanticType::Class)
          for (const auto &member : program.declarations())
            if (member.ownerClass == t.classId)
              if (const auto *field =
                      std::get_if<LoweredStorageDeclaration>(&member.payload))
                collect(field->type);
      };
  for (const auto &type : roots)
    collect(type);
  if (aliases.size() > 256)
    invalid("too many public aliases");
  for (const auto &alias : aliases) {
    if (!plainValue(alias.type))
      invalid("public alias requires source interface metadata");
    collect(alias.type);
  }
  Interface value{.owner = owner};
  PersistentTypeRegistry registry;
  for (const auto &[name, type] : closure)
    bind(registry,
         Nominal{.name = name, .enumeration = type.kind == SemanticType::Enum},
         ownerFor(sourceUnit(program, type), root, owner, units),
         type.kind == SemanticType::Class ? type.classId : type.enumId);
  for (const auto &[name, type] : closure)
    value.types.push_back(project(
        program, ownerFor(sourceUnit(program, type), root, owner, units), type,
        registry));
  for (const auto &alias : aliases)
    if (!value.aliases
             .emplace(alias.name, writePersistentType(alias.type, registry))
             .second)
      invalid("duplicate public alias");
  const auto bytes = encode(value);
  (void)compiledInterfaceTypeSource(
      bytes); // Also verify closure, recipes and cycles.
  return bytes;
}
std::vector<CompiledMirField>
compiledMirInterfaceFields(std::string_view bytes,
                           std::span<const SemanticType> parameters) {
  for (const auto &parameter : parameters) {
    if (parameter.kind != SemanticType::Reference ||
        parameter.arguments.size() != 1 ||
        parameter.arguments.front().kind != SemanticType::Class)
      continue;
    const auto value = decode(bytes);
    auto registry = synthetic(value);
    auto id = parameter.arguments.front().classId;
    if (!id || id > value.types.size() || value.types[id - 1].enumeration)
      invalid("unknown MIR reference record");
    std::vector<CompiledMirField> fields;
    for (const auto &field : value.types[id - 1].fields)
      fields.push_back(
          {readPersistentType(field.type, registry), field.mutableBinding});
    return fields;
  }
  return {};
}
PersistentTypeRegistry
compiledInterfaceSyntheticRegistry(std::string_view bytes) {
  const auto value = decode(bytes);
  auto registry = synthetic(value);
  // Source projection is the structural metadata validator, including cycles.
  (void)compiledInterfaceTypeSource(bytes);
  return registry;
}
PersistentTypeRegistry
compiledInterfaceTypeRegistry(const LoweredProgram &program, SourceUnitId root,
                              std::string_view bytes,
                              std::span<const CompiledInterfaceUnit> units,
                              bool allowUnreachedDeclarations) {
  validateCompiledInterfaceUnits(units);
  const auto value = decode(bytes);
  for (const auto &unit : units)
    if (!bytes.empty() && unit.sourceUnit == root && unit.owner != value.owner)
      invalid("nominal metadata root owner disagrees with its library");
  PersistentTypeRegistry registry;
  std::vector<SemanticType> types;
  Interface expected{.owner = value.owner};
  for (const auto &n : value.types) {
    const auto definingUnit = unitFor(n.owner, root, value.owner, units);
    std::optional<SemanticType> type;
    for (const auto &d : program.declarations()) {
      if (const auto *c = std::get_if<LoweredClassDeclaration>(&d.payload);
          c && !n.enumeration && c->sourceUnit == definingUnit &&
          c->qualifiedName == n.name)
        type = nominalType(n, c->id);
      if (const auto *e = std::get_if<LoweredEnumDeclaration>(&d.payload);
          e && n.enumeration && e->sourceUnit == definingUnit &&
          e->qualifiedName == n.name)
        type = e->type;
    }
    if (!type && allowUnreachedDeclarations)
      continue;
    if (!type)
      invalid("imported declaration is missing");
    bind(registry, n, n.owner, n.enumeration ? type->enumId : type->classId);
    types.push_back(*type);
    expected.types.push_back(n);
  }
  if (!value.aliases.empty()) {
    std::set<std::string_view> matched;
    for (const auto &d : program.declarations()) {
      const auto *alias = std::get_if<LoweredTypeAliasDeclaration>(&d.payload);
      if (d.ownerClass || !alias || alias->sourceUnit != root)
        continue;
      const auto target = value.aliases.find(alias->qualifiedName);
      if (target == value.aliases.end())
        continue;
      if (!matched.insert(alias->qualifiedName).second ||
          !alias->explicitlyExported || alias->compilerPrivate || d.generic ||
          !plainValue(alias->type) ||
          writePersistentType(alias->type, registry) != target->second)
        invalid("imported alias contract mismatch");
    }
    if (!allowUnreachedDeclarations && matched.size() != value.aliases.size())
      invalid("imported alias is missing");
  }
  Interface actual{.owner = value.owner};
  for (std::size_t i = 0; i < types.size(); ++i)
    actual.types.push_back(
        project(program, expected.types[i].owner, types[i], registry));
  if (encode(actual) != encode(expected))
    invalid("imported nominal declaration contract mismatch");
  return registry;
}
std::vector<PersistentDeclarationOwner>
compiledInterfaceDependencies(std::string_view bytes) {
  const auto value = decode(bytes);
  std::vector<PersistentDeclarationOwner> owners;
  for (const auto &type : value.types)
    if (type.owner != value.owner &&
        std::find(owners.begin(), owners.end(), type.owner) == owners.end())
      owners.push_back(type.owner);
  return owners;
}
std::vector<std::string>
compiledInterfaceDeclarationNames(std::string_view bytes) {
  std::vector<std::string> result;
  const auto interface = decode(bytes);
  for (const auto &type : interface.types)
    result.push_back(type.name);
  for (const auto &[name, target] : interface.aliases)
    result.push_back(name);
  return result;
}
std::string compiledInterfaceTypeSource(std::string_view bytes,
                                        std::string_view aliasPrefix) {
  const auto value = decode(bytes);
  const auto registry = synthetic(value);
  std::map<std::string, std::size_t> names;
  for (std::size_t i = 0; i < value.types.size(); ++i)
    names.emplace(value.types[i].name, i);
  std::vector<unsigned> state(value.types.size());
  std::string source;
  std::function<void(std::size_t)> emit = [&](std::size_t index) {
    if (state[index] == 2)
      return;
    if (state[index] == 1)
      invalid("recursive value layout");
    state[index] = 1;
    const auto &n = value.types[index];
    for (const auto &f : n.fields) {
      const auto t = readPersistentType(f.type, registry);
      if (!plainValue(t))
        invalid("unsupported field type");
      if (t.kind == SemanticType::Class || t.kind == SemanticType::Enum)
        emit(names.at(registry.qualifiedName(t)));
    }
    const std::string base(compiledInterfaceBaseName(n.name));
    std::string definition = n.exported ? "export " : "";
    if (n.enumeration) {
      const auto underlying = readPersistentType(n.underlying, registry);
      if (underlying.kind < SemanticType::Int8 ||
          underlying.kind > SemanticType::UInt64)
        invalid("enum underlying type is not integral");
      definition += "enum class " + base + " : " +
                    compiledInterfaceTypeSpelling(underlying, registry) + " {";
      for (const auto &[name, c] : n.values)
        definition += name + " = " + (c.negative ? "-" : "") +
                      std::to_string(c.magnitude) + ",";
    } else {
      definition +=
          (n.kind == ClassKind::Struct ? "struct " : "class ") + base + " {";
      for (const auto &f : n.fields) {
        definition += f.access == AccessModifier::Public      ? "public: "
                      : f.access == AccessModifier::Protected ? "protected: "
                                                              : "private: ";
        definition +=
            (f.mutableBinding ? "mut " : "") +
            compiledInterfaceTypeSpelling(readPersistentType(f.type, registry),
                                          registry, aliasPrefix) +
            " " + f.name + initialSource(f, value, registry, aliasPrefix) + ";";
      }
      if (n.defaultDeclared) {
        definition += n.defaultAccess == AccessModifier::Public ? "public: "
                      : n.defaultAccess == AccessModifier::Protected
                          ? "protected: "
                          : "private: ";
        definition += base + "() = default;";
      }
    }
    definition += "};\n";
    if (n.owner == value.owner)
      source += compiledInterfaceNamespaceSource(n.name, std::move(definition));
    if (!aliasPrefix.empty() && (n.owner == value.owner || n.exported))
      source += "using " + compiledInterfaceAliasName(n.name, aliasPrefix) +
                " = " + n.name + ";\n";
    state[index] = 2;
  };
  for (std::size_t i = 0; i < value.types.size(); ++i)
    emit(i);
  for (const auto &[name, target] : value.aliases) {
    const auto type = readPersistentType(target, registry);
    if (!plainValue(type))
      invalid("unsupported public alias target");
    source += compiledInterfaceNamespaceSource(
        name,
        "export using " + std::string(compiledInterfaceBaseName(name)) + " = " +
            compiledInterfaceTypeSpelling(type, registry, aliasPrefix) + ";\n");
  }
  return source;
}
} // namespace lang
