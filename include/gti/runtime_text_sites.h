#pragma once

#include "gti/mir.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lang {

struct RuntimeValueUse {
  MirBodyAddress body;
  HirValueId value = 0;
};

// A closed function can read its formals and use built-in scalar operations.
// Its type, failure ABI, and verified effects are the complete caller contract.
struct ScalarBodyContract {
  struct Parameter {
    std::string name;
    SemanticType::Kind type;
    bool writable;
  };
  std::vector<Parameter> parameters;
  std::string effects;
};

// A verified input to an ordinary runtime body. The source position and
// checked result type survive a rebuild. The concrete HIR identity is used
// only by the producer to bind the input to the exact emitted computation.
struct BodyQueryInput {
  std::string source;
  // Receipt-local grouping key for multiple inputs in a single body. Never
  // used to look up a declaration in a later compiler session.
  std::size_t owner = 0;
  std::size_t offset = 0;
  std::string spelling;
  SemanticType::Kind type = SemanticType::Unknown;
  bool allowsResize = false;
  RuntimeValueUse use;
  std::optional<ScalarBodyContract> function;
};

// A written token whose payload reaches an ordinary runtime argument in a
// successfully checked program. Concrete use IDs are local to that lowering.
struct RuntimeTextLiteral {
  std::string source;
  std::size_t quoteOffset = 0;
  std::string bytes;
  std::vector<RuntimeValueUse> uses;
  bool allowsResize = false;
};

[[nodiscard]] bool isPlainRuntimeText(std::string_view bytes);

// Replay can check a token against its recorded scalar type without access
// to the frontend. The frontend still decides which inputs may be replayed.
[[nodiscard]] std::optional<std::uint64_t>
checkedBodyInputValue(SemanticType::Kind type, std::string_view spelling);

} // namespace lang
