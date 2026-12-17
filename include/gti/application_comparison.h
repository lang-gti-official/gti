#pragma once

#include "gti/application_functions.h"
#include "gti/ast.h"

namespace lang {

// The entry has no callers. The driver separately checks the declaration
// contract, recorded body and any dispatch obligations.
inline bool sameApplicationFacts(const ApplicationFunction &before,
                                 const ApplicationFunction &after, bool entry) {
  return entry ? before.mayRaiseDefinedFailure == after.mayRaiseDefinedFailure
               : before.facts == after.facts;
}

// Only parser-owned ordinary bodies may be removed from a unit interface.
inline bool separateApplicationBody(const FunctionDecl &function) {
  return function.body() && !function.isConstexpr() && !function.isVirtual() &&
         !function.isOverride() && !function.isPure() && !function.isMacro() &&
         !function.isProceduralMacro() &&
         function.genericParameters().empty() && !function.definitionOwner() &&
         !function.hasCLinkage() && !function.operatorName() &&
         !function.runtimeBinding() && !function.name().generated &&
         !function.name().expansion;
}

inline bool validApplicationExtent(const FunctionDecl &function,
                                   std::string_view path,
                                   std::string_view source,
                                   std::size_t cursor) {
  const auto &extent = function.body()->extent();
  return extent && extent->source == path && extent->start >= cursor &&
         extent->start < extent->end && extent->end <= source.size() &&
         source[extent->start] == '{' && source[extent->end - 1] == '}';
}
} // namespace lang
