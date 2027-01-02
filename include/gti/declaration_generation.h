#pragma once

#include "gti/function_contracts.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lang {

struct FrontendOptions;
struct FrontendResult;

struct DeclarationGenerationMarker {
  ContractNominalType type;
  std::vector<std::string> producerRoles;
  std::vector<std::string> providerRoles;
};

struct DeclarationGenerationContracts {
  std::string role;
  FunctionContractSnapshot snapshot;
};

// The driver resolves this plan before the destination frontend is run. The
// loader exposes only the registered build dependency and its own imports.
struct DeclarationGenerationRegistration {
  std::string name;
  std::string role;
  std::string module;
  std::string generator;
  std::filesystem::path entry;
  std::vector<std::string> modules;
  std::vector<DeclarationGenerationMarker> markers;
  std::vector<DeclarationGenerationContracts> contracts;
  std::function<FrontendResult(const std::filesystem::path &, std::string_view,
                               const FrontendOptions &)>
      loadGenerator;
};

struct GeneratedDeclaration {
  std::string name;
  std::string generator;
  std::string role;
  std::string text;
  SourceSpan generated;
  SourceSpan producer;
  SourceSpan generatorDeclaration;
  std::optional<FunctionContract> contract;
  SourceSpan declaration;
  std::string snapshotKey;
};

} // namespace lang
