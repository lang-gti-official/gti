#pragma once

// Lifetimes that a body writes in the type of a local, in a cast or in a type
// argument (RFC 0021 LC-3).

#include "gti/ast.h"

#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace lang::regions {

using Names = std::set<std::string, std::less<>>;

// The names in `declarations` that bring a written lifetime along: an alias
// such as `using Text = std::string_view<static>`, a class with such an alias,
// and a declaration with such a default type argument.
[[nodiscard]] Names
namesThatWrite(const std::vector<const Stmt *> &declarations);

// Why a body cannot be judged for what it writes, if it writes a lifetime. MIR
// has no lifetimes, so the check would treat a written one as if it were not
// there. A closure's body belongs to the function around it here. A body that
// mentions one of `writing` counts, whatever it means by that name.
[[nodiscard]] std::optional<std::string>
writtenLifetime(const FunctionDecl &function, const ClassDecl *owner,
                const Names &writing);
[[nodiscard]] std::optional<std::string>
writtenLifetime(const ConstructorDecl &constructor, const ClassDecl *owner,
                const Names &writing);
[[nodiscard]] std::optional<std::string>
writtenLifetime(const DestructorDecl &destructor, const ClassDecl *owner,
                const Names &writing);
// The same for the body that runs one variable's or field's initializer. The
// variable's own type is not part of it.
[[nodiscard]] std::optional<std::string>
writtenLifetime(const VariableDecl &variable, const ClassDecl *owner,
                const Names &writing);

// The fields of a class, those in groups included.
[[nodiscard]] std::vector<const VariableDecl *> fieldsOf(const ClassDecl &type);

} // namespace lang::regions
