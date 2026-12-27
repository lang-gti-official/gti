// Closure parameter packs end before captures and keep each lane's lifetimes.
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

// A symbolic or grouped pack belongs only at the declared parameter. A
// mismatch in the final capture must not commit any earlier constraints.
GTI_UNIT_TEST(region_scheme_lambda_pack_alignment) {
  const auto held = borrowedInt(5);
  const auto fixed = borrowedInt(2);
  const auto pattern = closureType({spread(), fixed}, {held});
  const auto concrete = borrowedInt(10);
  const auto capture = borrowedInt(11);
  for (unsigned width : {0u, 1u, 3u}) {
    std::vector<RegionType> lanes;
    std::vector<SemanticType> types;
    for (unsigned i = 0; i < width; ++i) {
      lanes.push_back(borrowedInt(i + 40));
      types.push_back(lanes.back().erased);
    }
    const RegionType group{.erased = SemanticType::concreteTypePack(9, types),
                           .arguments = lanes};
    auto flat = lanes;
    flat.push_back(concrete);
    for (const auto &args : {flat, std::vector<RegionType>{group, concrete}}) {
      RegionSubstitution sub;
      RegionBindingRemainder rest;
      if (!bindRegionType(pattern, closureType(args, {capture}), sub, rest) ||
          sub.types.at(9) != group || sub.regions.at(2) != 10 ||
          sub.regions.at(5) != 11)
        return 1;
    }
  }
  const auto fails = [&](std::vector<RegionType> args, RegionType last) {
    RegionSubstitution sub;
    sub.regions.emplace(2, 13);
    RegionBindingRemainder rest;
    rest.differing.emplace_back(1, 2);
    return !bindRegionType(pattern, closureType(args, {last}), sub, rest) &&
           sub.regions.size() == 1 && sub.regions.at(2) == 13 &&
           sub.types.empty() && rest.differing.size() == 1 &&
           rest.bounds.empty();
  };
  auto symbolic = spread();
  RegionSubstitution sub;
  RegionBindingRemainder rest;
  if (!bindRegionType(pattern, closureType({symbolic, concrete}, {capture}),
                      sub, rest) ||
      sub.types.at(9) != symbolic || sub.regions.at(5) != 11)
    return 1;
  if (!fails({symbolic}, capture) || !fails({}, capture) ||
      !fails({concrete, concrete}, {.erased = SemanticType::Int32}))
    return 1;
  symbolic.regions.push_back(55);
  if (!fails({symbolic, concrete}, capture))
    return 1;
  RegionType bad{.erased = SemanticType::concreteTypePack(9, {spread().erased}),
                 .arguments = {spread()}};
  if (!fails({bad, concrete}, capture))
    return 1;
  return 0;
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
