// RFC 0021: what the borrow flow of an intrinsic adds to its signature. Each
// stated flow is applied to types written in a program.
#include "../verified_mir_test_access.h"
#include "gti/frontend.h"
#include "gti/region_check.h"
#include "gti/region_intrinsic_flow.h"
#include "gti/semantic_analyzer.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <iostream>
#include <set>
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

// All that a flow relates. An object that enters a place, or that its owner
// hides, counts as one that is only read: `region_programs` has the other ones.
std::string text(const IntrinsicFlow &flow) {
  std::vector<SchemeOutlives> all = flow.relations;
  const auto add = [&](SchemeRegion longer, SchemeRegion shorter) {
    const SchemeOutlives relation{longer, shorter};
    if (std::ranges::find(all, relation) == all.end())
      all.push_back(relation);
  };
  for (const auto &[from, to] : flow.moves) {
    std::vector<std::pair<SchemeRegion, SchemeRegion>> slots;
    if (!pairRegions(from, to, slots))
      return "a move between different types";
    for (const auto &[longer, shorter] : slots)
      add(longer, shorter);
  }
  if (flow.hidden) {
    const std::function<void(const RegionType &)> visit =
        [&](const RegionType &part) {
          for (const SchemeRegion region : part.regions) {
            if (flow.hidden->slots.empty())
              add(region, staticSchemeRegion);
            for (const SchemeRegion slot : flow.hidden->slots)
              add(region, slot);
          }
          for (const RegionType &argument : part.arguments)
            visit(argument);
        };
    visit(flow.hidden->object);
  }
  return text(all);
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
      described = flow.incomplete ? *flow.incomplete : text(flow);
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
            const std::string &relations, const Adjust &adjust = {}) {
  return withFlow(
      source, kind,
      [&](const IntrinsicFlow &flow, const IntrinsicUse &) {
        return !flow.incomplete && text(flow) == relations;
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
                 IntrinsicKind::EraseReference, "2:1 3:1", erased) +
         related(source + "void sample(Plain& object, Other& result) {}\n",
                 IntrinsicKind::RestoreReference, "1:3 1:4", restored) +
         related(source + "void sample(Plain& object, Plain& result) {}\n",
                 IntrinsicKind::RestoreReference, "", restored);
}

// LC-9: a base class shows the slots that the object gives it and hides the
// rest.
GTI_UNIT_TEST(region_intrinsic_upcasts) {
  const std::string classes = R"(
import std.memory;
import std.meta;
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
class Computed<F> : public Reader<std::meta::callable_return_type<F>> {
public:
  Computed() = default;
  std::meta::callable_return_type<F> read() override {
    return std::meta::callable_return_type<F>("");
  }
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
                   IntrinsicKind::UniqueOwnerUpcast, expected, own);
  };
  return cast("Direct", "Reader", "2:4 4:2") +
         cast("Counting", "Reader", "2:5 3:static 5:2") +
         cast("Further", "Reader", "2:5 3:static 5:2") +
         cast("Further", "Counting", "2:5 3:6 5:2 6:3") +
         // The class has a slot of its own for what its base computes.
         related(classes + "void sample(Computed<std::string_view()>& object, "
                           "Reader<std::string_view>& target) {}\n",
                 IntrinsicKind::UniqueOwnerUpcast, "2:4 4:2", own) +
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
                        text(flow) == "1:static 2:static";
               });
  return failures;
}

// The same flows for an owner that a program writes over raw storage. What is
// constructed in a slot goes into the slots of the pointer's element, which are
// the ones that the owner's `T` shows.
GTI_UNIT_TEST(region_intrinsic_user_storage) {
  const std::string source = R"(
import std.memory;
struct View<lifetime a> { int&<a> value; View(int&<a> value) : value(value) {} };
class Slot<std::layout_queryable T> {
  mut std::uninitialized<T> bytes{};
public:
  Slot() {}
};
)";
  int failures = 0;
  // `construct_at(address, value)`: 1 the element's borrow, then the value's.
  for (const char *element : {"View<_>", "std::string_view"})
    failures +=
        withFlow(source + "unsafe void sample(" + element + "* address, " +
                     element + " value) {}\n",
                 IntrinsicKind::ObjectConstruct,
                 [](const IntrinsicFlow &flow, const IntrinsicUse &use) {
                   return !flow.incomplete && flow.construction &&
                          flow.construction->firstArgument == 1 &&
                          flow.construction->object.regions.front() == 1 &&
                          use.parameters[1].regions.front() == 2 &&
                          flow.unverified.empty();
                 });
  // 1 the element's borrow, 2 the owner's reference, 3 its element's borrow.
  failures += withFlow(
      source + "unsafe void sample(View<_>* address, mut Slot<View<_>>& owner, "
               "View<_> value) {}\n",
      IntrinsicKind::ObjectConstructOwned,
      [](const IntrinsicFlow &flow, const IntrinsicUse &) {
        return !flow.incomplete && flow.construction &&
               flow.construction->firstArgument == 2 && text(flow) == "1:3";
      });
  failures += related(
      source + "unsafe void sample(View<_>* address, mut Slot<View<_>>& owner, "
               "View<_> value) {}\n",
      IntrinsicKind::ObjectInitializeOwned, "1:3");
  // `*address` returned under the owner's borrow, as in `assume_ref`: 4 is the
  // result's borrow and 5 what it refers to holds.
  failures +=
      related(source + "unsafe void sample(const View<_>* address, "
                       "Slot<View<_>>& owner, View<_>& result) {}\n",
              IntrinsicKind::RawBorrow, "1:5 2:4 3:1 5:1", lastIsResult);
  failures +=
      related(source + "unsafe void sample(View<_>* address, mut "
                       "Slot<View<_>>& owner, mut View<_>& result) {}\n",
              IntrinsicKind::RawBorrowMut, "1:3 1:5 2:4 3:1 5:1", lastIsResult);
  return failures;
}

