#pragma once

// The lifetimes to write where a signature lacks a relation that its body
// needs (RFC 0021 LC-6, LC-7).

#include "body.h"

#include "gti/hir.h"
#include "gti/region_check.h"
#include "gti/region_scheme.h"

#include <cstddef>
#include <functional>
#include <optional>
#include <vector>

namespace lang::regions {

// An end of a missing relation: a position in the signature's list of slots,
// `static`, or a slot of the result, counted as in its type.
struct SuggestionEnd {
  enum class Kind { Position, Static, Result };
  Kind kind = Kind::Position;
  std::size_t index = 0;

  friend auto operator<=>(const SuggestionEnd &,
                          const SuggestionEnd &) = default;
};

struct SuggestionNeed {
  SuggestionEnd longer;
  SuggestionEnd shorter;
};

// A body with a signature that belongs to a class or to nothing.
struct SuggestionBody {
  SchemeOwner owner;
  // One of them is set.
  const FunctionDecl *function = nullptr;
  const ConstructorDecl *constructor = nullptr;
  ClassId ownerClass = 0;
};

// The bodies that rely on their callers for something, with what that is. Once
// a class writes a lifetime, its members have to write it too.
struct SuggestionReliance {
  SuggestionBody body;
  const InferredRelations *inferred = nullptr;
};

// Names the lifetimes of `body` so that all its missing relations hold.
//
// The answer is all that has to be written: the signature, and the classes
// that hold a borrow without saying for how long. Nothing at all is returned
// when a part of it could not be written that way, because half an answer
// leads to the next error.
[[nodiscard]] std::optional<LifetimeSuggestion>
suggestLifetimes(const HirProgram &hir, RegionSchemeProvider &schemes,
                 const SuggestionBody &body,
                 const std::vector<SuggestionNeed> &needs,
                 const std::vector<SuggestionReliance> &reliances);

} // namespace lang::regions
