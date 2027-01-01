#pragma once

#include "gti/ast.h"
#include "gti/source_graph.h"

namespace lang {

// A written function's signature without its body, for identity checks
// against the types visible in its defining unit. It is never registered as
// a callable and never participates in expression evaluation or reflection.
struct EnvironmentFunctionSignature {
  struct Parameter {
    TypeRef type;
    Mutability mutability;
  };

  std::vector<Parameter> parameters;
  std::vector<GenericParameter> generics;
  std::vector<std::string> scope;
  std::optional<TypeRef> conversionTarget;
  ReceiverMutability receiver;
  bool parameterPack = false;
  bool sourceLocal = false;
};

struct EnvironmentProjection {
  std::vector<EnvironmentDeclaration> declarations;
  std::vector<SourceSpan> inactiveSpans;
  std::vector<Diagnostic> diagnostics;
};

struct EnvironmentModuleRestriction {
  const EnvironmentAttribute *attribute = nullptr;
  bool ownedByRoot = true;
};

[[nodiscard]] EnvironmentProjection
projectEnvironment(StmtList &statements, EnvironmentModuleRestriction module,
                   const EnvironmentSelection &selection,
                   const TargetInfo &target);

[[nodiscard]] std::unordered_map<SourceUnitId, EnvironmentModuleRestriction>
environmentModuleRestrictions(const SourceGraph &graph,
                              const EnvironmentSelection &selection,
                              std::vector<Diagnostic> &diagnostics);

void checkEnvironmentRedeclarations(const SourceGraph &graph,
                                    std::vector<Diagnostic> &diagnostics);

[[nodiscard]] std::string
environmentRoleList(std::span<const std::string> names);

} // namespace lang
