#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lang {
class SemanticModel;
struct SemanticType;
enum class MirBodyKind;
struct FunctionInfo;
[[nodiscard]] std::string packageBorrowContract(const FunctionInfo &);
struct SymbolRecord;
class SourceGraph;
[[nodiscard]] std::string packageStorageKey(const SourceGraph &,
                                            const SymbolRecord &);
class HirProgram;

// What the last build named the lambdas of each function, constructor,
// destructor and lambda, by persistent identity.
//
// A lambda's identity counts it among those that its creator makes. An edit
// that adds or removes one would rename those after it, and with them every
// generic instance that names one. An edited program keeps the names instead.
// Only the lambdas of a build that starts afresh are named in order.
struct LambdaNames {
  struct Row {
    std::uint64_t code = 0;
    std::size_t number = 0;
    bool operator==(const Row &) const = default;
  };
  // In the order that the body makes them.
  std::map<std::string, std::vector<Row>, std::less<>> bodies;
};
// The numbers of a body's lambdas after an edit, given the code of each. The
// same code keeps its number. Of the rest, which may be edited, one takes the
// number of what was next to the same neighbour, or else the first that is
// left. Any more get new numbers.
[[nodiscard]] std::vector<std::size_t>
keepLambdaNames(std::span<const LambdaNames::Row> before,
                std::span<const std::uint64_t> now);

// Dense indexes are snapshot-local lookup handles only. A nonempty entry is a
// versioned structural digest. Missing or ambiguous identities must never
// select a cross-build record or alias a different executable body.
struct PersistentInstanceIdentities {
  std::vector<std::string> classes, functions, constructors, destructors,
      lambdas, enums;
  // The place of each lambda in the order that its creator makes them, from
  // one, and its number there. Zero for one that has no stable name.
  std::vector<std::pair<std::size_t, std::size_t>> lambdaNumbers;
};

[[nodiscard]] PersistentInstanceIdentities
persistentInstanceIdentities(const SemanticModel &, const HirProgram &);

// An exact name of each type, which says where nothing is written: an edit that
// only moves a class or a lambda keeps it. Two builds that name a type alike
// name the same type. Empty for a type that has no such name.
[[nodiscard]] std::vector<std::string>
typeIdentities(const SemanticModel &, const HirProgram &,
               std::span<const SemanticType *const>);

// For an edit's class inventory only. Unlike a symbol identity, this also
// distinguishes the stored environments of closures at the same position.
[[nodiscard]] std::vector<std::string>
applicationClassShapes(const SemanticModel &, const HirProgram &);
// The same for each payload enum: its variants and what they hold. Empty for
// an integral enum and for one that cannot be named.
[[nodiscard]] std::vector<std::string>
applicationEnumShapes(const SemanticModel &, const HirProgram &);

// Functions by file and by the position of the name.
using CodeSources = std::set<std::pair<std::string, std::size_t>>;

// Lookup before body demand and again at the lowering boundary. Only concrete
// identities whose call contract can be reconstructed without a body qualify.
class PackageInstanceKeys {
  struct Impl;
  std::unique_ptr<Impl> impl;

public:
  // An application also names what a lambda is part of. While its program is
  // being lowered, `learn` says which bodies are complete.
  PackageInstanceKeys(const SemanticModel &, const HirProgram &,
                      bool lambdas = false);
  ~PackageInstanceKeys();
  [[nodiscard]] std::string symbol(std::string_view package, std::size_t id);
  void learn(MirBodyKind, std::size_t id);
  // Where the functions are written that hold the code which these types name.
  // Nothing if one of them has no written place.
  [[nodiscard]] std::optional<CodeSources>
      sourcesOf(std::span<const std::vector<SemanticType> *const>);
  // From now on, leave out the creators of lambdas whose bodies the program
  // omits: an edit of one did not change the lambda.
  void ignoreKeptLambdas();
  // Why the last of these calls returned nothing.
  [[nodiscard]] std::string_view refusal() const;
  // A constructor with no borrowed result, or a destructor. A type the
  // compiler itself must see constructed or destroyed has no symbol.
  [[nodiscard]] std::string constructor(std::string_view package,
                                        std::size_t id);
  [[nodiscard]] std::string destructor(std::string_view package,
                                       std::size_t id);
  // As `persistentInstanceIdentities` names it. Empty if it cannot.
  [[nodiscard]] std::string lambdaIdentity(std::size_t id);
  // What the users of a lambda read of its declaration, and its layout. Empty
  // if some of it has no stable name.
  [[nodiscard]] std::string lambda(std::size_t id);
};
} // namespace lang
