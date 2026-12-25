#pragma once

// Lifetimes that a body writes in the type of a local, in a cast or in a type
// argument (RFC 0021 LC-3).

#include "gti/ast.h"
#include "gti/hir.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace lang::regions {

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
  // `body` adds what the source does not show, such as expanded macros.
  [[nodiscard]] std::optional<std::string> reason(const FunctionDecl *source,
                                                  const ClassDecl *owner,
                                                  const HirBody &body) const;
  [[nodiscard]] std::optional<std::string> reason(const ConstructorDecl *source,
                                                  const ClassDecl *owner,
                                                  const HirBody &body) const;
  [[nodiscard]] std::optional<std::string> reason(const DestructorDecl *source,
                                                  const ClassDecl *owner,
                                                  const HirBody &body) const;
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
