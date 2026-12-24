// RFC 0021: what the borrow flow of an intrinsic adds to its signature. Each
// stated flow is applied to types written in a program.
#include "gti/frontend.h"
#include "gti/region_intrinsic_flow.h"
#include "gti/semantic_analyzer.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

namespace {
using namespace lang;

std::string text(const SchemeOutlives::Term &term) {
  if (const auto *region = std::get_if<SchemeRegion>(&term))
    return *region == staticSchemeRegion ? "static" : std::to_string(*region);
  return "T";
}

std::string text(const std::vector<SchemeOutlives> &relations) {
  std::vector<std::string> lines;
  for (const SchemeOutlives &relation : relations)
    lines.push_back(text(relation.longer) + ":" + text(relation.shorter));
  std::ranges::sort(lines);
  std::string result;
  for (const std::string &line : lines)
    result += (result.empty() ? "" : " ") + line;
  return result;
}

// Gives the call a type that an application cannot name.
using Adjust = std::function<void(SemanticVisitor &, IntrinsicUse &)>;

// The parameters of `sample` in `source` are the call's parameters and its
// result is the call's result, so its regions are numbered from 1 in the order
// they are written.
int withFlow(const std::string &source, IntrinsicKind kind,
             const std::function<bool(const IntrinsicFlow &,
                                      const IntrinsicUse &)> &holds,
             const Adjust &adjust = {}) {
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  FrontendOptions options;
  options.stopAfter = FrontendPhase::Semantics;
  bool held = false;
  std::string described = "not analyzed";
  options.inspectSemantics = [&](SemanticVisitor &semantics,
                                 const FrontendResult &program) {
    for (const SchemeOwner &owner :
         semantics.regionSchemeOwners(program.sourceGraph.entryUnit())) {
      if (owner.kind != SchemeOwner::Kind::Function ||
          semantics.model().findFunction(owner.id)->qualifiedName != "sample")
        continue;
      const RegionScheme &scheme = semantics.regionScheme(owner);
      IntrinsicUse use{.kind = kind,
                       .parameters = scheme.parameters,
                       .result = *scheme.result};
      if (adjust)
        adjust(semantics, use);
      const IntrinsicFlow flow = describeIntrinsicFlow(semantics, use);
      held = holds(flow, use);
      described = flow.incomplete ? *flow.incomplete
                                  : text(flow.relations) + " asserted " +
                                        text(flow.asserted);
    }
  };
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "region_intrinsic_flow.gti", source,
      {root / "prelude.gti"}, {}, {root});
  for (const auto &diagnostic : result.diagnostics)
    if (diagnostic.severity == DiagnosticSeverity::Error)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  if (!held)
    std::cerr << source << "\n  has " << described << '\n';
  return !held;
}

int related(const std::string &source, IntrinsicKind kind,
            const std::string &relations, const std::string &asserted = "",
            const Adjust &adjust = {}) {
  return withFlow(
      source, kind,
      [&](const IntrinsicFlow &flow, const IntrinsicUse &) {
        return !flow.incomplete && text(flow.relations) == relations &&
               text(flow.asserted) == asserted;
      },
      adjust);
}

const std::string owners = R"(
struct Named<T> { T item; };
struct Plain { int item; };
struct Other { std::string_view a; std::string_view b; };
)";

// For a result whose slots have to differ from the parameters'.
void lastIsResult(SemanticVisitor &, IntrinsicUse &use) {
  use.result = std::move(use.parameters.back());
  use.parameters.pop_back();
}
} // namespace

