// A closure's parameter pack ends before its captures, and each element keeps
// its own lifetimes.
#include "gti/frontend.h"
#include "gti/region_scheme.h"

#include "unit_test.h"
#include <filesystem>

#include <iostream>
#include <vector>

namespace {
using namespace lang;

RegionType borrowedInt(SchemeRegion lifetime) {
  const SemanticType i = SemanticType::Int32;
  return {.erased = SemanticType::referenceTo(i, AccessMode::ReadOnly),
          .regions = {lifetime},
          .arguments = {{.erased = i}}};
}

RegionType closureType(std::vector<RegionType> parameters,
                       std::vector<RegionType> captures) {
  std::vector<SemanticType> args, held;
  for (const auto &value : parameters)
    args.push_back(value.erased);
  for (const auto &value : captures)
    held.push_back(value.erased);
  RegionType result{
      .erased = SemanticType::lambdaType(7, SemanticType::Void, args, held),
      .arguments = {{.erased = SemanticType::Void}}};
  for (auto &value : parameters)
    result.arguments.push_back(std::move(value));
  for (auto &value : captures)
    result.arguments.push_back(std::move(value));
  return result;
}

RegionType spread() {
  return {.erased = SemanticType::typePack(9), .packExpansion = true};
}
} // namespace

GTI_UNIT_TEST(region_scheme_lambda_pack_boundary) {
  for (unsigned count : {0u, 1u, 3u}) {
    std::vector<RegionType> lanes;
    for (unsigned i = 0; i < count; ++i)
      lanes.push_back(borrowedInt(30 + i));
    const auto open = closureType({borrowedInt(1), spread()},
                                  {borrowedInt(2), borrowedInt(1)});
    auto args = lanes;
    args.insert(args.begin(), borrowedInt(10));
    auto actual = closureType(args, {borrowedInt(20), borrowedInt(11)});
    RegionSubstitution sub;
    RegionBindingRemainder remainder;
    if (!bindRegionType(open, actual, sub, remainder) ||
        sub.types.size() != 1 || !sub.types.contains(9) ||
        !sub.types.at(9).erased.concretePack ||
        sub.types.at(9).arguments != lanes || sub.regions.size() != 2 ||
        sub.regions.at(1) != 10 || sub.regions.at(2) != 20 ||
        remainder.differing.size() != 1 ||
        remainder.differing.front().first != 10 ||
        remainder.differing.front().second != 11) {
      std::cerr << "capture boundary or repeated lifetime lost at arity "
                << count << '\n';
      return 1;
    }
  }
  return 0;
}

GTI_UNIT_TEST(region_scheme_lambda_pack_invalid_shape) {
  const auto a = borrowedInt(1);
  const auto b = borrowedInt(2);
  auto instance = closureType({a, b}, {a});
  auto binds = [](const RegionType &pattern, const RegionType &value) {
    RegionSubstitution sub;
    RegionBindingRemainder rest;
    return bindRegionType(pattern, value, sub, rest);
  };
  const auto pattern = closureType({spread()}, {a});
  auto mismatch = instance;
  mismatch.erased.lambdaId++;
  auto missing = instance;
  missing.arguments.pop_back();
  if (binds(pattern, mismatch) || binds(pattern, missing) ||
      binds(pattern, closureType({a, b, a}, {})) ||
      binds(closureType({spread(), spread()}, {a}), instance) ||
      binds(closureType({a, b}, {spread()}), instance)) {
    std::cerr << "accepted ambiguous pack or wrong capture inventory\n";
    return 1;
  }
  return 0;
}

// Parameters after the pack are bound to what the pack leaves, and a pack that
// has no elements yet stands for itself.
GTI_UNIT_TEST(region_scheme_lambda_pack_alignment) {
  const auto pattern =
      closureType({spread(), borrowedInt(2)}, {borrowedInt(5)});
  for (unsigned width : {0u, 1u, 3u}) {
    std::vector<RegionType> lanes;
    for (unsigned i = 0; i < width; ++i)
      lanes.push_back(borrowedInt(40 + i));
    auto args = lanes;
    args.push_back(borrowedInt(10));
    RegionSubstitution sub;
    RegionBindingRemainder rest;
    if (!bindRegionType(pattern, closureType(args, {borrowedInt(11)}), sub,
                        rest) ||
        sub.types.at(9).arguments != lanes || sub.regions.at(2) != 10 ||
        sub.regions.at(5) != 11)
      return 1;
  }
  RegionSubstitution sub;
  RegionBindingRemainder rest;
  if (!bindRegionType(
          pattern, closureType({spread(), borrowedInt(10)}, {borrowedInt(11)}),
          sub, rest) ||
      sub.types.at(9) != spread() || sub.regions.at(2) != 10 ||
      sub.regions.at(5) != 11)
    return 1;
  return bindRegionType(pattern, closureType({}, {borrowedInt(11)}), sub, rest);
}

