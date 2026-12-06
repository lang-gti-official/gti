#pragma once

#include "gti/runtime_text_sites.h"

#include <optional>
#include <vector>

namespace lang {

struct FrontendResult;

[[nodiscard]] std::vector<RuntimeTextLiteral>
verifiedRuntimeTextLiterals(const FrontendResult &frontend,
                            std::vector<BodyQueryInput> *bodyInputs = nullptr);

// Only the frontend can prove that the replacement has the same checked
// type and the same effects on the rest of the body and its callers.
[[nodiscard]] std::optional<std::uint64_t>
checkedBodyInputValue(SemanticType::Kind type, std::string_view spelling);

[[nodiscard]] std::optional<std::size_t>
closedBodyLength(const ScalarBodyContract &contract, std::string_view source);

[[nodiscard]] std::optional<std::string>
scalarBodyEffects(const MirFunctionInstance &function);

} // namespace lang
