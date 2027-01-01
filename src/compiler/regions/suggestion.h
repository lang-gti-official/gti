#pragma once

// The lifetimes to write where a signature lacks a relation that its body
// needs (RFC 0021 LC-6, LC-7).

#include "body.h"

#include "gti/hir.h"
#include "gti/region_check.h"
#include "gti/region_scheme.h"
#include "gti/source_graph.h"

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace lang::regions {

// An end of a missing relation: a position in the signature's list of slots,
// `static`, a slot of the result, counted as in its type, or the object that
// the method consumes, which no lifetime of the signature stands for.
struct SuggestionEnd {
  enum class Kind { Position, Static, Result, Consumed };
  Kind kind = Kind::Position;
  std::size_t index = 0;

  friend auto operator<=>(const SuggestionEnd &,
                          const SuggestionEnd &) = default;
};

struct SuggestionNeed {
  SuggestionEnd longer;
  SuggestionEnd shorter;

  friend bool operator==(const SuggestionNeed &,
                         const SuggestionNeed &) = default;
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

// What a signature says once the suggestion is written, by position.
struct SuggestedSignature {
  SchemeOwner owner;
  // Where the slots of the result come from that get another lifetime.
  std::map<std::size_t, SuggestionEnd> result;
  // Lifetimes that now have one name, as relations in both directions.
  InferredRelations same;
  // The positions with a name. A body cannot ask its callers that something
  // outlives them, unless the signature says so.
  std::set<std::size_t> named;
};

struct SuggestedLifetimes {
  LifetimeSuggestion text;
  std::vector<SuggestedSignature> signatures;
};

// A body whose signature is wrong. `inferred` is what it asks of its callers
// already.
struct SuggestionTarget {
  SuggestionBody body;
  std::vector<SuggestionNeed> needs;
  const InferredRelations *inferred = nullptr;
};

// Names the lifetimes of the targets so that all their missing relations hold.
//
// The answer is all that has to be written: the signature, and the classes
// that hold a borrow without saying for how long. When a part of it cannot be
// written that way, only the reason is returned, because half an answer leads
// to the next error.
[[nodiscard]] SuggestedLifetimes
suggestLifetimes(const HirProgram &hir, RegionSchemeProvider &schemes,
                 const std::vector<SuggestionTarget> &targets,
                 const std::vector<SuggestionReliance> &reliances);

// The files outside the package that is compiled.
[[nodiscard]] std::set<std::string> foreignFiles(const SourceGraph &graph);

// Where an expression is written, from its first token to its last. The parser
// notes this for a whole expression, not for a part of one. Nothing for what
// is not written in one piece, such as what a macro puts together.
[[nodiscard]] std::optional<SourceSpan> writtenPlace(const Expr &expression);

} // namespace lang::regions
