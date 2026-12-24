#include "gti/semantic_model.h"

#include <algorithm>

namespace lang {

class SemanticTypePrinterImpl {
public:
  explicit SemanticTypePrinterImpl(
      const SemanticModel &semantics,
      const SemanticTypePrinter::GenericParameterLookup &lookup,
      const SemanticTypePrinter::NominalDecorator *decorator)
      : semantics(semantics), lookup(lookup), decorator(decorator) {}

  [[nodiscard]] std::string print(const SemanticType &type) const {
    if (type.nativeCScalar != NativeCScalarKind::None) {
      return std::string(nativeCScalarKindName(type.nativeCScalar));
    }
    switch (type.kind) {
    case SemanticType::Unknown:
      return "unknown";
    case SemanticType::Void:
      return "void";
    case SemanticType::Int8:
      return "int8_t";
    case SemanticType::Int16:
      return "int16_t";
    case SemanticType::Int32:
      return "int32_t";
    case SemanticType::Int64:
      return "int64_t";
    case SemanticType::UInt8:
      return "uint8_t";
    case SemanticType::UInt16:
      return "uint16_t";
    case SemanticType::UInt32:
      return "uint32_t";
    case SemanticType::UInt64:
      return "uint64_t";
    case SemanticType::Float:
      return "float";
    case SemanticType::Double:
      return "double";
    case SemanticType::Bool:
      return "bool";
    case SemanticType::Char:
      return "char";
    case SemanticType::StringView:
      return "std::string_view";
    case SemanticType::CString:
      return "c_string";
    case SemanticType::NullPtr:
      return "nullptr_t";
    case SemanticType::RawPointer:
      if (type.arguments.size() == 1) {
        if (type.arguments.front().kind == SemanticType::RawPointer)
          return print(type.arguments.front()) +
                 (type.pointerAccess == AccessMode::ReadOnly ? " const*" : "*");
        return (type.pointerAccess == AccessMode::ReadOnly ? "const " : "") +
               print(type.arguments.front()) + "*";
      }
      return "raw pointer";
    case SemanticType::Array:
      if (type.arguments.size() == 1) {
        return print(type.arguments.front()) + "[" + arrayExtent(type) + "]";
      }
      return "array";
    case SemanticType::Class:
      return classType(type);
    case SemanticType::Enum:
      if (const EnumTypeInfo *info = semantics.findEnumType(type.enumId)) {
        return nominalType(nominalName(type, info->qualifiedName),
                           type.arguments, type.valueArguments);
      }
      return "unknown enum";
    case SemanticType::Reference:
      if (type.arguments.size() == 1) {
        return (type.referenceAccess == AccessMode::Mutable ? "mut " : "") +
               print(type.arguments.front()) + "&";
      }
      return "reference";
    case SemanticType::UniqueOwner:
      return unaryType("gti_internal::unique_owner", type);
    case SemanticType::SharedPointer:
      return unaryType("std::shared_ptr", type);
    case SemanticType::TypeParameter:
      if (type.isAssociatedTypeProjection()) {
        return projection(type);
      }
      return genericParameter(type.genericParameterId, false);
    case SemanticType::TypePack:
      return genericParameter(type.genericParameterId, true);
    case SemanticType::TypeName:
      if (const ClassTypeInfo *info = semantics.findClassType(type.classId)) {
        return nominalName(type, info->qualifiedName);
      }
      return "type";
    case SemanticType::Function:
      return "function";
    case SemanticType::FunctionSignature: {
      if (type.arguments.empty()) {
        return "function signature";
      }
      std::string result = print(type.arguments.front()) + "(";
      for (std::size_t index = 1; index < type.arguments.size(); ++index) {
        if (index > 1) {
          result += ", ";
        }
        result += print(type.arguments[index]);
      }
      return result + ")" +
             (type.signatureReceiver == ReceiverMutability::Mutable     ? " mut"
              : type.signatureReceiver == ReceiverMutability::Consuming ? " &&"
                                                                        : "");
    }
    case SemanticType::FunctionItem: {
      if (!type.hasFunctionItemShape()) {
        return "function item";
      }
      std::string result = "function item (";
      bool separator = false;
      for (const SemanticType &parameter : type.functionItemParameterTypes()) {
        if (separator) {
          result += ", ";
        }
        result += print(parameter);
        separator = true;
      }
      result += ") -> ";
      result += print(*type.functionItemReturnType());
      return result;
    }
    case SemanticType::NativeFunction: {
      if (!type.hasNativeFunctionShape()) {
        return "native function";
      }
      std::string result = "(";
      bool separator = false;
      for (const SemanticType &parameter :
           type.nativeFunctionParameterTypes()) {
        if (separator) {
          result += ", ";
        }
        result += print(parameter);
        separator = true;
      }
      result += ") -> ";
      result += print(*type.nativeFunctionReturnType());
      return result;
    }
    case SemanticType::Lambda:
      return "lambda";
    }
    return "unknown";
  }

private:
  [[nodiscard]] std::string nominalName(const SemanticType &type,
                                        const std::string &name) const {
    return decorator == nullptr ? name : (*decorator)(type, name);
  }