// Binding the same pack twice pairs only the free slots. The two inner
// signatures bind their own lifetimes, even with identical erased types.
static int checkPackBinders(RegionSchemeProvider &semantics) {
  SchemeRegion next = 70;
  auto callback = SemanticType::functionSignature(
      SemanticType::StringView,
      {SemanticType::StringView, SemanticType::StringView});
  auto lane = [&] {
    return semantics.freshRegionType(callback, [&] { return ++next; });
  };
  auto first = lane(), second = lane();
  if (first.incomplete || second.incomplete || first.types.size() != 1 ||
      second.types.size() != 1 || first.types.front().binder.empty() ||
      first.types.front().binder.printable().bounds.empty())
    return 1;
  auto a = first.types.front(), b = second.types.front();
  const auto pattern = closureType({spread()}, {borrowedInt(3)});
  const auto actual = [&](RegionType inner, SchemeRegion free) {
    return closureType({inner, borrowedInt(free)}, {borrowedInt(20)});
  };
  RegionSubstitution sub;
  RegionBindingRemainder rest;
  if (!bindRegionType(pattern, actual(a, 10), sub, rest) ||
      !bindRegionType(pattern, actual(b, 11), sub, rest) ||
      sub.types.at(9).arguments.front() != a || rest.differing.size() != 1 ||
      rest.differing[0].first != 10 || rest.differing[0].second != 11)
    return 1;
  b.binder = {};
  if (bindRegionType(pattern, actual(b, 11), sub, rest) ||
      bindRegionType(pattern, closureType({a, a}, {borrowedInt(20)}), sub,
                     rest) ||
      sub.types.at(9).arguments.front() != a || rest.differing.size() != 1)
    return 1;
  return 0;
}

GTI_UNIT_TEST(region_scheme_lambda_pack_binders) {
  int result = 1;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &,
                           const MirProgram &) {
    result = checkPackBinders(schemes);
  };
  (void)Frontend(options).analyze(std::filesystem::current_path() /
                                      "pack_binders.gti",
                                  "int main() { return 0; }", {}, {}, {});
  return result;
}

// A substituted closure holds the elements of its pack as one grouped
// argument, which binds like the same elements in a flat list.
GTI_UNIT_TEST(region_scheme_lambda_pack_grouped) {
  const auto pattern =
      closureType({spread(), borrowedInt(2)}, {borrowedInt(5)});
  const auto grouped = [](std::vector<RegionType> lanes) {
    std::vector<SemanticType> types;
    for (const auto &lane : lanes)
      types.push_back(lane.erased);
    return RegionType{.erased = SemanticType::concreteTypePack(9, types),
                      .arguments = std::move(lanes)};
  };
  for (unsigned width : {0u, 1u, 3u}) {
    std::vector<RegionType> lanes;
    for (unsigned i = 0; i < width; ++i)
      lanes.push_back(borrowedInt(40 + i));
    RegionSubstitution sub;
    RegionBindingRemainder rest;
    if (!bindRegionType(
            pattern,
            closureType({grouped(lanes), borrowedInt(10)}, {borrowedInt(11)}),
            sub, rest) ||
        sub.types.at(9) != grouped(lanes) || sub.regions.at(2) != 10 ||
        sub.regions.at(5) != 11) {
      std::cerr << "a grouped pack differs from a flat one at arity " << width
                << '\n';
      return 1;
    }
  }
  const auto fails = [&](RegionType pack) {
    RegionSubstitution sub;
    RegionBindingRemainder rest;
    return !bindRegionType(
        pattern,
        closureType({std::move(pack), borrowedInt(10)}, {borrowedInt(11)}), sub,
        rest);
  };
  auto symbolic = spread();
  symbolic.regions.push_back(55);
  if (!fails(symbolic)) {
    std::cerr << "a symbolic pack with a lifetime of its own was bound\n";
    return 1;
  }
  if (!fails(grouped({spread()}))) {
    std::cerr << "a grouped pack that holds a symbolic one was bound\n";
    return 1;
  }
  return 0;
}