// Storage of an owner may keep only what the owner's type shows (LC-10 leaves
// the address itself to the unsafe author).
GTI_UNIT_TEST(region_intrinsic_owned_storage) {
  const std::string imports = "import std.memory;\n" + owners;
  int failures = 0;
  // Regions: 1 the object's text, 2 the owner's reference, 3 its text, then
  // the value.
  const auto initialize = [&](const std::string &owner,
                              const std::string &expected) {
    failures +=
        related(imports + "unsafe void sample(std::string_view* object, mut " +
                    owner + "& owner, std::string_view value) {}\n",
                IntrinsicKind::ObjectInitializeOwned, expected);
  };
  initialize("Named<std::string_view>", "1:3");
  // It does not name the object's type: any of its slots may come to hold it.
  initialize("Other", "1:3 1:4");
  // It has nowhere to show it.
  initialize("Plain", "1:static");
  const auto borrow = [&](const std::string &owner, bool writes,
                          const std::string &expected) {
    const std::string access = writes ? "mut " : "";
    failures +=
        related(imports + "unsafe " + access +
                    "std::string_view&<a> sample<lifetime a>(" +
                    (writes ? "" : "const ") + "std::string_view* object, " +
                    access + owner + "&<a> owner) { std::panic(\"\"); }\n",
                writes ? IntrinsicKind::ObjectBorrowOwnedMut
                       : IntrinsicKind::ObjectBorrowOwned,
                expected);
  };
  // 1 is `a`, 2 the object's text, 3 the owner's.
  borrow("Named<std::string_view>", false, "3:2");
  borrow("Named<std::string_view>", true, "2:3 3:2");
  // The address is all that says what an unrelated object holds.
  borrow("Other", false, "");
  borrow("Other", true, "2:3 2:4");
  // Another type parameter's argument is not the object.
  borrow("Named<int>", true, "2:static");
  return failures;
}

GTI_UNIT_TEST(region_intrinsic_relocation) {
  // 1 the target's text, 2 the destination, 3 its text, 4 the source's object,
  // 5 the source, 6 its text.
  return related("import std.memory;\n" + owners + R"(
unsafe void sample(std::string_view* to, mut Named<std::string_view>& destination,
                   std::string_view* from, mut Named<std::string_view>& source) {}
)",
                 IntrinsicKind::ObjectRelocateOwned, "1:3 6:4");
}

// An erased object's borrows are behind one region and come back from it.
GTI_UNIT_TEST(region_intrinsic_erased_references) {
  const std::string source = "import std.functional;\n" + owners;
  const Adjust erased = [](SemanticVisitor &semantics, IntrinsicUse &use) {
    const RegionScheme &scheme = semantics.regionScheme(
        semantics.intrinsicDeclarations(use.kind).front());
    if (use.kind == IntrinsicKind::EraseReference)
      use.result = *scheme.result;
    else
      use.parameters[0].arguments = scheme.parameters[0].arguments;
  };
  const Adjust restored = [&](SemanticVisitor &semantics, IntrinsicUse &use) {
    lastIsResult(semantics, use);
    erased(semantics, use);
  };
  return related(source + "void sample(Other& object) {}\n",
                 IntrinsicKind::EraseReference, "2:1 3:1", "", erased) +
         related(source + "void sample(Plain& object, Other& result) {}\n",
                 IntrinsicKind::RestoreReference, "", "1:3 1:4", restored) +
         related(source + "void sample(Plain& object, Plain& result) {}\n",
                 IntrinsicKind::RestoreReference, "", "", restored);
}