  [[nodiscard]] std::string classType(const SemanticType &type) const {
    const ClassTypeInfo *info = semantics.findClassType(type.classId);
    if (info == nullptr) {
      return "unknown class";
    }
    std::string result = nominalName(type, info->qualifiedName);
    const std::vector<SemanticType> &typeArguments =
        info->exactSpecializationPrimary == 0 ? type.arguments.items()
                                              : info->exactTypeArguments;
    const std::vector<CompileTimeValue> &valueArguments =
        info->exactSpecializationPrimary == 0 ? type.valueArguments
                                              : info->exactValueArguments;
    return nominalType(std::move(result), typeArguments, valueArguments);
  }

  [[nodiscard]] std::string
  nominalType(std::string result,
              const std::vector<SemanticType> &typeArguments,
              const std::vector<CompileTimeValue> &valueArguments) const {
    if (typeArguments.empty() && valueArguments.empty()) {
      return result;
    }
    result += '<';
    bool first = true;
    for (const SemanticType &argument : typeArguments) {
      if (!first) {
        result += ", ";
      }
      first = false;
      result += print(argument);
    }
    for (const CompileTimeValue &argument : valueArguments) {
      if (!first) {
        result += ", ";
      }
      first = false;
      result += value(argument);
    }
    result += '>';
    return result;
  }

  [[nodiscard]] std::string unaryType(std::string_view name,
                                      const SemanticType &type) const {
    return type.arguments.size() == 1
               ? std::string(name) + '<' + print(type.arguments.front()) + '>'
               : std::string(name);
  }

  [[nodiscard]] std::string arrayExtent(const SemanticType &type) const {
    return type.arrayLengthParameterId == 0
               ? std::to_string(type.arrayLength)
               : genericParameter(type.arrayLengthParameterId, false);
  }

  [[nodiscard]] std::string value(const CompileTimeValue &value) const {
    if (value.kind == CompileTimeValue::UInt64) {
      return std::to_string(value.value);
    }
    if (value.kind == CompileTimeValue::Parameter) {
      return genericParameter(value.parameterId, false);
    }
    if (value.expression)
      return valueExpression(*value.expression);
    return "unknown value";
  }

  [[nodiscard]] std::string
  valueExpression(const GenericValueExpression &expression) const {
    if (expression.kind == GenericValueExpression::UInt64)
      return std::to_string(expression.value);
    if (expression.kind == GenericValueExpression::Parameter)
      return genericParameter(expression.parameterId, false);
    if (!expression.left || !expression.right)
      return "unknown value";
    return '(' + valueExpression(*expression.left) + ' ' +
           expression.token.lexeme + ' ' + valueExpression(*expression.right) +
           ')';
  }

  [[nodiscard]] std::string projection(const SemanticType &type) const {
    const ProtocolConceptSpelling *spelling =
        semantics.findProtocolConcept(type.projectionConcept);
    if (spelling == nullptr ||
        type.projectionMember >= spelling->associatedTypes.size()) {
      return "associated type";
    }
    std::string result = spelling->qualifiedName + "<";
    const std::size_t count =
        std::min(spelling->parameterCount, type.arguments.size());
    for (std::size_t index = 0; index < count; ++index) {
      result += (index == 0 ? "" : ", ") + print(type.arguments[index]);
    }
    result += ">::" + spelling->associatedTypes[type.projectionMember];
    if (type.arguments.size() > count) {
      result += "<";
      for (std::size_t index = count; index < type.arguments.size(); ++index)
        result += (index == count ? "" : ", ") + print(type.arguments[index]);
      result += ">";
    }
    return result;
  }

  [[nodiscard]] std::string genericParameter(GenericParameterId id,
                                             bool pack) const {
    const GenericParameterInfo *parameter = semantics.findGenericParameter(id);
    if (parameter == nullptr && lookup) {
      parameter = lookup(id);
    }
    if (parameter == nullptr) {
      for (const auto &symbol : semantics.database().symbols())
        if (symbol.kind == SymbolKind::TypeParameter &&
            symbol.type.genericParameterId == id)
          return symbol.name + (pack ? "..." : "");
      return pack ? "type pack" : "type parameter";
    }
    return parameter->name.lexeme + (pack ? "..." : "");
  }

  const SemanticModel &semantics;
  const SemanticTypePrinter::GenericParameterLookup &lookup;
  const SemanticTypePrinter::NominalDecorator *decorator;
};

SemanticTypePrinter::SemanticTypePrinter(const SemanticModel &semantics,
                                         const NominalDecorator *decorator)
    : semantics(semantics), decorator(decorator) {}

std::string SemanticTypePrinter::print(const SemanticType &type) const {
  return print(type, {});
}

std::string
SemanticTypePrinter::print(const SemanticType &type,
                           const GenericParameterLookup &lookup) const {
  return SemanticTypePrinterImpl(semantics, lookup, decorator).print(type);
}

} // namespace lang
