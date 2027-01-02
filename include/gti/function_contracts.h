#pragma once

#include "gti/semantic_model.h"

#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace lang {

struct FrontendResult;

struct FunctionContractQuery {
  // Authored direct import spellings, or the name of the entry interface.
  std::vector<std::string> modules;
  std::string attributeModule;
  std::string attributeName;
};

struct ContractNominalType {
  std::string package;
  std::string module;
  std::string name;
  friend auto operator<=>(const ContractNominalType &,
                          const ContractNominalType &) = default;
};

struct ContractType {
  SemanticType::Kind kind = SemanticType::Unknown;
  NativeCScalarKind nativeScalar = NativeCScalarKind::None;
  AccessMode referenceAccess = AccessMode::ReadOnly;
  AccessMode pointerAccess = AccessMode::Mutable;
  ReceiverMutability receiver = ReceiverMutability::ReadOnly;
  std::uint64_t arrayLength = 0;
  std::optional<ContractNominalType> nominal;
  std::vector<ContractType> arguments;
  std::vector<std::uint64_t> values;
  friend bool operator==(const ContractType &, const ContractType &) = default;
};

// Stable public type provenance and a fingerprint of the complete checked
// declaration shape. The fingerprint conveys no access to private fields.
struct ContractTypeRequirement {
  ContractNominalType type;
  std::string shape;
  friend bool operator==(const ContractTypeRequirement &,
                         const ContractTypeRequirement &) = default;
};

struct ContractConstant {
  using Scalar = std::variant<NullConstant, ConstantInteger, BinaryFloat,
                              CharacterLiteral, std::string, bool>;
  enum class Kind { Scalar, Enum, Array, Object, PayloadEnum };
  Kind kind = Kind::Scalar;
  Scalar scalar;
  std::optional<ContractType> type;
  std::uint64_t variant = 0;
  std::vector<std::string> names;
  std::vector<ContractConstant> elements;
  friend bool operator==(const ContractConstant &,
                         const ContractConstant &) = default;
};

struct FunctionContractAttribute {
  ContractNominalType type;
  ContractConstant value;
  SourceSpan source;
};

struct FunctionContractParameter {
  std::string name;
  ContractType type;
  bool hasDefault = false;
  std::string typeSpelling;
};

struct FunctionContractBorrow {
  BorrowOriginKind origin = BorrowOriginKind::None;
  AccessMode access = AccessMode::ReadOnly;
  bool explicitOrigin = false;
  std::vector<std::size_t> parameters;
  std::vector<std::size_t> storedOnlyParameters;
  std::vector<std::size_t> unborrowedParameters;
  std::vector<DeclaredStore> stores;
  // Canonical declaration-owned region scheme, if the signature uses it.
  // It uses formal positions rather than per-analysis region IDs.
  std::string regions;
};

struct FunctionContract {
  ContractNominalType owner;
  std::string signature;
  std::string identity;
  std::vector<FunctionContractParameter> parameters;
  ContractType result;
  bool async = false;
  bool requiresUnsafe = false;
  bool constexprFunction = false;
  bool neverReturns = false;
  bool tracksCaller = false;
  bool discardableResult = false;
  FunctionContractBorrow borrow;
  std::vector<FunctionContractAttribute> attributes;
  std::vector<std::string> availability;
  SourceSpan source;
  // Parser-owned declaration prefix with authored attributes removed. The
  // portable snapshot key and public representation use checked facts.
  std::string signatureSource;
  std::string resultSpelling;
  std::vector<SourceSpan> originalDeclarations;
  bool hasSourceImplementation = false;
};

struct FunctionContractSnapshot {
  static constexpr unsigned currentVersion = 1;
  unsigned version = currentVersion;
  std::string environment;
  std::string toolchain;
  ContractNominalType marker;
  std::vector<ContractNominalType> modules;
  std::string key;
  std::vector<FunctionContract> functions;
  std::vector<ContractTypeRequirement> types;
};

struct FunctionContractResult {
  std::optional<FunctionContractSnapshot> snapshot;
  std::vector<Diagnostic> diagnostics;
  [[nodiscard]] bool succeeded() const { return snapshot.has_value(); }
};

// Extracts owned declaration metadata from a successful checked interface.
// An empty or unbounded selection is an error. This never loads source or
// exposes ordinary lookup symbols to another plan.
[[nodiscard]] FunctionContractResult
discoverFunctionContracts(const FrontendResult &frontend,
                          const FunctionContractQuery &query);

// Checks a producer snapshot against visible checked public types in a
// consumer. No frontend state, module exports or callable values are changed.
[[nodiscard]] std::vector<Diagnostic>
validateFunctionContracts(const FrontendResult &consumer,
                          const FunctionContractSnapshot &snapshot);

[[nodiscard]] std::string
functionContractsJson(const FunctionContractSnapshot &snapshot);

[[nodiscard]] std::string
functionContractJson(const FunctionContract &contract);

[[nodiscard]] bool
currentFunctionContractSnapshot(const FunctionContractSnapshot &snapshot);

[[nodiscard]] std::vector<Diagnostic> validateGeneratedFunctionContract(
    const FrontendResult &frontend, const SemanticModel &semantics,
    const FunctionDecl &generated, const FunctionContract &producer,
    std::span<const ContractTypeRequirement> producerTypes);

} // namespace lang