// LC-9: a base class shows the slots that the object gives it and hides the
// rest.
GTI_UNIT_TEST(region_intrinsic_upcasts) {
  const std::string classes = R"(
import std.memory;
interface Reader<T> { T read(); };
class Direct<T> : public Reader<T> {
  T item;
public:
  Direct(T item) : item(item) {}
  T read() override { return this.item; }
};
class Counting<T> : public Reader<T> {
  T item;
  int& count;
public:
  Counting(T item, int& count) : item(item), count(count) {}
  T read() override { return this.item; }
};
class Further<T> : public Counting<T> {
public:
  Further(T item, int& count) : Counting<T>(item, count) {}
};
)";
  // An owner of what each parameter refers to. Regions 1 and up are those of
  // the first reference and object, then of the second.
  const Adjust own = [](SemanticVisitor &semantics, IntrinsicUse &use) {
    const RegionScheme &scheme = semantics.regionScheme(
        semantics.intrinsicDeclarations(use.kind).front());
    const auto owner = [&](const RegionType &open, const RegionType &object) {
      RegionType type = open;
      type.arguments = object.arguments;
      return type;
    };
    use.result = owner(*scheme.result, use.parameters[1]);
    use.parameters = {owner(scheme.parameters[0], use.parameters[0])};
  };
  const auto cast = [&](const std::string &object, const std::string &target,
                        const std::string &expected) {
    return related(classes + "void sample(" + object +
                       "<std::string_view>& object, " + target +
                       "<std::string_view>& target) {}\n",
                   IntrinsicKind::UniqueOwnerUpcast, expected, "", own);
  };
  return cast("Direct", "Reader", "2:4 4:2") +
         cast("Counting", "Reader", "2:5 3:static 5:2") +
         cast("Further", "Reader", "2:5 3:static 5:2") +
         cast("Further", "Counting", "2:5 3:6 5:2 6:3") +
         // An unrelated class is not a base.
         withFlow(
             classes + "void sample(Direct<std::string_view>& object, "
                       "Counting<std::string_view>& target) {}\n",
             IntrinsicKind::UniqueOwnerUpcast,
             [](const IntrinsicFlow &flow, const IntrinsicUse &) {
               return flow.incomplete.has_value();
             },
             own);
}

GTI_UNIT_TEST(region_intrinsic_constructions_and_calls) {
  int failures = 0;
  failures +=
      withFlow("import std.memory;\n" + owners +
                   "unsafe void sample(Other* object, std::string_view a, "
                   "std::string_view b) {}\n",
               IntrinsicKind::ObjectConstruct,
               [](const IntrinsicFlow &flow, const IntrinsicUse &use) {
                 return flow.construction &&
                        flow.construction->firstArgument == 1 &&
                        flow.construction->object ==
                            use.parameters[0].arguments.front() &&
                        flow.declaration && flow.relations.empty();
               });
  failures +=
      withFlow("import std.memory;\n" + owners +
                   "unsafe void sample(Other* object, mut Plain& owner, "
                   "std::string_view a, std::string_view b) {}\n",
               IntrinsicKind::ObjectConstructOwned,
               [](const IntrinsicFlow &flow, const IntrinsicUse &) {
                 return flow.construction &&
                        flow.construction->firstArgument == 2 &&
                        text(flow.relations) == "1:static 2:static";
               });
  // A pointer to another type says nothing about what is behind it.
  failures += withFlow(
      "unsafe Other* sample(int* object) { return nullptr; }\n" + owners,
      IntrinsicKind::RawPointerConversion,
      [](const IntrinsicFlow &flow, const IntrinsicUse &) {
        return flow.unverified && flow.relations.empty();
      });
  return failures;
}

// The new thread calls the task. Two functions declare the operation, and the
// handle decides which; the one that keeps a result receives it.
GTI_UNIT_TEST(region_intrinsic_thread_spawn) {
  std::vector<std::size_t> declarations;
  int failures = 0;
  for (const std::size_t handle : {0u, 1u})
    failures += withFlow(
        "import std.thread;\n" + owners +
            "int32_t sample(mut Plain& handle, Plain task) { return 0; }\n",
        IntrinsicKind::ThreadSpawn,
        [&](const IntrinsicFlow &flow, const IntrinsicUse &use) {
          if (!flow.declaration || flow.invocations.size() != 1)
            return false;
          declarations.push_back(flow.declaration->id);
          const auto &call = flow.invocations.front();
          const auto &kept = use.parameters[0].arguments.front().arguments;
          return call.callee == use.parameters[1] &&
                 call.result.has_value() == !kept.empty() &&
                 (kept.empty() || *call.result == kept.front());
        },
        [&](SemanticVisitor &semantics, IntrinsicUse &use) {
          use.parameters[0] =
              semantics
                  .regionScheme(
                      semantics.intrinsicDeclarations(use.kind).at(handle))
                  .parameters[0];
        });
  if (declarations.size() != 2 || declarations[0] == declarations[1])
    ++failures;
  return failures;
}
