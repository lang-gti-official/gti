#include "gti/region_scheme_printer.h"

#include "gti/semantic_model.h"

#include <algorithm>
#include <map>

namespace lang {

namespace {

class Printer {
public:
  Printer(const RegionScheme &scheme, const SemanticModel &model)
      : scheme(scheme), model(model), types(model) {
    // Written names are unique within a declaration except for a lifetime that
    // several signatures bind; those get a number too.
    std::map<std::string, std::size_t> uses;
    for (const SchemeRegionInfo &region : scheme.regions)
      if (!region.name.empty())
        ++uses[region.name];
    for (std::size_t index = 0; index < scheme.regions.size(); ++index) {
      const SchemeRegionInfo &region = scheme.regions[index];
      names.push_back(region.name.empty() ? "'" + std::to_string(index)
                      : uses[region.name] == 1
                          ? "'" + region.name
                          : "'" + region.name + "." + std::to_string(index));
    }
  }

  std::string print() {
    out = heading() + "\n";
    if (scheme.incomplete) {
      line("incomplete", *scheme.incomplete);
      return out;
    }
    std::string regions;
    const bool nominal = scheme.owner.kind == SchemeOwner::Kind::Class ||
                         scheme.owner.kind == SchemeOwner::Kind::Enum;
    for (std::size_t index = 1; index < scheme.regions.size(); ++index) {
      const SchemeRegionInfo &region = scheme.regions[index];
      separate(regions);
      regions += names[index];
      switch (region.kind) {
      case SchemeRegionKind::Static:
      case SchemeRegionKind::Declared:
        break;
      case SchemeRegionKind::Elided:
        regions += " elided";
        break;
      case SchemeRegionKind::Bound:
        regions += " bound";
        break;
      }
      if (nominal && region.kind != SchemeRegionKind::Bound)
        regions += " " + variance(region.variance);
    }
    line("regions", regions);
    std::string parameters;
    for (const SchemeTypeParameter &parameter : scheme.typeParameters) {
      separate(parameters);
      parameters += this->parameter(parameter.id);
      if (nominal)
        parameters += " " + variance(parameter.variance) +
                      (parameter.held ? "" : " not held");
    }
    line("types", parameters);
    if (scheme.receiver)
      line(nominal ? "self" : "receiver", type(*scheme.receiver));
    if (scheme.result) {
      std::string signature = "(";
      for (const RegionType &parameter : scheme.parameters) {
        if (signature.size() > 1)
          signature += ", ";
        signature += type(parameter);
      }
      line("call", signature + ") -> " + type(*scheme.result));
    } else if (scheme.owner.kind == SchemeOwner::Kind::Constructor) {
      std::string signature = "(";
      for (const RegionType &parameter : scheme.parameters) {
        if (signature.size() > 1)
          signature += ", ";
        signature += type(parameter);
      }
      line("call", signature + ")");
    }
    for (const SchemeMember &member : scheme.members)
      line(memberName(member), type(member.type));
    if (scheme.variable)
      line("type", type(*scheme.variable));
    if (scheme.storesNothing)
      line("stores", "nothing");
    line("outlives", relations(scheme.declared));
    if (scheme.destructor.written)
      line("destructor",
           scheme.destructor.unobserved ? "unobserved" : "written");
    return out;
  }

private:
  static void separate(std::string &list) {
    if (!list.empty())
      list += ", ";
  }

  void line(const std::string &label, const std::string &text) {
    if (!text.empty())
      out += "  " + label + ": " + text + "\n";
  }

  static std::string variance(RegionVariance variance) {
    switch (variance) {
    case RegionVariance::Unused:
      return "unused";
    case RegionVariance::Covariant:
      return "covariant";
    case RegionVariance::Contravariant:
      return "contravariant";
    case RegionVariance::Invariant:
      return "invariant";
    }
    return "";
  }

