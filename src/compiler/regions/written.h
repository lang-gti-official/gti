#pragma once

// Lifetimes that a body writes in the type of a local, in a cast or in a type
// argument (RFC 0021 LC-3).

#include "gti/ast.h"
#include "gti/hir.h"
#include "gti/region_scheme.h"

#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lang::regions {

// The lifetimes that one body writes where the analyzer can say what they mean:
// in the type of a local, and in what an expression names. Those of a closure's
// text are the closure's own.
struct BodyWrites {
  std::unordered_map<const VariableDecl *, RegionType> locals;
  std::unordered_map<const VariableDecl *, std::vector<SchemeOutlives>>
      localBounds;
  std::unordered_map<const Expr *, WrittenRegions> expressions;
  // Exact source-use descriptions, including those with no lifetime equations.
  // These cover written syntax only, not inferred/defaulted call arguments.
  std::unordered_map<const Expr *, WrittenTypeOccurrences> sourceTypes;
  // Optional type identities, separate from mandatory written lifetimes.
  std::unordered_map<const Expr *,
                     std::vector<std::pair<std::size_t, GenericParameterId>>>
      forwarded;
  // Expressions that write something which nobody can describe.
  std::unordered_set<const Expr *> unknown;
  // The types and names whose meaning is known, by their place in the source.
  std::unordered_set<const void *> judged;
};

// Lifetimes that are not written get numbers beyond those of every scheme.
// `closure` is the one that `body` belongs to, if it is a closure's.
[[nodiscard]] BodyWrites
findWrites(const HirBody &body, const SchemeOwner &owner, const HirProgram &hir,
           RegionSchemeProvider &schemes, const HirLambda *closure = nullptr);

// Which types a body can write without a lifetime that MIR would lose. MIR has
// no lifetimes, so the check takes each one in a body's types for unwritten.
//
// Only what is known to write none is harmless: a built-in type, a type
// parameter, a class, enum or concept named directly, `_`, and an alias or an
// associated type with a harmless target, all with harmless arguments. Any
// other spelling, one that nobody thought of here included, leaves the body
// unjudged (LC-10). Names are compared by their last part, and one that several
// declarations share is as harmful as the worst of them.
class WrittenTypes {
public:
  WrittenTypes(const std::vector<const Stmt *> &declarations,
               const HirBody &module, const TargetInfo &target);
  ~WrittenTypes();
  WrittenTypes(const WrittenTypes &) = delete;
  WrittenTypes &operator=(const WrittenTypes &) = delete;

  // Why a body cannot be judged for what it writes. A closure's body belongs
  // to the function around it. `source` can be null for a generated function.
  // `body` adds what the source does not show, such as expanded macros. What
  // is in `judged` is known to be harmless or is checked.
  using Judged = std::unordered_set<const void *>;
  [[nodiscard]] std::optional<std::string> reason(const FunctionDecl *source,
                                                  const ClassDecl *owner,
                                                  const HirBody &body,
                                                  const Judged &judged) const;
  [[nodiscard]] std::optional<std::string> reason(const ConstructorDecl *source,
                                                  const ClassDecl *owner,
                                                  const HirBody &body,
                                                  const Judged &judged) const;
  [[nodiscard]] std::optional<std::string> reason(const DestructorDecl *source,
                                                  const ClassDecl *owner,
                                                  const HirBody &body,
                                                  const Judged &judged) const;
  // The same for a body that runs initializers. The types of the variables
  // are not part of it.
  [[nodiscard]] std::optional<std::string>
  initializerReason(const ClassDecl *owner, const HirBody &body) const;

private:
  struct Names;
  class Search;
  std::unique_ptr<const Names> names;
};

} // namespace lang::regions
