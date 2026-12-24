#pragma once

// Lifetime slots of concrete types (RFC 0021 LC-1, LC-2, LC-4, LC-8).
//
// A type's slots are one flat list: those its outermost constructor adds,
// then those of each type argument in order. A RegionType from a scheme lists
// regions in the same order, so replacing a type parameter by its slots is
// concatenation and one parameter always keeps one set of slots.

#include "gti/mir.h"
#include "gti/region_check.h"
#include "problem.h"

#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace lang::regions {

// A concrete type and the region in each of its slots.
struct Typed {
  SemanticType type = SemanticType::Unknown;
  std::vector<Region> regions;
};

// The parts of a class or enum value. Two different parts are disjoint.
[[nodiscard]] inline Projection fieldPart(SymbolId symbol) {
  return {Projection::Kind::Part, std::uint64_t{symbol} * 4};
}
[[nodiscard]] inline Projection basePart(std::size_t position) {
  return {Projection::Kind::Part, std::uint64_t{position} * 4 + 1};
}
[[nodiscard]] inline Projection payloadPart(std::size_t variant,
                                            std::size_t element) {
  return {Projection::Kind::Part,
          (std::uint64_t{variant} << 20 | element) * 4 + 2};
}

struct TypeLayout {
  // Slots the constructor itself adds.
  std::size_t own = 0;
  std::size_t count = 0;
  // LC-4, composed through the type, for each slot.
  std::vector<RegionVariance> variance;
  // Where each argument's slots start. A lambda's arguments are its captures.
  std::vector<std::size_t> offsets;
};

// The regions of one use of a scheme.
struct Substitution {
  // By SchemeRegion.
  std::vector<Region> regions;
  // A pack binds any number of types; an ordinary parameter binds one.
  std::map<GenericParameterId, std::vector<Typed>> parameters;
  // The element an expansion is at.
  std::size_t element = 0;
};

class TypeTable {
public:
  // `report` receives why a type or scheme is not supported (LC-10).
  using Report = std::function<void(std::string)>;

  TypeTable(const MirProgram &program, const RegionSchemeSource &schemes);

  void setReport(Report value) { report = std::move(value); }

  [[nodiscard]] const RegionScheme *scheme(SchemeOwner::Kind kind,
                                           std::size_t id);
  [[nodiscard]] const TypeLayout &layout(const SemanticType &type);
  [[nodiscard]] std::size_t slots(const SemanticType &type) {
    return layout(type).count;
  }

  [[nodiscard]] Typed argument(const Typed &value, std::size_t index);
  [[nodiscard]] Typed referent(const Typed &reference) {
    return argument(reference, 0);
  }
  [[nodiscard]] Typed field(const Typed &object, SymbolId symbol);
  [[nodiscard]] Typed payload(const Typed &object, std::size_t variant,
                              std::size_t element);
  // The payload element a pattern or projection symbol names.
  [[nodiscard]] std::optional<std::pair<std::size_t, std::size_t>>
  payloadOf(SymbolId symbol) const;
  [[nodiscard]] Typed base(const Typed &object, std::size_t position);
  [[nodiscard]] std::vector<std::pair<SchemeMember, Typed>>
  members(const Typed &object);

  // Binds the type parameters `pattern` names to the parts of `actual`, with
  // regions from `fresh`.
  void bind(const RegionType &pattern, const SemanticType &actual,
            Substitution &substitution,
            const std::function<Region()> &fresh);
  [[nodiscard]] Typed instantiate(const RegionType &pattern,
                                  const Substitution &substitution);

  // The slots a value's destruction may observe (LC-8).
  [[nodiscard]] const std::vector<bool> &observed(const SemanticType &type);
  // The parts of a value whose own destructor may write through references
  // the part holds, as paths from the value.
  [[nodiscard]] const std::vector<std::vector<Projection>> &
  writingParts(const SemanticType &type);
  [[nodiscard]] bool destroys(const SemanticType &type) {
    return !writingParts(type).empty();
  }

private:
  struct TypeHash {
    std::size_t operator()(const SemanticType &type) const;
  };
  template <class Value>
  using ByType = std::unordered_map<SemanticType, Value, TypeHash>;

  const MirProgram &program;
  const RegionSchemeSource &schemes;
  Report report;
  ByType<TypeLayout> layouts;
  ByType<std::vector<bool>> observations;
  ByType<std::vector<std::vector<Projection>>> writers;
  std::unordered_map<SymbolId, std::pair<std::size_t, std::size_t>> payloads;
  std::set<std::size_t> reportedClasses;

  void fail(std::string reason) {
    if (report)
      report(std::move(reason));
  }
  [[nodiscard]] TypeLayout makeLayout(const SemanticType &type);
  [[nodiscard]] const RegionScheme *declaration(const SemanticType &type);
  [[nodiscard]] Substitution within(const Typed &object,
                                    const RegionScheme &scheme);
  void observe(const Typed &value, const std::function<void(Region)> &mark,
               std::vector<std::size_t> &path);
  void findWriters(const Typed &value, std::vector<Projection> &path,
                   std::vector<std::size_t> &classes,
                   std::vector<std::vector<Projection>> &found);
};

[[nodiscard]] bool sameShape(const SemanticType &a, const SemanticType &b);

} // namespace lang::regions
