#include "gti/semantic_core.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <variant>

namespace lang {
namespace {

void appendAddressDependencies(const ConstantValue &value,
                               std::vector<std::size_t> &dependencies) {
  const auto *aggregate = std::get_if<ConstantAggregateValue>(&value);
  if (!aggregate || !aggregate->value)
    return;
  const auto &node = *aggregate->value;
  if (node.staticAddress)
    dependencies.push_back(node.staticAddress->symbol);
  for (const auto &element : node.elements)
    appendAddressDependencies(element, dependencies);
  for (const auto &field : node.fields)
    appendAddressDependencies(field.value, dependencies);
}

} // namespace

bool isReadOnlyConstantAddressType(const SemanticType &type) {
  return type.arguments.size() == 1 &&
         ((type.kind == SemanticType::Reference &&
           type.referenceAccess == AccessMode::ReadOnly) ||
          (type.kind == SemanticType::RawPointer &&
           type.pointerAccess == AccessMode::ReadOnly));
}

std::vector<std::size_t>
constantAddressDependencies(const ConstantValue &value) {
  std::vector<std::size_t> result;
  appendAddressDependencies(value, result);
  return result;
}

bool isStaticAddressConstant(const ConstantAggregate &value,
                             const SemanticType &type) {
  return value.kind == ConstantAggregateKind::StaticAddress &&
         isReadOnlyConstantAddressType(type) && value.exactType &&
         *value.exactType == type && value.staticAddress &&
         value.staticAddress->symbol != 0 && value.identity == 0 &&
         value.variant == 0 && value.elements.empty() && value.fields.empty() &&
         !value.packedBytes &&
         (!value.staticAddress->arrayOffset ||
          type.kind == SemanticType::RawPointer);
}

ConstantEvaluation convertConstantToType(const ConstantValue &value,
                                         const SemanticType &target) {
  if (const auto *enumerator = std::get_if<ConstantEnum>(&value)) {
    return target.kind == SemanticType::Enum && target.enumId != 0 &&
                   target.enumId == enumerator->enumId
               ? ConstantEvaluation{.value = value}
               : ConstantEvaluation{
                     .failure = ConstantEvaluationFailure::UnsupportedType};
  }
  if (const auto *aggregate = std::get_if<ConstantAggregateValue>(&value)) {
    if (aggregate->value == nullptr || aggregate->value->exactType == nullptr ||
        *aggregate->value->exactType != target) {
      return {.failure = ConstantEvaluationFailure::UnsupportedType};
    }
    if (aggregate->value->staticAddress ||
        aggregate->value->kind == ConstantAggregateKind::StaticAddress) {
      return isStaticAddressConstant(*aggregate->value, target)
                 ? ConstantEvaluation{.value = value}
                 : ConstantEvaluation{
                       .failure = ConstantEvaluationFailure::UnsupportedType};
    }
    if (aggregate->value->packedBytes) {
      return aggregate->value->packedBytesMatch(target)
                 ? ConstantEvaluation{.value = value}
                 : ConstantEvaluation{
                       .failure = ConstantEvaluationFailure::UnsupportedType};
    }
    if (target.kind == SemanticType::Enum && target.enumId != 0 &&
        aggregate->value->kind == ConstantAggregateKind::PayloadEnum &&
        aggregate->value->identity == target.enumId &&
        aggregate->value->fields.empty())
      return {.value = value};
    if (target.kind == SemanticType::Array &&
        aggregate->value->kind == ConstantAggregateKind::Array &&
        aggregate->value->elements.size() == target.arrayLength) {
      return {.value = value};
    }
    if (target.kind == SemanticType::Class && target.classId != 0 &&
        aggregate->value->kind == ConstantAggregateKind::Object &&
        aggregate->value->identity == target.classId) {
      return {.value = value};
    }
    return {.failure = ConstantEvaluationFailure::UnsupportedType};
  }
  if (target == SemanticType::UInt8 || target == SemanticType::UInt32) {
    if (const auto *character = std::get_if<CharacterLiteral>(&value)) {
      return {.value = ConstantValue{
                  makeConstantInteger({.magnitude = character->value},
                                      *constantIntegerDomain(target))}};
    }
  }
  if (target == SemanticType::Char) {
    if (const auto *integer = std::get_if<ConstantInteger>(&value);
        integer != nullptr && !integer->negative &&
        integer->domain.width == 8 && !integer->domain.signedValue) {
      return {.value = ConstantValue{CharacterLiteral{
                  static_cast<std::uint8_t>(integer->magnitude)}}};
    }
  }
  if (const std::optional<CheckedIntegerDomain> domain =
          constantIntegerDomain(target)) {
    return convertConstantInteger(value, *domain);
  }
  if (const std::optional<BinaryFloatFormat> format =
          semanticFloatFormat(target)) {
    return convertConstantFloat(value, *format);
  }
  if ((target == SemanticType::Bool && std::holds_alternative<bool>(value)) ||
      (target == SemanticType::Char &&
       std::holds_alternative<CharacterLiteral>(value)) ||
      (target == SemanticType::StringView && constantText(value) != nullptr) ||
      ((target == SemanticType::NullPtr ||
        (target.kind == SemanticType::RawPointer &&
         isReadOnlyConstantAddressType(target))) &&
       std::holds_alternative<NullConstant>(value))) {
    return {.value = value};
  }
  return {.failure = ConstantEvaluationFailure::UnsupportedType};
}

std::optional<ConstantValue> dataConstantInType(const ConstantValue &value,
                                                const SemanticType &type) {
  if (std::holds_alternative<NullConstant>(value) &&
      type.acceptsNullInitialization())
    return value;
  if (constantText(value) != nullptr &&
      (type.kind == SemanticType::StringView ||
       type.kind == SemanticType::CString))
    return value;
  return convertConstantToType(value, type).value;
}

std::optional<Literal> dataConstantLiteral(const ConstantValue &value,
                                           const SemanticType &type) {
  if (const auto *integer = std::get_if<ConstantInteger>(&value)) {
    const std::optional<CheckedIntegerDomain> domain =
        constantIntegerDomain(type);
    if (domain && integer->domain == *domain && !integer->negative)
      return Literal{integer->magnitude};
    return std::nullopt;
  }
  if (const auto *floating = std::get_if<BinaryFloat>(&value)) {
    const std::optional<BinaryFloatFormat> format = semanticFloatFormat(type);
    if (format && floating->format == *format)
      return Literal{*floating};
    return std::nullopt;
  }
  if (const auto *boolean = std::get_if<bool>(&value))
    return type == SemanticType::Bool ? std::optional<Literal>{*boolean}
                                      : std::nullopt;
  if (const auto *character = std::get_if<CharacterLiteral>(&value))
    return type == SemanticType::Char ? std::optional<Literal>{*character}
                                      : std::nullopt;
  if (const auto *text = constantText(value))
    return type.kind == SemanticType::StringView ||
                   type.kind == SemanticType::CString
               ? std::optional<Literal>{std::string(*text)}
               : std::nullopt;
  if (std::holds_alternative<NullConstant>(value))
    return type.acceptsNullInitialization()
               ? std::optional<Literal>{std::nullptr_t{}}
               : std::nullopt;
  return std::nullopt;
}

ConstantEvaluation evaluateConstantTextSize(const ConstantValue &text) {
  const auto *bytes = constantText(text);
  if (bytes == nullptr) {
    return {.failure = ConstantEvaluationFailure::InvalidOperands};
  }
  return {.value = makeConstantInteger({.magnitude = bytes->size()},
                                       {.width = 64, .signedValue = false})};
}

ConstantEvaluation evaluateConstantTextEmpty(const ConstantValue &text) {
  const auto *bytes = constantText(text);
  if (bytes == nullptr) {
    return {.failure = ConstantEvaluationFailure::InvalidOperands};
  }
  return {.value = bytes->empty()};
}

ConstantEvaluation evaluateConstantTextIndex(const ConstantValue &text,
                                             const ConstantValue &index) {
  const auto *bytes = constantText(text);
  const auto offset = constantUnsignedMagnitude(index);
  if (bytes == nullptr || !offset || *offset >= bytes->size()) {
    return {.failure = ConstantEvaluationFailure::InvalidOperands};
  }
  // GTI char is an unsigned byte, independently of the host's char signedness.
  return {.value = CharacterLiteral{static_cast<std::uint8_t>(
              static_cast<unsigned char>((*bytes)[*offset]))}};
}

ConstantValue ConstantAggregate::elementAt(std::size_t index) const {
  if (!packedBytes)
    return elements[index];
  return makeConstantInteger(
      {.magnitude = static_cast<unsigned char>((*packedBytes)[index])},
      {.width = 8, .signedValue = false});
}

bool ConstantAggregate::packedBytesMatch(const SemanticType &type) const {
  return packedBytes && kind == ConstantAggregateKind::Array && identity == 0 &&
         variant == 0 && elements.empty() && fields.empty() &&
         type.kind == SemanticType::Array && type.arrayLengthParameterId == 0 &&
         type.arguments.size() == 1 &&
         type.arguments.front() == SemanticType::UInt8 &&
         type.arrayLength == packedBytes->size();
}

bool operator==(const ConstantAggregate &left, const ConstantAggregate &right) {
  const bool sameType =
      left.exactType == right.exactType ||
      (left.exactType != nullptr && right.exactType != nullptr &&
       *left.exactType == *right.exactType);
  return sameType && left.kind == right.kind &&
         left.identity == right.identity && left.elements == right.elements &&
         left.fields == right.fields && left.variant == right.variant &&
         (left.staticAddress == right.staticAddress ||
          (left.staticAddress && right.staticAddress &&
           *left.staticAddress == *right.staticAddress)) &&
         (left.packedBytes == right.packedBytes ||
          (left.packedBytes && right.packedBytes &&
           *left.packedBytes == *right.packedBytes));
}

[[nodiscard]] ConstantInteger makeConstantInteger(CheckedIntegerValue value,
                                                  CheckedIntegerDomain domain) {
  value = normalizeCheckedInteger(value);
  return {.negative = value.negative,
          .magnitude = value.magnitude,
          .domain = domain};
}

[[nodiscard]] CheckedIntegerValue
checkedIntegerValue(const ConstantInteger &value) {
  return {.negative = value.negative, .magnitude = value.magnitude};
}

[[nodiscard]] std::optional<CheckedIntegerDomain>
inferredIntegerDomain(std::uint64_t value) {
  if (value <=
      static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
    return CheckedIntegerDomain{.width = 32, .signedValue = true};
  }
  if (value <=
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    return CheckedIntegerDomain{.width = 64, .signedValue = true};
  }
  return CheckedIntegerDomain{.width = 64};
}

[[nodiscard]] ConstantEvaluationFailure
constantFailure(CheckedIntegerFailure failure) {
  switch (failure) {
  case CheckedIntegerFailure::Overflow:
    return ConstantEvaluationFailure::IntegerOverflow;
  case CheckedIntegerFailure::DivisionByZero:
    return ConstantEvaluationFailure::DivisionByZero;
  case CheckedIntegerFailure::ModuloByZero:
    return ConstantEvaluationFailure::ModuloByZero;
  case CheckedIntegerFailure::NegativeShiftCount:
    return ConstantEvaluationFailure::NegativeShiftCount;
  case CheckedIntegerFailure::ShiftCountOutOfRange:
    return ConstantEvaluationFailure::ShiftCountOutOfRange;
  }
  return ConstantEvaluationFailure::InvalidOperands;
}

[[nodiscard]] ConstantEvaluation
constantFromChecked(const std::optional<CheckedIntegerOutcome> &outcome,
                    CheckedIntegerDomain domain) {
  if (!outcome) {
    return {.failure = ConstantEvaluationFailure::InvalidOperands};
  }
  if (const auto *value = std::get_if<CheckedIntegerValue>(&*outcome)) {
    return {.value = makeConstantInteger(*value, domain)};
  }
  return {.failure =
              constantFailure(std::get<CheckedIntegerFailure>(*outcome))};
}

[[nodiscard]] ConstantEvaluation
evaluateConstantLiteral(const Literal &literal,
                        std::optional<CheckedIntegerDomain> integerDomain) {
  if (const auto *integer = std::get_if<std::uint64_t>(&literal)) {
    const std::optional<CheckedIntegerDomain> domain =
        integerDomain ? integerDomain : inferredIntegerDomain(*integer);
    if (!domain || !checkedIntegerFits({.magnitude = *integer}, *domain)) {
      return {.failure = ConstantEvaluationFailure::IntegerOverflow};
    }
    return {.value = ConstantValue{
                makeConstantInteger({.magnitude = *integer}, *domain)}};
  }
  if (const auto *floating = std::get_if<BinaryFloat>(&literal)) {
    return {.value = ConstantValue{*floating}};
  }
  if (const auto *character = std::get_if<CharacterLiteral>(&literal)) {
    return {.value = ConstantValue{*character}};
  }
  if (const auto *string = std::get_if<std::string>(&literal)) {
    return {.value = ConstantValue{*string}};
  }
  if (const auto *boolean = std::get_if<bool>(&literal)) {
    return {.value = ConstantValue{*boolean}};
  }
  if (std::holds_alternative<std::nullptr_t>(literal)) {
    return {.value = ConstantValue{NullConstant{}}};
  }
  return {.failure = ConstantEvaluationFailure::UnsupportedExpression};
}

[[nodiscard]] std::optional<CheckedIntegerOperation>
constantIntegerOperation(TokenKind operation) {
  switch (operation) {
  case TokenKind::PLUS:
    return CheckedIntegerOperation::Add;
  case TokenKind::MINUS:
    return CheckedIntegerOperation::Subtract;
  case TokenKind::STAR:
    return CheckedIntegerOperation::Multiply;
  case TokenKind::SLASH:
    return CheckedIntegerOperation::Divide;
  case TokenKind::PERCENT:
    return CheckedIntegerOperation::Remainder;
  case TokenKind::AMPERSAND:
    return CheckedIntegerOperation::BitwiseAnd;
  case TokenKind::PIPE:
    return CheckedIntegerOperation::BitwiseOr;
  case TokenKind::CARET:
    return CheckedIntegerOperation::BitwiseXor;
  case TokenKind::SHIFT_LEFT:
    return CheckedIntegerOperation::ShiftLeft;
  case TokenKind::SHIFT_RIGHT:
    return CheckedIntegerOperation::ShiftRight;
  default:
    return std::nullopt;
  }
}

[[nodiscard]] int compareConstantIntegers(const ConstantInteger &left,
                                          const ConstantInteger &right) {
  if (left.negative != right.negative) {
    return left.negative ? -1 : 1;
  }
  if (left.magnitude == right.magnitude) {
    return 0;
  }
  if (left.negative) {
    return left.magnitude > right.magnitude ? -1 : 1;
  }
  return left.magnitude < right.magnitude ? -1 : 1;
}

[[nodiscard]] std::optional<BinaryFloat>
constantBinaryFloat(const ConstantValue &value,
                    std::optional<BinaryFloatFormat> requestedFormat) {
  if (const auto *floating = std::get_if<BinaryFloat>(&value)) {
    return requestedFormat ? convertBinaryFloat(*floating, *requestedFormat)
                           : *floating;
  }
  if (const auto *integer = std::get_if<ConstantInteger>(&value)) {
    return integerToBinaryFloat(
        checkedIntegerValue(*integer), integer->domain,
        requestedFormat.value_or(BinaryFloatFormat::Binary32));
  }
  return std::nullopt;
}

[[nodiscard]] BinaryFloatFormat
constantBinaryFloatFormat(const ConstantValue &left,
                          const ConstantValue &right) {
  const auto format = [](const ConstantValue &value) {
    if (const auto *floating = std::get_if<BinaryFloat>(&value)) {
      return floating->format;
    }
    return BinaryFloatFormat::Binary32;
  };
  return format(left) == BinaryFloatFormat::Binary64 ||
                 format(right) == BinaryFloatFormat::Binary64
             ? BinaryFloatFormat::Binary64
             : BinaryFloatFormat::Binary32;
}

[[nodiscard]] ConstantEvaluation
evaluateConstantComparison(TokenKind operation, const ConstantValue &left,
                           const ConstantValue &right) {
  std::optional<int> ordering;
  if (const auto *leftInteger = std::get_if<ConstantInteger>(&left)) {
    if (const auto *rightInteger = std::get_if<ConstantInteger>(&right)) {
      ordering = compareConstantIntegers(*leftInteger, *rightInteger);
    }
  }
  if (!ordering) {
    const auto *leftEnum = std::get_if<ConstantEnum>(&left);
    const auto *rightEnum = std::get_if<ConstantEnum>(&right);
    if (leftEnum != nullptr && rightEnum != nullptr && leftEnum->enumId != 0 &&
        leftEnum->enumId == rightEnum->enumId) {
      ordering = compareConstantIntegers(leftEnum->value, rightEnum->value);
    }
  }
  if (!ordering && (std::holds_alternative<BinaryFloat>(left) ||
                    std::holds_alternative<BinaryFloat>(right))) {
    const BinaryFloatFormat format = constantBinaryFloatFormat(left, right);
    if (const std::optional<BinaryFloat> leftFloat =
            constantBinaryFloat(left, format);
        leftFloat) {
      const std::optional<BinaryFloat> rightFloat =
          constantBinaryFloat(right, format);
      if (!rightFloat) {
        return {.failure = ConstantEvaluationFailure::InvalidOperands};
      }
      const BinaryFloatOrdering floatOrdering =
          compareBinaryFloat(*leftFloat, *rightFloat);
      if (floatOrdering == BinaryFloatOrdering::Unordered) {
        switch (operation) {
        case TokenKind::EQUAL_EQUAL:
          return {.value = ConstantValue{false}};
        case TokenKind::BANG_EQUAL:
          return {.value = ConstantValue{true}};
        case TokenKind::LESS:
        case TokenKind::LESS_EQUAL:
        case TokenKind::GREATER:
        case TokenKind::GREATER_EQUAL:
          return {.value = ConstantValue{false}};
        default:
          return {.failure = ConstantEvaluationFailure::InvalidOperands};
        }
      }
      ordering = floatOrdering == BinaryFloatOrdering::Less      ? -1
                 : floatOrdering == BinaryFloatOrdering::Greater ? 1
                                                                 : 0;
    }
  } else if (const auto *leftString = constantText(left)) {
    if (const auto *rightString = constantText(right)) {
      // Equality can reject different lengths and accept identical slices
      // without visiting their common prefix. Ordering remains lexical.
      if (operation == TokenKind::EQUAL_EQUAL ||
          operation == TokenKind::BANG_EQUAL)
        return {.value =
                    (left == right) == (operation == TokenKind::EQUAL_EQUAL)};
      ordering = leftString->compare(*rightString);
    }
  } else if (const auto *leftCharacter = std::get_if<CharacterLiteral>(&left)) {
    if (const auto *rightCharacter = std::get_if<CharacterLiteral>(&right)) {
      ordering = leftCharacter->value < rightCharacter->value   ? -1
                 : leftCharacter->value > rightCharacter->value ? 1
                                                                : 0;
    }
  } else if (const auto *leftBoolean = std::get_if<bool>(&left)) {
    if (const auto *rightBoolean = std::get_if<bool>(&right)) {
      ordering = *leftBoolean == *rightBoolean ? 0 : (*leftBoolean ? 1 : -1);
    }
  } else if (std::holds_alternative<NullConstant>(left) &&
             std::holds_alternative<NullConstant>(right)) {
    ordering = 0;
  }

  if (!ordering) {
    return {.failure = ConstantEvaluationFailure::InvalidOperands};
  }
  switch (operation) {
  case TokenKind::EQUAL_EQUAL:
    return {.value = ConstantValue{*ordering == 0}};
  case TokenKind::BANG_EQUAL:
    return {.value = ConstantValue{*ordering != 0}};
  case TokenKind::LESS:
    return {.value = ConstantValue{*ordering < 0}};
  case TokenKind::LESS_EQUAL:
    return {.value = ConstantValue{*ordering <= 0}};
  case TokenKind::GREATER:
    return {.value = ConstantValue{*ordering > 0}};
  case TokenKind::GREATER_EQUAL:
    return {.value = ConstantValue{*ordering >= 0}};
  default:
    return {.failure = ConstantEvaluationFailure::InvalidOperands};
  }
}

[[nodiscard]] ConstantEvaluation
evaluateConstantUnary(TokenKind operation, const ConstantValue &operand,
                      std::optional<CheckedIntegerDomain> resultDomain) {
  if (operation == TokenKind::BANG) {
    if (const auto *boolean = std::get_if<bool>(&operand)) {
      return {.value = ConstantValue{!*boolean}};
    }
    return {.failure = ConstantEvaluationFailure::InvalidOperands};
  }
  if (operation == TokenKind::PLUS) {
    if (const auto *integer = std::get_if<ConstantInteger>(&operand)) {
      const CheckedIntegerDomain domain =
          resultDomain.value_or(integer->domain);
      const CheckedIntegerValue value = checkedIntegerValue(*integer);
      if (!checkedIntegerFits(value, domain)) {
        return {.failure = ConstantEvaluationFailure::IntegerOverflow};
      }
      return {.value = ConstantValue{makeConstantInteger(value, domain)}};
    }
    if (const auto *floating = std::get_if<BinaryFloat>(&operand)) {
      return {.value = ConstantValue{*floating}};
    }
    return {.failure = ConstantEvaluationFailure::InvalidOperands};
  }
  if (operation == TokenKind::MINUS) {
    if (const auto *integer = std::get_if<ConstantInteger>(&operand)) {
      const CheckedIntegerDomain domain =
          resultDomain.value_or(integer->domain);
      return constantFromChecked(
          evaluateCheckedIntegerUnary(CheckedIntegerOperation::Negate,
                                      checkedIntegerValue(*integer), domain),
          domain);
    }
    if (const auto *floating = std::get_if<BinaryFloat>(&operand)) {
      return {.value = ConstantValue{negateBinaryFloat(*floating)}};
    }
    return {.failure = ConstantEvaluationFailure::InvalidOperands};
  }
  if (operation == TokenKind::TILDE) {
    if (const auto *integer = std::get_if<ConstantInteger>(&operand)) {
      const CheckedIntegerDomain domain =
          resultDomain.value_or(integer->domain);
      return constantFromChecked(
          evaluateCheckedIntegerUnary(CheckedIntegerOperation::BitwiseNot,
                                      checkedIntegerValue(*integer), domain),
          domain);
    }
  }
  return {.failure = ConstantEvaluationFailure::InvalidOperands};
}

[[nodiscard]] ConstantEvaluation
evaluateConstantBinary(TokenKind operation, const ConstantValue &left,
                       const ConstantValue &right,
                       std::optional<CheckedIntegerDomain> resultDomain,
                       std::optional<BinaryFloatFormat> resultFloatFormat) {
  if (std::holds_alternative<BinaryFloat>(left) ||
      std::holds_alternative<BinaryFloat>(right)) {
    const BinaryFloatFormat format =
        resultFloatFormat.value_or(constantBinaryFloatFormat(left, right));
    const std::optional<BinaryFloat> leftFloat =
        constantBinaryFloat(left, format);
    const std::optional<BinaryFloat> rightFloat =
        constantBinaryFloat(right, format);
    if (!leftFloat || !rightFloat) {
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    }
    std::optional<BinaryFloatOperation> floatOperation;
    switch (operation) {
    case TokenKind::PLUS:
      floatOperation = BinaryFloatOperation::Add;
      break;
    case TokenKind::MINUS:
      floatOperation = BinaryFloatOperation::Subtract;
      break;
    case TokenKind::STAR:
      floatOperation = BinaryFloatOperation::Multiply;
      break;
    case TokenKind::SLASH:
      floatOperation = BinaryFloatOperation::Divide;
      break;
    default:
      break;
    }
    if (floatOperation) {
      return {.value = ConstantValue{evaluateBinaryFloat(
                  *floatOperation, *leftFloat, *rightFloat)}};
    }
  }
  if (const auto integerOperation = constantIntegerOperation(operation)) {
    const auto *leftInteger = std::get_if<ConstantInteger>(&left);
    const auto *rightInteger = std::get_if<ConstantInteger>(&right);
    if (leftInteger == nullptr || rightInteger == nullptr) {
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    }
    if (!resultDomain && leftInteger->domain == rightInteger->domain) {
      resultDomain = leftInteger->domain;
    }
    if (!resultDomain) {
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    }
    return constantFromChecked(
        evaluateCheckedIntegerBinary(
            *integerOperation, checkedIntegerValue(*leftInteger),
            checkedIntegerValue(*rightInteger), *resultDomain),
        *resultDomain);
  }
  return evaluateConstantComparison(operation, left, right);
}

[[nodiscard]] ConstantEvaluation
evaluateConstantLogical(TokenKind operation, const ConstantValue &left,
                        const ConstantValue &right) {
  const auto *leftBoolean = std::get_if<bool>(&left);
  const auto *rightBoolean = std::get_if<bool>(&right);
  if (leftBoolean == nullptr || rightBoolean == nullptr) {
    return {.failure = ConstantEvaluationFailure::InvalidOperands};
  }
  if (operation == TokenKind::AND) {
    return {.value = ConstantValue{*leftBoolean && *rightBoolean}};
  }
  if (operation == TokenKind::OR) {
    return {.value = ConstantValue{*leftBoolean || *rightBoolean}};
  }
  return {.failure = ConstantEvaluationFailure::InvalidOperands};
}

[[nodiscard]] ConstantEvaluation
convertConstantInteger(const ConstantValue &value,
                       CheckedIntegerDomain target) {
  if (const auto *integer = std::get_if<ConstantInteger>(&value)) {
    const CheckedIntegerValue converted = checkedIntegerValue(*integer);
    if (!checkedIntegerFits(converted, target)) {
      return {.failure = ConstantEvaluationFailure::ConversionOutOfRange};
    }
    return {.value = ConstantValue{makeConstantInteger(converted, target)}};
  }
  if (const auto *floating = std::get_if<BinaryFloat>(&value)) {
    const std::optional<CheckedIntegerValue> converted =
        binaryFloatToInteger(*floating, target);
    if (!converted) {
      return {.failure = ConstantEvaluationFailure::ConversionOutOfRange};
    }
    return {.value = ConstantValue{makeConstantInteger(*converted, target)}};
  }
  return {.failure = ConstantEvaluationFailure::InvalidOperands};
}

[[nodiscard]] ConstantEvaluation
convertConstantFloat(const ConstantValue &value, BinaryFloatFormat format) {
  if (const auto *floating = std::get_if<BinaryFloat>(&value)) {
    return {.value = ConstantValue{convertBinaryFloat(*floating, format)}};
  }
  if (const auto *integer = std::get_if<ConstantInteger>(&value)) {
    const std::optional<BinaryFloat> converted = integerToBinaryFloat(
        checkedIntegerValue(*integer), integer->domain, format);
    if (converted) {
      return {.value = ConstantValue{*converted}};
    }
    return {.failure = ConstantEvaluationFailure::ConversionOutOfRange};
  }
  return {.failure = ConstantEvaluationFailure::InvalidOperands};
}

[[nodiscard]] std::optional<std::uint64_t>
constantUnsignedMagnitude(const ConstantValue &value) {
  const auto *integer = std::get_if<ConstantInteger>(&value);
  if (integer == nullptr || integer->negative) {
    return std::nullopt;
  }
  return integer->magnitude;
}

} // namespace lang