// What a restored object holds is a relation like any other. Only the type of a
// function pointer can hide the object, and there the one region that carries
// it is named, never the regions of ordinary arguments.
GTI_UNIT_TEST(region_intrinsic_erased_trampolines) {
  std::size_t pointers = 0;
  const Adjust pointer = [&](SemanticVisitor &semantics, IntrinsicUse &use) {
    for (const SchemeOwner &owner : semantics.regionSchemeOwners())
      if (owner.kind == SchemeOwner::Kind::Class &&
          semantics.model().findClassType(owner.id)->qualifiedName ==
              "std::function_ref") {
        const RegionScheme &scheme = semantics.regionScheme(owner);
        if (scheme.members.size() < 2)
          continue;
        ++pointers;
        use.result = scheme.members[1].type;
      }
  };
  const int failures = withFlow(
      "import std.functional;\n" + owners + "void sample(Other object) {}\n",
      IntrinsicKind::FunctionPointerFromItem,
      [](const IntrinsicFlow &flow, const IntrinsicUse &use) {
        if (flow.incomplete || !flow.conversion)
          return false;
        const RegionType &signature = use.result.arguments.at(0);
        return flow.relations.empty() &&
               flow.conversion->erased ==
                   std::vector<SchemeRegion>{
                       signature.arguments.at(1).regions.at(0)};
      },
      pointer);
  return failures + (pointers == 0);
}

// A typed pointer keeps its slots only as the same type. An untyped address
// supplies none, which is reported rather than taken as "no borrow".
GTI_UNIT_TEST(region_intrinsic_pointer_conversions) {
  const auto convert =
      [&](const std::string &from, const std::string &to,
          const std::function<bool(const IntrinsicFlow &)> &holds) {
        return withFlow("unsafe " + to + " sample(" + from +
                            " object) { return nullptr; }\n" + owners,
                        IntrinsicKind::RawPointerConversion,
                        [&](const IntrinsicFlow &flow, const IntrinsicUse &) {
                          return holds(flow);
                        });
      };
  const auto kept = [](const IntrinsicFlow &flow) {
    return !flow.incomplete && flow.unverified.empty() &&
           flow.relations.size() == 4;
  };
  const auto nothing = [](const IntrinsicFlow &flow) {
    return !flow.incomplete && flow.unverified.empty() &&
           flow.relations.empty();
  };
  return convert("Other*", "Other*", kept) +
         convert("Other*", "const Other*", kept) +
         convert("Other*", "void*", nothing) +
         convert("void*", "Plain*", nothing) +
         convert("void*", "Other*",
                 [](const IntrinsicFlow &flow) {
                   return !flow.incomplete && flow.relations.empty() &&
                          !flow.unverified.empty();
                 }) +
         // The front end allows none of these.
         convert("Plain*", "Other*", [](const IntrinsicFlow &flow) {
           return flow.incomplete.has_value();
         });
}

