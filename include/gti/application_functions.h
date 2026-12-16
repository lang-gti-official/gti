#pragma once

#include "gti/hir.h"

#include <map>
#include <optional>
#include <set>
#include <string>

namespace lang {

class MirProgram;
class PackageInstanceKeys;
class SemanticModel;
class SourceGraph;
struct PersistentInstanceIdentities;

// What the callers of a function rely on.
struct ApplicationFunction {
  // What its body establishes.
  std::string facts;
  // Names the instance and the contract that its declaration and body
  // establish. Empty if a caller needs the body itself.
  std::string contract;
  bool mayRaiseDefinedFailure = true;
  // Program storage it uses, by name, and whether it changes it.
  std::map<std::string, bool> storage;
  std::string retention;

  friend bool operator==(const ApplicationFunction &,
                         const ApplicationFunction &) = default;
};

inline constexpr std::string_view applicationScope = "application";

// Whether the type names code, as a lambda's or a function's own type does. An
// instance that it is an argument of has that code in it.
[[nodiscard]] bool namesCode(const SemanticType &);
[[nodiscard]] bool namesCode(const std::vector<SemanticType> &);

// The program's entry has no callers, so any contract holds.
[[nodiscard]] std::string applicationContract(PackageInstanceKeys &,
                                              const HirProgram &,
                                              const HirFunctionInstance &);

// Names program storage across builds. Empty if nothing does.
[[nodiscard]] std::string applicationStorage(const SemanticModel &,
                                             const SourceGraph &, SymbolId);
// The storage that each name which only one symbol has names.
[[nodiscard]] std::map<std::string, SymbolId>
applicationStorage(const SemanticModel &, const SourceGraph &);

// Every dynamic view, including one with no concrete implementation.
// A true entry means that the concrete type cannot carry a checked borrow.
struct ApplicationInventory {
  std::map<std::string, std::map<std::string, bool>> implementations;
  std::set<std::string> pointerTargets;
  // Functions by persistent identity: those whose address the program
  // takes, which an indirect call may reach, and those that a native
  // callback or thread task adapter runs. Callers that reach them reach
  // them without naming them.
  std::set<std::string> pointerFunctions;
  std::set<std::string> adapterFunctions;
  [[nodiscard]] bool covers(const ApplicationInventory &edited) const;
};
[[nodiscard]] std::optional<ApplicationInventory>
applicationInventory(const SemanticModel &, const SourceGraph &,
                     const HirProgram &, const MirProgram &,
                     const PersistentInstanceIdentities &, bool partial);

struct ApplicationBodies {
  std::optional<ApplicationInventory> inventory;
  std::map<HirFunctionInstanceId, ApplicationFunction> functions;
  // The facts of those whose users need not see the body.
  std::map<HirConstructorInstanceId, std::string> constructors;
  std::map<HirDestructorInstanceId, std::string> destructors;
};

// What a verified program defines, or just `only`.
struct ApplicationBodyIds {
  std::set<HirFunctionInstanceId> functions;
  std::set<HirConstructorInstanceId> constructors;
  std::set<HirDestructorInstanceId> destructors;
};
[[nodiscard]] ApplicationBodies
applicationBodies(const SemanticModel &, const SourceGraph &,
                  const HirProgram &, const MirProgram &,
                  const ApplicationBodyIds *only = nullptr,
                  const PersistentInstanceIdentities *ids = nullptr);

} // namespace lang
