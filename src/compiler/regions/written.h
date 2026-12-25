#pragma once

// Lifetimes that a body writes in the type of a local, in a cast or in a type
// argument (RFC 0021 LC-3).

#include "gti/ast.h"

#include <optional>
#include <string>

namespace lang::regions {

// Why a body cannot be judged for what it writes, if it writes a lifetime. MIR
// has no lifetimes, so the check would treat a written one as if it were not
// there. A closure's body belongs to the function around it here.
[[nodiscard]] std::optional<std::string>
writtenLifetime(const FunctionDecl &function, const ClassDecl *owner);
[[nodiscard]] std::optional<std::string>
writtenLifetime(const ConstructorDecl &constructor, const ClassDecl *owner);
[[nodiscard]] std::optional<std::string>
writtenLifetime(const DestructorDecl &destructor, const ClassDecl *owner);

} // namespace lang::regions