// "The signature says everything" is a claim about every declaration that has
// no other flow: whatever its result can hold, a parameter supplies.
GTI_UNIT_TEST(region_intrinsic_signatures_show_every_borrow) {
  std::vector<std::string> unsupplied;
  std::vector<std::string> unseen;
  std::size_t declarations = 0;
  FrontendOptions options;
  options.stopAfter = FrontendPhase::Semantics;
  options.inspectSemantics = [&](SemanticVisitor &semantics,
                                 const FrontendResult &) {
    for (int kind = 1; kind < static_cast<int>(IntrinsicKind::Count); ++kind)
      for (const SchemeOwner &owner :
           semantics.intrinsicDeclarations(static_cast<IntrinsicKind>(kind))) {
        const RegionScheme &scheme = semantics.regionScheme(owner);
        const std::string &name =
            semantics.model().findFunction(owner.id)->qualifiedName;
        ++declarations;
        if (scheme.incomplete || !scheme.result) {
          unsupplied.push_back(name + ": incomplete");
          continue;
        }
        std::set<std::string> supplied{"static"};
        std::set<std::string> held;
        const std::function<void(const RegionType &, std::set<std::string> &)>
            visit = [&](const RegionType &type, std::set<std::string> &into) {
              for (const SchemeRegion region : type.regions)
                into.insert(text(region));
              if (type.erased.kind == SemanticType::TypeParameter ||
                  type.erased.kind == SemanticType::TypePack)
                into.insert("T" +
                            std::to_string(type.erased.genericParameterId));
              for (const RegionType &argument : type.arguments)
                visit(argument, into);
            };
        for (const RegionType &parameter : scheme.parameters)
          visit(parameter, supplied);
        visit(*scheme.result, held);
        // A region that several inputs bound is supplied by each of them.
        for (const SchemeOutlives &bound : scheme.declared)
          supplied.insert(text(bound.shorter));
        // One that has to be `static` needs no input to supply it.
        std::set<std::string> lasting{"static"};
        for (const SchemeOutlives &bound : scheme.declared)
          if (bound.shorter == staticSchemeRegion)
            lasting.insert(bound.longer.index() == 0
                               ? text(bound.longer)
                               : "T" +
                                     std::to_string(std::get<1>(bound.longer)));
        supplied.insert(lasting.begin(), lasting.end());
        if (!std::ranges::includes(supplied, held))
          unsupplied.push_back(name);
        // A value that is passed in and shown nowhere else is either dropped
        // before the call ends or kept where nobody can see it.
        for (std::size_t index = 0; index < scheme.parameters.size(); ++index) {
          if (scheme.parameters[index].erased.kind == SemanticType::Reference)
            continue;
          std::set<std::string> given;
          std::set<std::string> shown = held;
          visit(scheme.parameters[index], given);
          for (std::size_t other = 0; other < scheme.parameters.size(); ++other)
            if (other != index)
              visit(scheme.parameters[other], shown);
          shown.insert(lasting.begin(), lasting.end());
          if (!std::ranges::includes(shown, given)) {
            unseen.push_back(name);
            break;
          }
        }
      }
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  static_cast<void>(Frontend(options).analyze(
      std::filesystem::current_path() / "region_intrinsic_flow.gti",
      "import std;\nint main() { return 0; }\n", {root / "prelude.gti"}, {},
      {root}));
  std::ranges::sort(unsupplied);
  unsupplied.erase(std::unique(unsupplied.begin(), unsupplied.end()),
                   unsupplied.end());
  const std::vector<std::string> expected{
      // The flow states what the result holds.
      "gti_internal::allocate_unique_owner",
      // An integer of the enum's own type.
      "gti_internal::enum_underlying_value",
      "gti_internal::function_pointer_from_item", // stated by the flow
      "gti_internal::meta_construct",             // stated by the flow
      "gti_internal::meta_enumerator_value",      // an integer
      "gti_internal::restore_reference",          // stated by the flow
      "gti_internal::restore_reference_mut",      // stated by the flow
      "gti_internal::shared_owner_empty",         // holds no object
      "gti_internal::shared_owner_upcast",        // stated by the flow
      "gti_internal::thread_result_handle_empty", // holds no object
      "gti_internal::unique_owner_upcast",        // stated by the flow
  };
  std::ranges::sort(unseen);
  unseen.erase(std::unique(unseen.begin(), unseen.end()), unseen.end());
  const std::vector<std::string> dropped{
      "gti_internal::allocate_unique_owner",      // stated by the flow
      "gti_internal::async_task_take",            // the task ends in the call
      "gti_internal::constant_construct_text",    // copies the characters
      "gti_internal::enum_underlying_value",      // only a number is read
      "gti_internal::function_pointer_from_item", // stated by the flow
      "gti_internal::macro_dependency",           // read while compiling
      "gti_internal::macro_has_dependency",       // read while compiling
      "gti_internal::macro_read",                 // read while compiling
      "gti_internal::meta_construct",             // stated by the flow
      "gti_internal::object_construct",           // stated by the flow
      "gti_internal::object_construct_owned",     // stated by the flow
      "gti_internal::object_destroy",             // the object ends in the call
      "gti_internal::panic",                      // does not return
      "gti_internal::polymorphic_storage_construct", // stated by the flow
      "gti_internal::shared_owner_upcast",           // stated by the flow
      "gti_internal::source_expression_text",        // the argument is not used
      "gti_internal::source_expression_text_or",     // the argument is not used
      "gti_internal::thread_scope",        // the tasks end in the call
      "gti_internal::unique_owner_upcast", // stated by the flow
      // Macros read the rest while compiling.
      "std::syntax::fail",
      "std::syntax::fail_related",
      "std::syntax::fresh",
      "std::syntax::identifier",
      "std::syntax::keyword",
      "std::syntax::literal",
      "std::syntax::punctuation",
      "std::syntax::string_literal",
  };
  if (declarations > 100 && unsupplied == expected && unseen == dropped)
    return 0;
  std::cerr << declarations << " declarations\n";
  for (const std::string &name : unsupplied)
    std::cerr << "  " << name << '\n';
  std::cerr << "inputs shown nowhere else\n";
  for (const std::string &name : unseen)
    std::cerr << "  " << name << '\n';
  return 1;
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

// Procedural services copy text into evaluation-owned storage. An input's
// lifetime must never supply the text result or be retained by the service.
GTI_UNIT_TEST(region_intrinsic_procedural_text) {
  int failures = 0;
  for (const IntrinsicKind kind :
       {IntrinsicKind::SyntaxText, IntrinsicKind::SyntaxKind,
        IntrinsicKind::SyntaxRawText, IntrinsicKind::SyntaxStringValue,
        IntrinsicKind::MacroPackageName, IntrinsicKind::MacroFileContents,
        IntrinsicKind::MacroFilePath}) {
    failures += withFlow(
        "import std.string_view;\n"
        "std::string_view sample(std::string_view input) { return input; }\n",
        kind, [](const IntrinsicFlow &flow, const IntrinsicUse &use) {
          std::vector<SchemeRegion> results;
          const std::function<void(const RegionType &)> visit =
              [&](const RegionType &type) {
                results.insert(results.end(), type.regions.begin(),
                               type.regions.end());
                for (const auto &argument : type.arguments)
                  visit(argument);
              };
          visit(use.result);
          return !flow.incomplete &&
                 flow.basis == IntrinsicFlow::Basis::Operation &&
                 !flow.declaration && !results.empty() &&
                 std::ranges::all_of(
                     results,
                     [&](SchemeRegion region) {
                       return std::ranges::any_of(
                           flow.relations, [&](const SchemeOutlives &relation) {
                             return relation.longer ==
                                        SchemeOutlives::Term{
                                            staticSchemeRegion} &&
                                    relation.shorter == region;
                           });
                     }) &&
                 flow.relations.size() == results.size();
        });
  }
  failures +=
      withFlow("int sample() { return 0; }\n", IntrinsicKind::SourceLine,
               [](const IntrinsicFlow &flow, const IntrinsicUse &) {
                 return !flow.incomplete &&
                        flow.basis == IntrinsicFlow::Basis::Operation &&
                        flow.relations.empty();
               });
  return failures;
}

// A copied result does not excuse reading an invalidated borrowed input.
GTI_UNIT_TEST(region_intrinsic_procedural_input_read) {
  gti_unit::useEarlierBorrowCheck(
      "the report of the native check beside the earlier one");

  int failures = 0;
  for (const bool invalid : {false, true}) {
    const std::string write = "  text = \"changed\";\n";
    const std::string borrow = "  std::string_view& observed = text;\n";
    const std::string source =
        "import std.syntax;\nimport std.string_view;\n"
        "consteval std::syntax::tokens to_tokens(std::string_view input, "
        "std::syntax::span at) {\n"
        "  mut std::string_view text = input;\n" +
        (invalid ? borrow + write : write + borrow) +
        "  return std::syntax::literal(observed, at);\n}\n"
        "int main() { return 0; }\n";
    const auto root = std::filesystem::path(__FILE__)
                          .parent_path()
                          .parent_path()
                          .parent_path() /
                      "stdlib";
    bool checked = false;
    FrontendOptions options;
    options.inspectMir = [&](RegionSchemeProvider &schemes,
                             const HirProgram &hir, const MirProgram &mir) {
      const auto report = checkRegions(hir, mir, schemes);
      for (const auto &body : report.bodies) {
        if (body.name != "to_tokens")
          continue;
        checked = body.verdict ==
                  (invalid ? RegionVerdict::Rejected : RegionVerdict::Accepted);
        if (invalid)
          checked = checked &&
                    std::ranges::any_of(
                        body.errors, [](const RegionCheckError &error) {
                          return error.kind == "written-while-borrowed" &&
                                 error.source && error.borrow &&
                                 error.source->line == 6 &&
                                 error.borrow->line == 5 &&
                                 error.source->source == error.borrow->source;
                        });
      }
    };
    const auto result = Frontend(options).analyze(
        "procedural_read.gti", source, {root / "prelude.gti"}, {}, {root});
    if (!gti_test::accepted(result) || !checked) {
      std::cerr << "procedural input read " << invalid << " was not proved\n";
      ++failures;
    }
  }
  return failures;
}
