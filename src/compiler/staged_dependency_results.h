#pragma once
#include "gti/macro_inputs.h"
#include "gti/procedural_syntax.h"
#include "gti/semantic_model.h"

namespace lang {

// The imported computation produces syntax, never a caller-owned expression
// or a semantic fact. Restoring it requires parsing the tokens and rebinding
// the producer's hygiene domains in the current caller.
struct StagedExpansion {
  SyntaxCapture syntax;
  std::uint32_t caller = 0, definition = 0;
  std::vector<std::uint32_t> fresh;
  SyntaxBudget storage;
  std::size_t steps = 0;
  bool nativeObjectLayout = false;
  TokenSourceName source;
  std::size_t start = 0;
  int line = 0;
  std::vector<MacroObservation> observations;
};

std::string encodeStagedExpansion(const StagedExpansion &result,
                                  std::size_t maximumBytes = std::size_t{8} *
                                                             1024 * 1024);
std::optional<StagedExpansion> decodeStagedExpansion(std::string_view bytes);

// Only concrete, storage-independent inputs may use this key. Declaration
// numbers are scoped to the authenticated ordered source outline.
struct StagedConstantQuery {
  SourceUnitId unit;
  std::size_t offset;
  FunctionId function;
  ConstructorId constructor;
  const SemanticType &constructedType;
  const std::vector<SemanticType> &typeArguments;
  const std::vector<CompileTimeValue> &valueArguments;
  const std::vector<SemanticType> &parameterTypes;
  ConstructorKind kind;
  bool directInitialization;
  const GenericSubstitution &substitution;
  const std::vector<ConstantValue> &arguments;
  const std::optional<ConstantValue> &receiver;
  bool concrete;
  // The worker sees the definitions preceding this request. A local added
  // in an unrelated body can shift the absolute statement counter.
  std::vector<FunctionId> visibleFunctions;
  std::vector<ConstructorId> visibleConstructors;
  std::vector<FunctionId> functions;
  std::vector<ConstructorId> constructors;
  std::string limits;
  std::string bindings;
};

struct StagedConstantAnswer {
  ConstantValue value;
  std::string bindings;
  std::size_t steps = 0, depth = 0;
  bool nativeObjectLayout = false;
};

std::string stagedQueryIdentity(StagedConstantQuery query);
std::string encodeStagedConstant(const StagedConstantAnswer &result);
std::optional<StagedConstantAnswer>
decodeStagedConstant(std::string_view bytes);

} // namespace lang
