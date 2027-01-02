#include "gti/instance_requests.h"

#include "gti/mir.h"

#include <algorithm>
#include <charconv>
#include <stdexcept>

namespace lang {
namespace {
using EntryId = InstanceRequestTable::Index;
using Instance = HirConstantInstances::Instance;

// An entry is one of these letters and then its fields, each after a space. A
// field that refers to another entry has a '#' before its number. A lambda's
// type is its identity.
constexpr char nameEntry = 'n';
constexpr char closureEntry = 'c';
constexpr char typeEntry = 't';
constexpr char instanceEntry = 'i';
constexpr char callableEntry = 'p';

class EntryWriter {
public:
  explicit EntryWriter(char kind) : text(1, kind) {}
  template <typename Value> void number(Value value) {
    text += ' ';
    text += std::to_string(static_cast<std::uint64_t>(value));
  }
  void entry(EntryId index) {
    text += " #";
    text += std::to_string(index);
  }
  std::string text;
};

class EntryReader {
public:
  EntryReader(std::string_view entry, char kind) : rest(entry) {
    if (rest.empty() || rest.front() != kind)
      throw std::invalid_argument("an instance request is damaged");
    rest.remove_prefix(1);
  }
  template <typename Value = std::uint64_t> Value number() {
    return static_cast<Value>(field(false));
  }
  EntryId entry() { return static_cast<EntryId>(field(true)); }

private:
  std::uint64_t field(bool index) {
    const std::string_view start = index ? " #" : " ";
    std::uint64_t value = 0;
    if (rest.starts_with(start)) {
      rest.remove_prefix(start.size());
      const auto [end, error] =
          std::from_chars(rest.data(), rest.data() + rest.size(), value);
      if (error == std::errc{}) {
        rest.remove_prefix(static_cast<std::size_t>(end - rest.data()));
        return value;
      }
    }
    throw std::invalid_argument("an instance request is damaged");
  }
  std::string_view rest;
};

std::string nameText(const DeclarationNames::Name &name) {
  const auto &[file, qualified, before] = name;
  std::string text(1, nameEntry);
  text += std::to_string(before) + '\n' + qualified + '\n' + file;
  return text;
}

DeclarationNames::Name readName(std::string_view text) {
  const auto first = text.find('\n');
  const auto second =
      first == std::string_view::npos ? first : text.find('\n', first + 1);
  std::size_t before = 0;
  if (second == std::string_view::npos || text.front() != nameEntry ||
      std::from_chars(text.data() + 1, text.data() + first, before).ec !=
          std::errc{})
    throw std::invalid_argument("an instance request is damaged");
  return {std::string(text.substr(second + 1)),
          std::string(text.substr(first + 1, second - first - 1)), before};
}

// Of a type that can be written. Its nominal declaration is found by name.
std::optional<SemanticType> readType(const InstanceRequestTable &table,
                                     EntryId index,
                                     const DeclarationNames &names,
                                     const ClosureTypes &closures) {
  if (const std::string_view entry = table.at(index);
      entry.starts_with(closureEntry)) {
    const auto found = closures.find(entry.substr(1));
    return found == closures.end() ? std::nullopt
                                   : std::optional(found->second);
  }
  EntryReader in(table.at(index), typeEntry);
  SemanticType type(in.number<SemanticType::Kind>());
  type.nativeCScalar = in.number<NativeCScalarKind>();
  type.arrayLength = in.number<decltype(type.arrayLength)>();
  type.referenceAccess = in.number<AccessMode>();
  type.pointerAccess = in.number<AccessMode>();
  type.signatureReceiver = in.number<ReceiverMutability>();
  type.concretePack = in.number() != 0;
  const auto parameter = [&](GenericParameterId &id) {
    if (in.number() == 0)
      return true;
    const auto owner = readName(table.at(in.entry()));
    id = names.parameter({owner, in.number<std::size_t>()});
    return id != 0;
  };
  if (!parameter(type.genericParameterId) ||
      !parameter(type.arrayLengthParameterId))
    return std::nullopt;
  if (type.kind == SemanticType::Class || type.kind == SemanticType::Enum ||
      type.kind == SemanticType::FunctionItem) {
    const Stmt *found = names.find(readName(table.at(in.entry())));
    const SemanticModel &model = names.model();
    if (const auto *owner = stmtAs<ClassDecl>(found)) {
      if (const auto *info = model.findClassType(*owner))
        type.classId = info->id;
    } else if (const auto *choice = stmtAs<EnumDecl>(found)) {
      if (const auto *info = model.findEnumType(*choice))
        type.enumId = info->id;
    } else if (const auto *function = stmtAs<FunctionDecl>(found)) {
      if (const auto *info = model.findFunction(*function))
        type.functionId = info->id;
    }
    if (type.kind == SemanticType::Class  ? !type.classId
        : type.kind == SemanticType::Enum ? !type.enumId
                                          : !type.functionId)
      return std::nullopt;
  }
  for (auto count = in.number(); count != 0; --count) {
    auto argument = readType(table, in.entry(), names, closures);
    if (!argument)
      return std::nullopt;
    type.arguments.push_back(std::move(*argument));
  }
  for (auto count = in.number(); count != 0; --count) {
    auto &value = type.valueArguments.emplace_back();
    value.kind = in.number<CompileTimeValue::Kind>();
    value.value = in.number();
    if (!parameter(value.parameterId))
      return std::nullopt;
  }
  return type;
}

bool plain(const std::vector<CompileTimeValue> &values) {
  return std::ranges::all_of(values, [](const CompileTimeValue &value) {
    return value == CompileTimeValue::uint64(value.value);
  });
}
} // namespace

template <typename Visit>
void InstanceRequestTable::parts(std::string_view entry, Visit visit) {
  for (std::size_t at = 0; at < entry.size();) {
    const auto end = std::min(entry.find(" #", at), entry.size());
    visit(entry.substr(at, end - at), EntryId{0});
    if (end == entry.size())
      return;
    EntryId index = 0;
    const auto [rest, error] = std::from_chars(
        entry.data() + end + 2, entry.data() + entry.size(), index);
    if (error != std::errc{} || !index)
      throw std::invalid_argument("an instance request is damaged");
    visit(" ", index);
    at = static_cast<std::size_t>(rest - entry.data());
  }
}

InstanceRequestTable::Index InstanceRequestTable::add(std::string entry) {
  const auto [found, fresh] =
      known.emplace(std::move(entry), static_cast<EntryId>(entries.size() + 1));
  if (fresh)
    entries.push_back(found->first);
  return found->second;
}

const std::string &InstanceRequestTable::at(EntryId index) const {
  return entries.at(std::size_t{index} - 1);
}

InstanceRequestTable::Index
InstanceRequestTable::adopt(const InstanceRequestTable &other, EntryId index) {
  if (!index)
    return 0;
  const auto &entry = other.at(index);
  if (entry.starts_with(nameEntry))
    return add(entry);
  std::string text;
  parts(entry, [&](std::string_view part, EntryId inner) {
    text += part;
    if (inner)
      text += "#" + std::to_string(adopt(other, inner));
  });
  return add(std::move(text));
}

std::set<std::string> InstanceRequestTable::closures(EntryId index) const {
  const auto &entry = at(index);
  if (entry.starts_with(closureEntry))
    return {entry.substr(1)};
  std::set<std::string> result;
  if (!entry.starts_with(nameEntry))
    parts(entry, [&](std::string_view, EntryId inner) {
      if (inner)
        result.merge(closures(inner));
    });
  return result;
}

std::string InstanceRequestTable::describe(EntryId index) const {
  if (!index)
    return {};
  const auto &entry = at(index);
  if (entry.starts_with(nameEntry))
    return entry;
  std::string text = "(";
  parts(entry, [&](std::string_view part, EntryId inner) {
    text += part;
    if (inner)
      text += describe(inner);
  });
  return text + ")";
}

DeclarationNames::DeclarationNames(const SemanticModel &model,
                                   const Program &program,
                                   const TargetInfo &target)
    : semantics(model) {
  visit(program.declarations(), target);
}

const Stmt *DeclarationNames::find(const Name &name) const {
  const auto found = declarations.find(name);
  return found == declarations.end() ? nullptr : found->second;
}

const Stmt *DeclarationNames::at(const Place &place) const {
  const auto found = bodies.find(place);
  return found == bodies.end() ? nullptr : found->second;
}

const DeclarationNames::Parameter *
DeclarationNames::parameter(GenericParameterId id) const {
  const auto found = parameters.find(id);
  return found == parameters.end() ? nullptr : &found->second;
}

GenericParameterId
DeclarationNames::parameter(const Parameter &parameter) const {
  const auto at = [&](const auto *info) -> GenericParameterId {
    return info && parameter.second < info->genericParameters.size()
               ? info->genericParameters[parameter.second].id
               : GenericParameterId{0};
  };
  const Stmt *owner = find(parameter.first);
  if (const auto *type = stmtAs<ClassDecl>(owner))
    return at(semantics.findClassType(*type));
  if (const auto *function = stmtAs<FunctionDecl>(owner))
    return at(semantics.findFunction(*function));
  return 0;
}

void DeclarationNames::name(const Stmt &declaration, const Token &token,
                            std::string qualified) {
  Name result(token.source.text(), std::move(qualified), 0);
  while (!declarations.try_emplace(result, &declaration).second)
    ++std::get<2>(result);
  names.emplace(&declaration, std::move(result));
}

void DeclarationNames::place(const Stmt &body, const Token &token) {
  const auto [found, first] =
      bodies.try_emplace(Place(token.source.text(), token.position), &body);
  if (!first)
    found->second = nullptr;
}

void DeclarationNames::visit(const StmtList &statements,
                             const TargetInfo &target) {
  const auto declare = [&](const Stmt &owner, const auto &info) {
    for (std::size_t at = 0; at < info.genericParameters.size(); ++at)
      parameters.try_emplace(info.genericParameters[at].id, names.at(&owner),
                             at);
  };
  for (const StmtPtr &statement : statements) {
    if (const auto *choice = stmtAs<ConditionalStmt>(statement.get())) {
      if (const StmtList *branch = choice->activeBranch(target))
        visit(*branch, target);
    } else if (const auto *space = stmtAs<NamespaceDecl>(statement.get())) {
      visit(space->declarations(), target);
    } else if (const auto *external = stmtAs<ExternCDecl>(statement.get())) {
      visit(external->declarations(), target);
    } else if (const auto *owner = stmtAs<ClassDecl>(statement.get())) {
      if (const auto *info = semantics.findClassType(*owner)) {
        name(*owner, owner->name(), info->qualifiedName);
        declare(*owner, *info);
      }
      visit(owner->members(), target);
    } else if (const auto *type = stmtAs<EnumDecl>(statement.get())) {
      if (const auto *info = semantics.findEnumType(*type))
        name(*type, type->name(), info->qualifiedName);
    } else if (const auto *function = stmtAs<FunctionDecl>(statement.get())) {
      if (const auto *info = semantics.findFunction(*function)) {
        name(*function, function->name(), info->qualifiedName);
        declare(*function, *info);
      }
      place(*function, function->name());
    } else if (const auto *constructor =
                   stmtAs<ConstructorDecl>(statement.get())) {
      place(*constructor, constructor->name());
    } else if (const auto *destructor =
                   stmtAs<DestructorDecl>(statement.get())) {
      place(*destructor, destructor->name());
    }
  }
}

std::optional<EntryId> InstanceRequestWriter::type(const SemanticType &type) {
  if (type.kind == SemanticType::Lambda) {
    auto identity = closures(type);
    if (identity.empty())
      return std::nullopt;
    const auto index = table.add(closureEntry + identity);
    known.try_emplace(std::move(identity), type);
    return index;
  }
  EntryWriter out(typeEntry);
  bool named = true;
  const auto parameter = [&](GenericParameterId id) {
    const auto *found = id ? names.parameter(id) : nullptr;
    named &= !id || found;
    out.number(found != nullptr);
    if (found) {
      out.entry(table.add(nameText(found->first)));
      out.number(found->second);
    }
  };
  out.number(type.kind);
  out.number(type.nativeCScalar);
  out.number(type.arrayLength);
  out.number(type.referenceAccess);
  out.number(type.pointerAccess);
  out.number(type.signatureReceiver);
  out.number(type.concretePack);
  parameter(type.genericParameterId);
  parameter(type.arrayLengthParameterId);
  std::optional<DeclarationNames::Name> name;
  const SemanticModel &model = names.model();
  if (type.kind == SemanticType::Class) {
    if (const auto *info = model.findClassType(type.classId))
      name = names.of(*info);
  } else if (type.kind == SemanticType::Enum) {
    if (const auto *info = model.findEnumType(type.enumId))
      name = names.of(*info);
  } else if (type.kind == SemanticType::FunctionItem) {
    if (const auto *info = model.findFunction(type.functionId))
      name = names.of(*info);
  } else {
    name.emplace();
  }
  if (!name || !named)
    return std::nullopt;
  if (*name != DeclarationNames::Name())
    out.entry(table.add(nameText(*name)));
  out.number(type.arguments.size());
  for (const SemanticType &argument : type.arguments) {
    const auto written = this->type(argument);
    if (!written)
      return std::nullopt;
    out.entry(*written);
  }
  out.number(type.valueArguments.size());
  for (const CompileTimeValue &value : type.valueArguments) {
    out.number(value.kind);
    out.number(value.value);
    parameter(value.parameterId);
  }
  if (!named)
    return std::nullopt;
  const auto size = table.size();
  const auto index = table.add(std::move(out.text));
  // This refuses whatever else a type may hold.
  if (index > size && readType(table, index, names, known) != type)
    refused.insert(index);
  return refused.contains(index) ? std::nullopt : std::optional(index);
}

EntryId InstanceRequestWriter::write(const Instance &instance) {
  if (!plain(instance.values))
    return 0;
  EntryWriter out(instanceEntry);
  bool named = true;
  const auto add = [&](const SemanticType &part) {
    const auto written = named ? type(part) : std::nullopt;
    named = written.has_value();
    out.entry(written.value_or(1));
  };
  const auto list = [&](const std::vector<SemanticType> &types) {
    out.number(types.size());
    for (const SemanticType &one : types)
      add(one);
  };
  add(instance.owner);
  list(instance.types);
  out.number(instance.values.size());
  for (const CompileTimeValue &value : instance.values)
    out.number(value.value);
  add(instance.returnType);
  list(instance.parameterTypes);
  out.number(instance.borrowOrigin);
  out.number(instance.borrowParameter);
  out.number(instance.borrowAccess);
  out.number(instance.borrowParameters.size());
  for (const auto parameter : instance.borrowParameters)
    out.number(parameter);
  return named ? table.add(std::move(out.text)) : 0;
}

std::optional<Instance> readInstanceRequest(const InstanceRequestTable &table,
                                            EntryId index,
                                            const DeclarationNames &names,
                                            const ClosureTypes &closures) {
  EntryReader in(table.at(index), instanceEntry);
  Instance result;
  bool found = true;
  const auto type = [&] {
    auto read = readType(table, in.entry(), names, closures);
    found &= read.has_value();
    return read.value_or(SemanticType(SemanticType::Unknown));
  };
  const auto list = [&](std::vector<SemanticType> &types) {
    for (auto count = in.number(); count != 0; --count)
      types.push_back(type());
  };
  result.owner = type();
  list(result.types);
  for (auto count = in.number(); count != 0; --count)
    result.values.push_back(CompileTimeValue::uint64(in.number()));
  result.returnType = type();
  list(result.parameterTypes);
  result.borrowOrigin = in.number<BorrowOriginKind>();
  result.borrowParameter = in.number<std::size_t>();
  result.borrowAccess = in.number<AccessMode>();
  for (auto count = in.number(); count != 0; --count)
    result.borrowParameters.push_back(in.number<std::size_t>());
  return found ? std::optional(std::move(result)) : std::nullopt;
}

std::optional<std::vector<std::string>>
writeCallables(const FunctionInfo &function, const DeclarationNames &names) {
  InstanceRequestTable table;
  InstanceRequestWriter types(
      table, names, [](const SemanticType &) { return std::string(); });
  const SemanticModel &model = names.model();
  bool named = true;
  const auto type = [&](EntryWriter &out, const SemanticType &part) {
    const auto written = types.type(part);
    named &= written.has_value();
    out.entry(written.value_or(1));
  };
  const auto list = [&](EntryWriter &out,
                        const std::vector<SemanticType> &parts) {
    out.number(parts.size());
    for (const auto &part : parts)
      type(out, part);
  };
  std::vector<EntryWriter> rows;
  for (const auto &contract : function.callableParameters) {
    auto &out = rows.emplace_back(callableEntry);
    out.number(contract.parameterIndex);
    type(out, contract.callableType);
    out.number(contract.access);
    out.number(contract.boundary);
    out.number(contract.ownedTransport.has_value());
    if (const auto &transport = contract.ownedTransport) {
      out.number(transport->kind);
      type(out, transport->destinationType);
      const auto *field = model.database().findSymbol(transport->field);
      named &= !transport->field || field;
      out.entry(table.add(nameText({"", field ? field->name : "", 0})));
    }
    out.number(contract.signatures.size());
    for (const auto &signature : contract.signatures) {
      type(out, signature.returnType);
      list(out, signature.parameterTypes);
      if (!signature.source || signature.source->arguments().size() !=
                                   signature.parameterTypes.size())
        return std::nullopt;
      for (const ExprPtr &argument : signature.source->arguments()) {
        const auto *info = argument ? model.findExpression(*argument) : nullptr;
        out.number(info != nullptr);
        if (info) {
          out.number(info->category);
          out.number(info->access);
        }
      }
      out.number(signature.capability);
      out.number(signature.inferResultFromInstantiation);
    }
    out.number(contract.forwardings.size());
    for (const auto &forwarding : contract.forwardings) {
      const auto *target = model.findFunction(forwarding.function);
      const auto name = target ? names.of(*target) : std::nullopt;
      const auto *call =
          forwarding.source ? model.findCall(*forwarding.source) : nullptr;
      if (!name || !call || call->function != forwarding.function)
        return std::nullopt;
      out.entry(table.add(nameText(*name)));
      out.number(forwarding.parameterIndex);
      // As the arguments of a type, which has them of both kinds.
      SemanticType instance(SemanticType::Unknown, call->typeArguments);
      instance.valueArguments = call->valueArguments;
      type(out, instance);
      type(out, call->dispatchOwner);
    }
  }
  if (!named)
    return std::nullopt;
  std::vector<std::string> result;
  for (InstanceRequestTable::Index at = 1; at <= table.size(); ++at)
    result.push_back(table.at(at));
  for (auto &row : rows)
    result.push_back(std::move(row.text));
  // This refuses whatever else a contract may hold.
  const auto read = readCallables(result, function, names);
  const auto same = [](const auto &then, const auto &now) {
    return then.parameterIndex == now.parameterIndex &&
           then.genericParameter == now.genericParameter &&
           then.ownedTransport == now.ownedTransport;
  };
  return read && std::ranges::equal(*read, function.callableParameters, same)
             ? std::optional(std::move(result))
             : std::nullopt;
}

std::optional<std::vector<CallableParameterContract>>
readCallables(const std::vector<std::string> &entries,
              const FunctionInfo &function, const DeclarationNames &names) {
  InstanceRequestTable table;
  std::vector<CallableParameterContract> result;
  const SemanticModel &model = names.model();
  bool found = true;
  for (const auto &entry : entries) {
    if (!entry.starts_with(callableEntry)) {
      table.add(entry);
      continue;
    }
    EntryReader in(entry, callableEntry);
    const auto type = [&] {
      auto read = readType(table, in.entry(), names, {});
      found &= read.has_value();
      return read.value_or(SemanticType(SemanticType::Unknown));
    };
    auto &contract = result.emplace_back();
    contract.parameterIndex = in.number<std::size_t>();
    contract.callableType = type();
    contract.genericParameter = contract.callableType.genericParameterId;
    contract.access = in.number<AccessMode>();
    contract.boundary = in.number<CallableBoundary>();
    if (in.number() != 0) {
      auto &transport = contract.ownedTransport.emplace();
      transport.kind = in.number<CallableOwnedTransportKind>();
      transport.destinationType = type();
      if (const auto field = std::get<1>(readName(table.at(in.entry())));
          !field.empty()) {
        const auto *owner = model.findClassType(function.returnType.classId);
        const auto place =
            owner ? std::ranges::find(owner->fields, field,
                                      [](const auto &row) -> std::string_view {
                                        return row.declaration->name().lexeme;
                                      })
                  : std::vector<ClassFieldTypeInfo>::const_iterator();
        if (!owner || place == owner->fields.end())
          return std::nullopt;
        const auto *binding = model.findBinding(*place->declaration);
        if (!binding)
          return std::nullopt;
        transport.field = binding->symbol;
      }
    }
    for (auto count = in.number(); count != 0; --count) {
      auto &signature = contract.signatures.emplace_back();
      signature.returnType = type();
      for (auto types = in.number(); types != 0; --types)
        signature.parameterTypes.push_back(type());
      for (std::size_t at = 0; at < signature.parameterTypes.size(); ++at) {
        auto &place = signature.places.emplace_back();
        if (in.number() != 0) {
          const auto category = in.number<ValueCategory>();
          place.emplace(category, in.number<AccessMode>());
        }
      }
      signature.capability = in.number<CallableInvocationCapability>();
      signature.inferResultFromInstantiation = in.number() != 0;
    }
    for (auto count = in.number(); count != 0; --count) {
      auto &forwarding = contract.forwardings.emplace_back();
      const auto *target =
          stmtAs<FunctionDecl>(names.find(readName(table.at(in.entry()))));
      const auto *info = target ? model.findFunction(*target) : nullptr;
      if (!info)
        return std::nullopt;
      forwarding.function = info->id;
      forwarding.parameterIndex = in.number<std::size_t>();
      auto instance = type();
      forwarding.recorded = std::make_shared<const CallableForwardingInstance>(
          CallableForwardingInstance{
              .dispatchOwner = type(),
              .typeArguments = {instance.arguments.begin(),
                                instance.arguments.end()},
              .valueArguments = std::move(instance.valueArguments)});
    }
  }
  return found ? std::optional(std::move(result)) : std::nullopt;
}

} // namespace lang
