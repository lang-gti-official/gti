#pragma once

// Lifetimes that a body writes in the type of a local, in a cast or in a type
// argument (RFC 0021 LC-3).

#include "gti/ast.h"
#include "gti/hir.h"
#include "gti/region_scheme.h"

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lang::regions {

// The lifetimes that one body writes where the analyzer can say what they mean:
// in the type of a local, and in what an expression names. In a closure, one of
// the function around it stands for any lifetime.
struct BodyWrites {
  std::unordered_map<const VariableDecl *, WrittenLocal> locals;
  std::unordered_map<const Expr *, WrittenRegions> expressions;
  // Optional type identities, separate from mandatory written lifetimes.
  std::unordered_map<const Expr *,
                     std::vector<std::pair<std::size_t, GenericParameterId>>>
      forwarded;
  // The type arguments of calls that write no lifetime and name a type
  // parameter of this body.
  std::unordered_map<const Expr *, std::vector<RegionType>> open;
  // Expressions that write something which nobody can describe.
  std::unordered_set<const Expr *> unknown;
  // The types and names whose meaning is known, by their place in the source.
  std::unordered_set<const void *> judged;
};

inline constexpr SchemeRegion firstUnwritten = SchemeRegion{1} << 28;
// Lifetimes that are not written get numbers beyond those of every scheme, from
// `*next` on. `closure` is the one that `body` belongs to, if it is a
// closure's.
[[nodiscard]] BodyWrites
findWrites(const HirBody &body, const SchemeOwner &owner, const HirProgram &hir,
           RegionSchemeProvider &schemes, const HirLambda *closure = nullptr,
           SchemeRegion *next = nullptr);

// Which types a body can write without a lifetime that MIR would lose. MIR has
// no lifetimes, so the check takes each one in a body's types for unwritten.
//
// Only what is known to write none is harmless: a built-in type, a type
// parameter, a class, enum or concept named directly, `_`, and an alias or an
// associated type with a harmless target, all with harmless arguments. Any
// other spelling, one that nobody thought of here included, leaves the body
// unjudged (LC-10). Names are compared by their last part, and one that several
// declarations share is as harmful as the worst of them. What the analyzer
// resolved is not asked by its name: a field, and a call of a function whose
// own defaults are known.
class WrittenTypes {
public:
  // All that the table is made from. Equal inputs make equal tables while the
  // declarations live: nobody changes one after the parser made it, and the
  // table reads no body.
  struct Inputs {
    std::vector<const Stmt *> declarations;
    // The names of the module's variables and of the `thread_local` ones.
    std::vector<std::string> variables;
    TargetInfo target;

    Inputs(std::vector<const Stmt *> declarations, const HirProgram &program,
           const TargetInfo &target);
    bool operator==(const Inputs &other) const;
  };
  explicit WrittenTypes(Inputs inputs);
  ~WrittenTypes();
  WrittenTypes(const WrittenTypes &) = delete;
  WrittenTypes &operator=(const WrittenTypes &) = delete;

  // The table for `inputs`, which is the one in `kept` if that has the same.
  // Otherwise it is made, and it takes the place in `kept`. Without `kept`
  // nobody asks again.
  [[nodiscard]] static std::shared_ptr<const WrittenTypes>
  find(Inputs inputs, std::shared_ptr<const WrittenTypes> *kept);
  // For tests. From zero on, `find` makes each table that it has kept again,
  // throws if they differ, and counts here how many it compared.
  static inline std::atomic<int> compareKept = -1;
  // Whether both say the same about every name.
  [[nodiscard]] bool same(const WrittenTypes &other) const;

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
  // are not part of it. `fields` says that they are the fields of an object.
  [[nodiscard]] std::optional<std::string>
  initializerReason(const ClassDecl *owner, bool fields, const HirBody &body,
                    const Judged &judged) const;

private:
  struct Names;
  class Search;
  const Inputs inputs;
  std::unique_ptr<const Names> names;
};

} // namespace lang::regions