  std::string className(ClassId id) const {
    const ClassTypeInfo *info = model.findClassType(id);
    return info == nullptr ? "?" : info->qualifiedName;
  }

  std::string heading() const {
    switch (scheme.owner.kind) {
    case SchemeOwner::Kind::Function: {
      const FunctionInfo *info = model.findFunction(scheme.owner.id);
      return "function " + (info == nullptr ? "?" : info->qualifiedName);
    }
    case SchemeOwner::Kind::Constructor:
      return "constructor " + (scheme.receiver
                                   ? className(scheme.receiver->erased.classId)
                                   : "?");
    case SchemeOwner::Kind::Destructor:
      return "destructor " + className(scheme.owner.id);
    case SchemeOwner::Kind::Class:
      return "class " + className(scheme.owner.id);
    case SchemeOwner::Kind::Enum: {
      const EnumTypeInfo *info = model.findEnumType(scheme.owner.id);
      return "enum " + (info == nullptr ? "?" : info->qualifiedName);
    }
    case SchemeOwner::Kind::Lambda: {
      const LambdaInfo *info = model.findLambda(scheme.owner.id);
      return "lambda" +
             (info == nullptr || info->declaration == nullptr
                  ? std::string()
                  : " at line " +
                        std::to_string(info->declaration->bracket().line));
    }
    case SchemeOwner::Kind::Variable: {
      const SymbolRecord *info = model.database().findSymbol(scheme.owner.id);
      return "variable " + (info == nullptr ? "?" : info->qualifiedName);
    }
    }
    return "?";
  }

  std::string memberName(const SchemeMember &member) const {
    switch (member.kind) {
    case SchemeMember::Kind::Field: {
      const SymbolRecord *symbol =
          model.database().findSymbol(member.selection);
      return (scheme.owner.kind == SchemeOwner::Kind::Lambda ? "capture "
                                                             : "field ") +
             (symbol == nullptr ? "?" : symbol->name);
    }
    case SchemeMember::Kind::Base:
      return "base " + std::to_string(member.selection);
    case SchemeMember::Kind::Payload: {
      const EnumTypeInfo *info = model.findEnumType(scheme.owner.id);
      std::string variant = std::to_string(member.selection);
      if (info != nullptr)
        for (const EnumeratorInfo &entry : info->enumerators)
          if (entry.variantIndex == member.selection)
            variant = entry.declaration->name.lexeme;
      return "payload " + variant + "." + std::to_string(member.element);
    }
    }
    return "?";
  }

  std::string parameter(GenericParameterId id) const {
    return types.print(SemanticType::typeParameter(id));
  }

  std::string regionList(const std::vector<SchemeRegion> &regions) const {
    std::string list;
    for (const SchemeRegion region : regions) {
      separate(list);
      list += region < names.size() ? names[region] : "'?";
    }
    return list;
  }

  std::string applied(const RegionType &type, std::string name,
                      const std::vector<CompileTimeValue> &values) const {
    std::string list;
    for (const RegionType &argument : type.arguments) {
      separate(list);
      list += this->type(argument);
    }
    for (const CompileTimeValue &value : values) {
      separate(list);
      list += value.kind == CompileTimeValue::UInt64
                  ? std::to_string(value.value)
                  : parameter(value.parameterId);
    }
    if (!type.regions.empty()) {
      separate(list);
      list += regionList(type.regions);
    }
    return list.empty() ? name : name + "<" + list + ">";
  }

  std::string relations(const std::vector<SchemeOutlives> &bounds) const {
    std::string list;
    for (const SchemeOutlives &bound : bounds) {
      separate(list);
      list += (std::holds_alternative<SchemeRegion>(bound.longer)
                   ? names[std::get<SchemeRegion>(bound.longer)]
                   : parameter(std::get<GenericParameterId>(bound.longer))) +
              ": " + names[bound.shorter];
    }
    return list;
  }

