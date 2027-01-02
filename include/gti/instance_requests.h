#pragma once

#include "gti/application_functions.h"
#include "gti/ast.h"
#include "gti/hir.h"
#include "gti/semantic_model.h"

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lang {

// Names for the declarations of one program that a later build can look up. An
// edit moves positions, and identifiers belong to one build, so a name is the
// file, the qualified name, and how many of that name come before it. Another
// declaration can take over a name; whoever uses one to find an instance must
// compare the identity of what it found.
class DeclarationNames {
public:
  using Name = std::tuple<std::string, std::string, std::size_t>;
  using Place = std::pair<std::string, std::size_t>;

  DeclarationNames(const SemanticModel &, const Program &, const TargetInfo &);

  template <typename Info>
  [[nodiscard]] std::optional<Name> of(const Info &info) const {
    const auto found = names.find(static_cast<const Stmt *>(info.declaration));
    return found == names.end() ? std::nullopt : std::optional(found->second);
  }
  [[nodiscard]] const Stmt *find(const Name &) const;
  // A generic parameter by the class or function that declares it and its
  // position there.
  using Parameter = std::pair<Name, std::size_t>;
  [[nodiscard]] const Parameter *parameter(GenericParameterId) const;
  // Zero if there is none.
  [[nodiscard]] GenericParameterId parameter(const Parameter &) const;
  // The only function, constructor or destructor whose name is here.
  [[nodiscard]] const Stmt *at(const Place &) const;
  [[nodiscard]] const SemanticModel &model() const { return semantics; }

private:
  void visit(const StmtList &, const TargetInfo &);
  void name(const Stmt &, const Token &, std::string);
  void place(const Stmt &, const Token &);

  const SemanticModel &semantics;
  std::map<const Stmt *, Name> names;
  std::map<Name, const Stmt *> declarations;
  std::map<Place, const Stmt *> bodies;
  std::unordered_map<GenericParameterId, Parameter> parameters;
};

// The types of the lambdas that a program has by now, by their identities.
using ClosureTypes = std::map<std::string, SemanticType, std::less<>>;

// Writes instances so that a later build can lower one without lowering the
// body that first asked for it.
class InstanceRequestWriter {
public:
  // The identity of the lambda that a type is of. Empty if it has none.
  using Closures = std::function<std::string(const SemanticType &)>;

  InstanceRequestWriter(InstanceRequestTable &table,
                        const DeclarationNames &names, Closures closures)
      : table(table), names(names), closures(std::move(closures)) {}

  // Zero if some part has no name.
  [[nodiscard]] InstanceRequestTable::Index
  write(const HirConstantInstances::Instance &);
  [[nodiscard]] std::optional<InstanceRequestTable::Index>
  type(const SemanticType &);

private:
  InstanceRequestTable &table;
  const DeclarationNames &names;
  Closures closures;
  ClosureTypes known;
  std::set<InstanceRequestTable::Index> refused;
};

// What the request says, but for `source`. Nothing if a declaration or a lambda
// that it names is not there.
[[nodiscard]] std::optional<HirConstantInstances::Instance>
readInstanceRequest(const InstanceRequestTable &, InstanceRequestTable::Index,
                    const DeclarationNames &, const ClosureTypes &);

// What a checked function does with the callables that it is given, for a build
// that does not check it again. Nothing if some part has no name.
[[nodiscard]] std::optional<std::vector<std::string>>
writeCallables(const FunctionInfo &, const DeclarationNames &);
[[nodiscard]] std::optional<std::vector<CallableParameterContract>>
readCallables(const std::vector<std::string> &, const FunctionInfo &,
              const DeclarationNames &);

} // namespace lang