  std::string call(const RegionType &type, std::size_t parameters) const {
    std::string list;
    for (std::size_t index = 1; index <= parameters; ++index) {
      separate(list);
      list += this->type(type.arguments[index]);
    }
    std::string binder = regionList(type.binder.printable().regions);
    if (const auto &bounds = type.binder.printable().bounds; !bounds.empty())
      binder += " where " + relations(bounds);
    return (binder.empty() ? "" : "for<" + binder + "> ") +
           this->type(type.arguments.front()) + "(" + list + ")";
  }

  std::string type(const RegionType &type) const {
    const std::string text = plain(type);
    return type.packExpansion ? text + "..." : text;
  }

  std::string plain(const RegionType &type) const {
    const SemanticType &erased = type.erased;
    switch (erased.kind) {
    case SemanticType::Reference:
      return (erased.referenceAccess == AccessMode::Mutable ? "mut " : "") +
             this->type(type.arguments.front()) + "&<" +
             regionList(type.regions) + ">";
    case SemanticType::StringView:
      return "string_view<" + regionList(type.regions) + ">";
    case SemanticType::CString:
      return "c_string<" + regionList(type.regions) + ">";
    case SemanticType::RawPointer:
      return this->type(type.arguments.front()) +
             (erased.pointerAccess == AccessMode::Mutable ? "*" : " const*");
    case SemanticType::Array:
      return this->type(type.arguments.front()) + "[" +
             (erased.arrayLengthParameterId != 0
                  ? parameter(erased.arrayLengthParameterId)
                  : std::to_string(erased.arrayLength)) +
             "]";
    case SemanticType::UniqueOwner:
      return applied(type, "unique", {});
    case SemanticType::SharedPointer:
      return applied(type, "shared", {});
    case SemanticType::Class:
      return applied(type, className(erased.classId), erased.valueArguments);
    case SemanticType::Enum: {
      const EnumTypeInfo *info = model.findEnumType(erased.enumId);
      return applied(type, info == nullptr ? "?" : info->qualifiedName,
                     erased.valueArguments);
    }
    case SemanticType::FunctionSignature:
    case SemanticType::NativeFunction:
    case SemanticType::FunctionItem:
      return call(type, type.arguments.empty() ? 0 : type.arguments.size() - 1);
    case SemanticType::Lambda: {
      std::string captures;
      for (std::size_t index = erased.lambdaParameterCount + 1;
           index < type.arguments.size(); ++index) {
        separate(captures);
        captures += this->type(type.arguments[index]);
      }
      if (!type.regions.empty())
        captures += "; " + regionList(type.regions);
      return "[" + captures + "] " + call(type, erased.lambdaParameterCount);
    }
    case SemanticType::TypePack:
      if (!erased.concretePack)
        return parameter(erased.genericParameterId);
      return applied(type, "pack", {});
    case SemanticType::TypeParameter:
      if (!erased.isAssociatedTypeProjection())
        return types.print(erased);
      return applied(type, "associated", {});
    case SemanticType::Unknown:
    case SemanticType::Void:
    case SemanticType::Int8:
    case SemanticType::Int16:
    case SemanticType::Int32:
    case SemanticType::Int64:
    case SemanticType::UInt8:
    case SemanticType::UInt16:
    case SemanticType::UInt32:
    case SemanticType::UInt64:
    case SemanticType::Float:
    case SemanticType::Double:
    case SemanticType::Bool:
    case SemanticType::Char:
    case SemanticType::NullPtr:
    case SemanticType::TypeName:
    case SemanticType::Function:
      return types.print(erased);
    }
    return "?";
  }

  const RegionScheme &scheme;
  const SemanticModel &model;
  SemanticTypePrinter types;
  std::vector<std::string> names;
  std::string out;
};

} // namespace

std::string printRegionScheme(const RegionScheme &scheme,
                              const SemanticModel &model) {
  return Printer(scheme, model).print();
}

} // namespace lang
