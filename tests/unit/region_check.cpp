// The RFC 0021 borrow check on GTI programs. Each function's verdict is the
// new check's own; today's checker may disagree with it.
#include "gti/region_check.h"
#include "../../src/compiler/region_binder_contents.h"
#include "../../src/compiler/regions/body.h"
#include "../../src/compiler/regions/override.h"
#include "../../src/compiler/regions/types.h"
#include "gti/frontend.h"
#include "gti/mir_effects.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace lang;

struct Expected {
  std::string_view function;
  RegionVerdict verdict;
  // Part of the first error.
  std::string_view error = {};
  std::optional<std::set<std::pair<std::size_t, std::size_t>>> required = {};
};
constexpr RegionVerdict accepted = RegionVerdict::Accepted;
constexpr RegionVerdict rejected = RegionVerdict::Rejected;
constexpr RegionVerdict unsupported = RegionVerdict::Unsupported;

// Changes the MIR before the check, for what today's compiler never makes.
using Edit = std::function<void(const HirProgram &, MirProgram &)>;

// Make missing analysis information explicit in tests of caller doubt. A
// language feature becoming supported must not turn that control into success.
Edit incompleteFunctions(std::set<std::string> names) {
  return [names = std::move(names)](const HirProgram &hir, MirProgram &mir) {
    std::set<std::string> found;
    auto &incomplete =
        const_cast<std::vector<MirBodyAddress> &>(mir.incompleteBodies());
    for (const auto &function : hir.functionInstances()) {
      if (!function.source)
        continue;
      std::string name = function.source->name().lexeme;
      if (function.source->operatorName())
        name = operatorSourceSpelling(function.source->operatorName()->kind);
      if (function.owner) {
        const auto owner = std::ranges::find(
            hir.classInstances(), *function.owner, &HirClassInstance::id);
        if (owner != hir.classInstances().end() && owner->source)
          name = owner->source->name().lexeme + "::" + name;
      }
      if (names.contains(name)) {
        incomplete.push_back(
            {.kind = MirBodyKind::Function, .owner = function.id});
        found.insert(name);
      }
    }
    if (found != names)
      throw std::runtime_error(
          "incomplete-body fixture did not select its targets");
  };
}

void remove(MirProgram &program, MirInstructionKind kind) {
  for (const MirFunctionInstance &function : program.functionInstances())
    for (const MirBlock &block : function.body.blocks)
      for (const MirInstruction &instruction : block.instructions)
        if (instruction.kind == kind)
          const_cast<MirInstruction &>(instruction).tombstone = true;
}

// `library` takes the place of `libraryFile`, for code that only the standard
// library can contain.
int check(std::string_view what, const std::string &source,
          const std::vector<Expected> &expected, const Edit &edit = {},
          const std::string &library = {}, bool pastRefusals = false,
          const char *libraryFile = "std/array.gti") {
  RegionCheckReport report;
  FrontendOptions options;
  if (std::string_view(libraryFile) == "std/mutex.gti" ||
      source.find("import std.thread;") != std::string::npos) {
    options.target = TargetInfo::host();
    options.target.executionProfile = ExecutionProfile::Concurrent;
    options.target.runtimeCapabilities.threads = true;
  }
  // The program is one that the compiler refuses today for the same reason.
  if (pastRefusals)
    options.overlook = [](const Diagnostic &error) {
      return error.code == "GTI-S2127" || error.code == "GTI-S2017" ||
             error.code == "GTI-S2045" ||
             (error.code == "GTI-S2022" &&
              error.message.starts_with("A consuming reference result"));
    };
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    if (!edit) {
      report = checkRegions(hir, mir, schemes);
      return;
    }
    MirProgram changed = mir;
    edit(hir, changed);
    report = checkRegions(hir, changed, schemes);
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  std::unordered_map<std::string, std::string> overlay;
  if (!library.empty())
    overlay.emplace(
        std::filesystem::weakly_canonical(root / libraryFile).string(),
        library);
  const FrontendResult result = Frontend(options).analyze(
      std::filesystem::current_path() / "regions.gti", source,
      {root / "prelude.gti"}, overlay, {root});
  int failures = 0;
  const auto fail = [&](std::string_view function, std::string_view why) {
    std::cerr << what << ": " << function << ": " << why << '\n';
    ++failures;
  };
  if (report.bodies.empty()) {
    fail("the program", "has no MIR");
    for (const Diagnostic &diagnostic : result.diagnostics)
      std::cerr << "  " << diagnostic.message << '\n';
    return failures;
  }
  // Whatever was expected, the verifier has to agree with the solver.
  if (const std::string wrong = regionInternalErrors(report); !wrong.empty())
    fail("the check", wrong);
  // A user sees the two places and nothing else.
  for (const RegionBodyReport &body : report.bodies)
    if (body.verdict == rejected)
      for (const RegionCheckError &error : body.errors)
        if (!error.source || error.source->line == 0 || !error.borrow ||
            error.borrow->line == 0)
          fail(body.name, "an error without both places: " + error.message);
  for (const Expected &one : expected) {
    bool found = false;
    for (const RegionBodyReport &body : report.bodies) {
      if (body.name != one.function)
        continue;
      found = true;
      if (body.verdict != one.verdict) {
        fail(one.function, "unexpected verdict");
        std::cerr << formatRegionReport({{body}}, true);
      } else if (one.required &&
                 (one.required->size() != body.inferred.size() ||
                  *one.required !=
                      std::set(body.inferred.begin(), body.inferred.end()))) {
        fail(one.function, "unexpected caller lifetime requirements");
      } else if (!one.error.empty()) {
        // An unsupported body has reasons and no errors.
        std::string all;
        for (const auto &[reason, count] : body.unsupported)
          all += reason + "; ";
        const std::string &text = one.verdict == RegionVerdict::Unsupported
                                      ? all
                                      : body.errors.front().message;
        if (text.find(one.error) == std::string::npos)
          fail(one.function, text);
      }
    }
    if (!found)
      fail(one.function, "was not checked");
  }
  return failures;
}

MirBody &bodyOf(const HirProgram &hir, MirProgram &mir, std::string_view name) {
  for (const HirFunctionInstance &function : hir.functionInstances())
    if (function.source && function.source->name().lexeme == name)
      return const_cast<MirBody &>(
          *findMirBody(mir, {MirBodyKind::Function, function.id}));
  for (const HirConstructorInstance &constructor : hir.constructorInstances())
    if (constructor.source &&
        std::string(constructor.source->name().lexeme) + "::constructor" ==
            name)
      return const_cast<MirBody &>(
          *findMirBody(mir, {MirBodyKind::Constructor, constructor.id}));
  throw std::runtime_error("no such function");
}

const std::string classes = R"(
class View<lifetime a> {
  int&<a> value;
public:
  View(int&<a> value) : value(value) {}
  int get() { return this.value; }
};
class Box<T> {
  mut T item;
public:
  Box(T item) : item(item) {}
  void set(T next) mut { this.item = next; }
  T get() { return this.item; }
};
)";
} // namespace

// LC-2, LC-3: every type constructor keeps the lifetimes inside it.
GTI_UNIT_TEST(region_check_values) {
  return check("values", classes + R"(
enum class Slot<T> { none, some(T value) };
void same<lifetime a>(mut Box<View<a>>& to, mut Box<View<a>>& from) {
  to.set(from.get());
}
void mixed<lifetime a, lifetime b>(mut Box<View<a>>& to,
                                   mut Box<View<b>>& from) {
  to.set(from.get());
}
void local<lifetime a>(mut Box<View<a>>& to) {
  int here = 3;
  to.set(View<_>(here));
}
Slot<T> wrap<T>(T value) { return Slot<T>::some(value); }
void payload<lifetime a>(mut Box<Slot<View<a>>>& to, View<a> given) {
  to.set(wrap(given));
}
void localPayload<lifetime a>(mut Box<Slot<View<a>>>& to) {
  int here = 3;
  to.set(wrap(View<_>(here)));
}
int main() { return 0; }
)",
               {{"same", accepted},
                {"mixed", rejected, "must outlive"},
                {"local", rejected, "conflicts with a borrow"},
                {"payload", accepted},
                {"localPayload", rejected, "conflicts with a borrow"}}) != 0;
}

// LC-5: a borrow is live on the paths that still need it, from where it was
// made.
GTI_UNIT_TEST(region_check_control_flow) {
  return check("control flow", classes + R"(
int after(mut int& x) {
  View<_> seen{x};
  int first = seen.get();
  x = 2;
  return first;
}
int before(mut int& x) {
  View<_> seen{x};
  x = 2;
  return seen.get();
}
int onePath(mut int& x, bool early) {
  View<_> seen{x};
  if (early) { return seen.get(); }
  x = 2;
  return x;
}
int loop(mut int& x, int& start) {
  mut View<_> seen{start};
  mut int i = 0;
  while (i < 2) {
    x = i;
    i = i + 1 + seen.get();
    seen = View<_>(x);
  }
  return i;
}
int restarted(mut int& x, int& start) {
  mut View<_> seen{start};
  mut int i = 0;
  while (i < 2) {
    seen = View<_>(x);
    i = i + seen.get();
    seen = View<_>(start);
    x = 1;
  }
  return i + seen.get();
}
int main() {
  mut int x = 1; int y = 1;
  return after(x) + before(x) + onePath(x, true) + loop(x, y) + restarted(x, y);
}
)",
               {{"after", accepted},
                {"before", rejected, "conflicts with a borrow"},
                {"onePath", accepted},
                {"loop", rejected, "conflicts with a borrow"},
                {"restarted", accepted}}) != 0;
}

// LC-7: a store between unwritten lifetimes becomes the callers' duty, and a
// written lifetime gets nothing.
GTI_UNIT_TEST(region_check_inferred_relations) {
  return check("stores through parameters", classes + R"(
void put(mut Box<View<_>>& box, View<_> next) { box.set(next); }
void twice(mut Box<View<_>>& box, View<_> next, int depth) {
  if (depth > 0) { twice(box, next, depth - 1); return; }
  put(box, next);
}
void written<lifetime a, lifetime b>(mut Box<View<a>>& box, View<b> next) {
  box.set(next);
}
int alive() {
  int x = 1; int y = 2;
  mut Box<View<_>> box{View<_>(x)};
  put(box, View<_>(y));
  return box.get().get();
}
int changed() {
  int x = 1; mut int y = 2;
  mut Box<View<_>> box{View<_>(x)};
  put(box, View<_>(y));
  y = 3;
  return box.get().get();
}
int throughRecursion() {
  int x = 1; mut int y = 2;
  mut Box<View<_>> box{View<_>(x)};
  twice(box, View<_>(y), 3);
  y = 3;
  return box.get().get();
}
int unrelated() {
  int x = 1; mut int y = 2;
  mut Box<View<_>> box{View<_>(x)};
  int seen = View<_>(y).get();
  y = 3;
  return box.get().get() + seen;
}
int main() {
  int x = 1;
  mut Box<View<_>> box{View<_>(x)};
  written(box, View<_>(x));
  return alive() + changed() + throughRecursion() + unrelated();
}
)",
               {{"put", accepted},
                {"twice", accepted},
                {"written", rejected, "must outlive"},
                {"alive", accepted},
                {"changed", rejected, "conflicts with a borrow"},
                {"throughRecursion", rejected, "conflicts with a borrow"},
                {"unrelated", accepted},
                {"main", accepted}}) != 0;
}

// LC-8: only a destructor that may look at a borrow needs it.
GTI_UNIT_TEST(region_check_destructors) {
  return check("destructors", classes + R"(
class Peek<lifetime a> {
  int&<a> value;
public:
  Peek(int&<a> value) : value(value) {}
  ~Peek() { int last = this.value; }
};
int looks() {
  mut int x = 1;
  Peek<_> peek{x};
  x = 2;
  return 0;
}
int silent() {
  mut int x = 1;
  View<_> view{x};
  x = 2;
  return 0;
}
int order() {
  int x = 1;
  Peek<_> peek{x};
  return 0;
}
int wrongOrder(int& start) {
  mut View<_> view{start};
  int x = 1;
  view = View<_>(x);
  Peek<_> peek{x};
  return 0;
}
int main() { int x = 1; return looks() + silent() + order() + wrongOrder(x); }
)",
               {{"looks", rejected, "conflicts with a borrow"},
                {"silent", accepted},
                {"order", accepted},
                {"wrongOrder", accepted}}) != 0;
}

// Places and access kinds: disjoint parts, reborrows and two-phase borrows.
GTI_UNIT_TEST(region_check_places) {
  return check("places", R"(
class Pair {
public:
  mut int left = 1;
  mut int right = 2;
  Pair() = default;
  void add(int more) mut { this.left = this.left + more; }
  int sum() { return this.left + this.right; }
};
int parts(mut Pair& pair) {
  mut int& left = pair.left;
  pair.right = 5;
  left = 6;
  return pair.right;
}
int same(mut Pair& pair) {
  mut int& left = pair.left;
  pair.left = 5;
  left = 6;
  return pair.right;
}
int whole(mut Pair& pair) {
  mut int& left = pair.left;
  int total = pair.sum();
  left = 6;
  return total;
}
int again(mut Pair& pair) {
  mut Pair& inner = pair;
  inner.left = 3;
  pair.left = 4;
  return pair.left;
}
void twoPhase(mut Pair& pair) { pair.add(pair.sum()); }
int main() {
  mut Pair pair{};
  twoPhase(pair);
  return parts(pair) + same(pair) + whole(pair) + again(pair);
}
)",
               {{"parts", accepted},
                {"same", rejected, "conflicts with a borrow"},
                {"whole", rejected, "conflicts with a borrow"},
                {"again", accepted},
                {"twoPhase", accepted}}) != 0;
}

// Puts the start of a mutable borrow where no path reaches it.
void startsNowhere(MirBody &body, MirInstruction activation) {
  activation.tombstone = false;
  activation.id = 0;
  for (const MirBlock &block : body.blocks)
    for (const MirInstruction &one : block.instructions)
      activation.id = std::max(activation.id, one.id);
  ++activation.id;
  MirBlock block{.id = body.blocks.size() + 1};
  block.instructions.push_back(std::move(activation));
  body.blocks.push_back(std::move(block));
}

// Change one MIR fact at a time after ordinary lowering. Check the original
// program and an unmodified sibling in the same edited MIR.
GTI_UNIT_TEST(region_check_unactivated_assignment) {
  const std::string source = R"(
class Line {
  mut int cells[2] = {1, 2};
public:
  Line() = default;
  mut int& operator[](int i) mut { return this.cells[i]; }
  int& operator[](int i) { return this.cells[i]; }
};
void replace(mut Line& row) { row[0] = row[1]; }
void other(mut Line& row) { row[0] = row[1]; }
int main() { return 0; }
)";
  int edits = 0;
  const int normal = check("indexed assignment", source,
                           {{"replace", accepted}, {"other", accepted}});
  const auto lose = [&](bool elsewhere) -> Edit {
    return [&edits, elsewhere](const HirProgram &hir, MirProgram &mir) {
      auto &body = bodyOf(hir, mir, "replace");
      std::vector<MirInstruction> lost;
      for (auto &block : body.blocks)
        for (auto &op : block.instructions)
          if (op.kind == MirInstructionKind::ActivateBorrow && !op.tombstone) {
            lost.push_back(op);
            op.tombstone = true;
            ++edits;
          }
      if (elsewhere)
        for (const MirInstruction &op : lost)
          startsNowhere(body, op);
    };
  };
  const int damaged =
      check("an activation that nothing reaches", source,
            {{"replace", unsupported,
              "a mutable borrow that is used and never starts"},
             {"other", accepted}},
            lose(true)) +
      // Without one the borrow is an ordinary one and starts where it is made.
      check("no activation", source,
            {{"replace", rejected, "a borrow"}, {"other", accepted}},
            lose(false));
  return normal + damaged + (edits != 2);
}

GTI_UNIT_TEST(region_check_detached_capture) {
  const std::string source = R"(
int read() { mut int x = 0; int& y = x; return y; }
int other() { mut int x = 0; int& y = x; return y; }
int main() { return 0; }
)";
  int edits = 0;
  const int normal =
      check("ordinary read", source, {{"read", accepted}, {"other", accepted}});
  const int damaged = check(
      "lost closure", source,
      {{"read", unsupported, "a captured variable apart from its closure"},
       {"other", accepted}},
      [&](const HirProgram &hir, MirProgram &mir) {
        auto &body = bodyOf(hir, mir, "read");
        for (auto &block : body.blocks)
          for (auto &op : block.instructions) {
            if (op.tombstone || op.kind != MirInstructionKind::Initialize ||
                !op.destination || op.operands.size() != 1 ||
                op.operands.front().kind != MirOperandKind::Loan)
              continue;
            const auto *loan = body.findLoan(op.operands.front().loan);
            auto *place =
                const_cast<MirPlace *>(body.findPlace(*op.destination));
            if (loan && !loan->entry && place && place->capture == 0 &&
                place->root == MirPlaceRootKind::Binding &&
                place->projections.empty() &&
                place->type.kind == SemanticType::Kind::Reference) {
              place->capture = 1;
              ++edits;
            }
          }
      });
  return normal + damaged + (edits != 1);
}

GTI_UNIT_TEST(region_check_kept_access) {
  const std::string source = R"(
int read() { mut int x = 0; int& y = x; int& z = x; return y + z; }
int other() { mut int x = 0; int& y = x; int& z = x; return y + z; }
int main() { return 0; }
)";
  int edits = 0;
  const int normal = check("ordinary shared reads", source,
                           {{"read", accepted}, {"other", accepted}});
  // Give the first operand exclusive access. The reference that retains
  // it only allows reads. The second read must still be possible.
  const int changed = check(
      "access of a kept reference", source,
      {{"read", accepted}, {"other", accepted}},
      [&](const HirProgram &hir, MirProgram &mir) {
        auto &body = bodyOf(hir, mir, "read");
        for (auto &block : body.blocks)
          for (auto &op : block.instructions) {
            if (op.tombstone || op.kind != MirInstructionKind::Initialize ||
                !op.destination || op.operands.size() != 1)
              continue;
            const auto *place = body.findPlace(*op.destination);
            auto &operand = op.operands.front();
            const auto *loan = operand.kind == MirOperandKind::Loan
                                   ? body.findLoan(operand.loan)
                                   : nullptr;
            if (loan && !loan->entry && place &&
                place->root == MirPlaceRootKind::Binding &&
                place->projections.empty() &&
                place->type.kind == SemanticType::Kind::Reference &&
                place->type.referenceAccess == AccessMode::ReadOnly &&
                operand.place && !edits) {
              operand.kind = MirOperandKind::BorrowWrite;
              operand.loan = 0;
              ++edits;
            }
          }
      });
  return normal + changed + (edits != 1);
}

GTI_UNIT_TEST(region_check_consumed_end) {
  const std::string source = R"(
import std.utility;
struct Box { mut int value; Box(int v) : value(v) {} };
class Loud<lifetime o> {
  mut Box&<o> direct;
public:
  Loud(mut Box&<o> direct) : direct(direct) {}
  ~Loud() { this.direct.value = 99; }
  int take() && { return this.direct.value; }
};
int read() { mut Box box{1}; mut Loud<_> held{box}; return std::move(held).take(); }
int other() { mut Box box{1}; mut Loud<_> held{box}; return std::move(held).take(); }
int main() { return 0; }
)";
  int edits = 0;
  const int normal = check("ordinary consumption", source,
                           {{"read", accepted}, {"other", accepted}});
  const int damaged =
      check("lost consumer drop", source,
            {{"read", unsupported, "a consumed object whose end is not known"},
             {"other", accepted}},
            [&](const HirProgram &hir, MirProgram &mir) {
              auto &body = bodyOf(hir, mir, "read");
              for (auto &block : body.blocks)
                for (auto &op : block.instructions)
                  if (op.kind == MirInstructionKind::Drop && op.destination &&
                      !op.tombstone && body.findPlace(*op.destination) &&
                      body.findPlace(*op.destination)->root ==
                          MirPlaceRootKind::Value) {
                    op.tombstone = true;
                    ++edits;
                  }
            });
  return normal + damaged + (edits != 1);
}
// A copied, normally lowered MIR class is marked alternative-bearing. This
// reaches receiver and consuming-reference forms that today's frontend does
// not permit in unions. Layout bytes are irrelevant to these region rules.
// Only the direct region checker sees the copy; no damaged GTI is executed.
int alternative(const HirProgram &hir, MirProgram &mir, std::string_view name) {
  int edits = 0;
  for (const auto &owner : hir.classInstances())
    if (owner.source && owner.source->name().lexeme == name) {
      auto found = mir.findClassByType(owner.type);
      if (found != mir.classInstances().end() && !found->unionLayout) {
        const_cast<MirClassInstance &>(*found).unionLayout = MirUnionLayout{};
        ++edits;
      }
    }
  return edits;
}

// Two fields of a struct are apart, two members of a union are not. A field
// that the object's class does not have is no place at all.
GTI_UNIT_TEST(region_check_forged_union_members) {
  const std::string source = R"(
union Number { mut int whole; mut uint32_t bits; };
struct Pair { mut int whole = 0; mut uint32_t bits = 0u32; Pair() = default; };
struct Low { mut int first = 0; Low() = default; };
struct High : public Low { mut int second = 0; High() = default; };
int keep(mut Pair& pair) { int& whole = pair.whole; pair.bits = 2u32; return whole; }
int inherited(mut High& high) { int& first = high.first; high.second = 2; return first; }
int main() { Number number{}; mut Pair pair{}; mut High high{}; return keep(pair) + inherited(high); }
)";
  std::size_t replaced = 0;
  const Edit members = [&](const HirProgram &hir, MirProgram &mir) {
    const auto fields = [&](std::string_view name) {
      for (const auto &owner : hir.classInstances())
        if (owner.source && owner.source->name().lexeme == name)
          return mir.findClassByType(owner.type)->declaredFields;
      throw std::runtime_error("the fixture lost a type");
    };
    const auto to = fields("Number");
    for (const auto &[body, from] :
         {std::pair{"keep", fields("Pair")}, {"inherited", fields("High")}})
      for (MirPlace &place : bodyOf(hir, mir, body).places)
        for (auto &part : place.projections)
          if (part.kind == MirProjectionKind::Field &&
              part.field == from.back().symbol) {
            part.field = to.back().symbol;
            ++replaced;
          }
  };
  int edits = 0;
  const int failures =
      check("fields of a struct", source,
            {{"keep", accepted}, {"inherited", accepted}}) +
      check("the struct as a union", source,
            {{"keep", rejected}, {"inherited", accepted}},
            [&](const HirProgram &hir, MirProgram &mir) {
              edits = alternative(hir, mir, "Pair");
            }) +
      check(
          "members of another type", source,
          {{"keep", unsupported, "a field that its class does not have"},
           {"inherited", unsupported, "a field that its class does not have"}},
          members);
  return failures + (edits != 1) + (replaced < 2);
}

GTI_UNIT_TEST(region_check_alternative_receiver) {
  const std::string source = R"(
class Item { public: mut int value = 0; Item() = default;
  void operator+=(int n) mut { this.value += n; }
};
class Alternative { public: mut Item item; Alternative() = default; };
class Ordinary { public: mut Item item; Ordinary() = default; };
int alter(mut Alternative& x) { x.item.value = 1; return 2; }
int alterOther(mut Ordinary& x) { x.item.value = 1; return 2; }
void changed(mut Alternative& x) { x.item += alter(x); }
void sibling(mut Ordinary& x) { x.item += alterOther(x); }
int main() { return 0; }
)";
  int edits = 0;
  int normal = check("ordinary receiver", source,
                     {{"changed", accepted}, {"sibling", accepted}});
  int altered = check("alternative receiver", source,
                      {{"changed", rejected, "first use of a mutable borrow"},
                       {"sibling", accepted}},
                      [&](const HirProgram &hir, MirProgram &mir) {
                        edits = alternative(hir, mir, "Alternative");
                      });
  return normal + altered + (edits != 1);
}

GTI_UNIT_TEST(region_check_alternative_consumption) {
  const std::string source = R"(
struct Box { mut int value; Box(int v) : value(v) {} };
class Alternative<lifetime a> {
  mut Box&<a> held;
public:
  Alternative(mut Box&<a> held) : held(held) {}
  int&<a> take() && { return this.held.value; }
};
class Ordinary<lifetime a> {
  mut Box&<a> held;
public:
  Ordinary(mut Box&<a> held) : held(held) {}
  int&<a> take() && { return this.held.value; }
};
int main() { return 0; }
)";
  int edits = 0;
  int normal =
      check("ordinary consumed field", source,
            {{"Alternative::take", accepted}, {"Ordinary::take", accepted}});
  int altered =
      check("alternative consumed field", source,
            {{"Alternative::take", rejected, "signature does not say so"},
             {"Ordinary::take", accepted}},
            [&](const HirProgram &hir, MirProgram &mir) {
              edits = alternative(hir, mir, "Alternative");
            });
  return normal + altered + (edits != 1);
}
// These two rules affect the generated graph even when the first receiver
// loan or an earlier conflict leaves the final verdict unchanged.
int checkLoanGraph(
    std::string_view name,
    const std::function<bool(const MirBody &, const regions::GeneratedBody &)>
        &matches) {
  int seen = 0;
  bool matched = false;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    regions::TypeTable types(mir, schemes);
    for (const auto &f : hir.functionInstances()) {
      if (!f.source || f.source->name().lexeme != name)
        continue;
      ++seen;
      const auto writes = regions::findWrites(
          f.body, {SchemeOwner::Kind::Function, f.declaration}, hir, schemes);
      const auto generated =
          regions::generateBody(hir, mir, types, {MirBodyKind::Function, f.id},
                                {}, {}, &f.body, writes);
      const auto *body = findMirBody(mir, {MirBodyKind::Function, f.id});
      matched = body && generated.unsupported.empty() &&
                generated.problem.loans.size() == generated.loans.size() &&
                matches(*body, generated);
    }
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "regions.gti", R"(
class Item {
public:
  mut int n = 1;
  Item() = default;
  int operator+(int other) { return this.n + other; }
};
class Hold<lifetime a> {
public:
  mut Item&<a> ref;
  mut int other = 0;
  Hold(mut Item&<a> ref) : ref(ref) {}
};
int choice(mut Hold& h, bool b) { return h.ref + (b ? 1 : 2); }
int keep() {
  mut Item x{};
  Hold<_> h{x};
  Hold& held = h;
  return held.other;
}
int main() { return 0; }
)",
      {root / "prelude.gti"}, {}, {root});
  if (seen == 1 && matched && result.diagnostics.empty())
    return 0;
  for (const auto &d : result.diagnostics)
    std::cerr << d.message << '\n';
  std::cerr << "wrong loan graph for " << name << '\n';
  return 1;
}

// Each function in this fixture has one instruction of the requested kind.
const MirInstruction *uniqueOrigin(const MirBody &mir,
                                   MirInstructionKind kind) {
  const MirInstruction *found = nullptr;
  for (const auto &block : mir.blocks)
    for (const auto &op : block.instructions)
      if (!op.tombstone && op.kind == kind) {
        if (found)
          return nullptr;
        found = &op;
      }
  return found;
}

GTI_UNIT_TEST(region_check_storage_identity) {
  // Defining h changes the reference it holds. It cannot retire a loan
  // of h itself.
  return checkLoanGraph(
      "keep", [](const MirBody &mir, const regions::GeneratedBody &body) {
        const auto *op = uniqueOrigin(mir, MirInstructionKind::Borrow);
        if (!op || op->operands.size() != 1)
          return false;
        const auto *source = mir.findPlace(op->operands.front().place);
        if (!source || source->root != MirPlaceRootKind::Binding ||
            source->type.kind != SemanticType::Kind::Class ||
            !source->projections.empty())
          return false;
        const auto &p = body.problem;
        int found = 0;
        for (std::size_t i = 0; i < p.loans.size(); ++i) {
          if (body.loans[i] != op->id)
            continue;
          const auto &loan = p.loans[i];
          if (!loan.local || loan.exclusive || !loan.place.projections.empty())
            return false;
          for (const auto &retired : p.retired)
            if (retired.first == i)
              return false;
          ++found;
        }
        return found == 1;
      });
}

GTI_UNIT_TEST(region_check_receiver_per_arm) {
  return checkLoanGraph(
      "choice", [](const MirBody &mir, const regions::GeneratedBody &body) {
        const auto *op = uniqueOrigin(mir, MirInstructionKind::Call);
        if (!op || !op->receiver)
          return false;
        const auto *place = mir.findPlace(op->receiver->place);
        if (!place || place->projections.size() != 3 ||
            place->projections[1].kind != MirProjectionKind::Field)
          return false;
        const auto &p = body.problem;
        const auto &entry = p.blocks.at(p.entry);
        if (entry.successors.size() != 2 ||
            entry.successors.front() == entry.successors.back())
          return false;
        const auto in = [&](std::size_t i, const regions::Block &block) {
          const auto &loan = p.loans[i];
          return body.loans[i] == op->id && !loan.exclusive &&
                 block.first <= loan.issued && loan.issued <= block.last;
        };
        using Kind = regions::Projection::Kind;
        const std::vector<regions::Projection> path{
            {Kind::MutableReference},
            regions::fieldPart(place->projections[1].field),
            {Kind::MutableReference}};
        for (std::size_t i = 0; i < p.loans.size(); ++i) {
          const auto &initial = p.loans[i].place;
          if (!in(i, entry) || initial.projections != path)
            continue;
          for (const auto successor : entry.successors) {
            bool found = false;
            for (std::size_t j = 0; j < p.loans.size(); ++j)
              if (in(j, p.blocks.at(successor)) && p.loans[j].place == initial)
                found = true;
            if (!found)
              return false;
          }
          for (const auto &retired : p.retired)
            if (retired.first == i && retired.second == entry.first)
              return true;
        }
        return false;
      });
}

// Borrows that one statement makes and uses later: the reference to a row of
// an assigned element, and the iterator of a range loop.
GTI_UNIT_TEST(region_check_later_uses) {
  return check("later uses", R"(
import std.vector;
class Line {
  mut int cells[2] = {1, 2};
public:
  Line() = default;
  mut int& operator[](int i) mut { return this.cells[i]; }
  int& operator[](int i) { return this.cells[i]; }
};
class Grid {
  mut Line lines[2] = {Line(), Line()};
public:
  Grid() = default;
  mut Line& operator[](int i) mut { return this.lines[i]; }
  Line& operator[](int i) { return this.lines[i]; }
  void clear() mut { this.lines[0][0] = 0; }
};
int cleared(mut Grid& grid) { grid.clear(); return 1; }
void nested(mut Grid& grid) { grid[0][1] = grid[1][0]; }
void changes(mut Grid& grid) { grid[0][1] = cleared(grid); }
void each(mut std::vector<int>& values) {
  for (mut int& value : values) { value = value + 1; }
}
void grows(mut std::vector<int>& values) {
  for (mut int& value : values) { values.push_back(value); }
}
int array(mut int& x) {
  mut int cells[2] = {1, 2};
  for (mut int& cell : cells) { cell = x; }
  return cells[0];
}
int arrayChanged() {
  mut int cells[2] = {1, 2};
  for (mut int& cell : cells) { cells[0] = 3; cell = 4; }
  return cells[0];
}
int main() {
  mut int x = 1;
  x = arrayChanged();
  int seen = array(x);
  mut Grid grid{};
  nested(grid);
  changes(grid);
  mut std::vector<int> values{};
  each(values);
  grows(values);
  return 0;
}
)",
               {{"nested", accepted},
                {"changes", rejected, "conflicts with a borrow"},
                {"each", accepted},
                {"grows", rejected, "conflicts with a borrow"},
                {"array", accepted},
                {"arrayChanged", rejected, "conflicts with a borrow"}}) != 0;
}

// The type arguments of the instance decide what a signature's types are, in
// a pack and in a specialization too. A constructor's object is an input.
GTI_UNIT_TEST(region_check_instances) {
  return check("instances", classes + R"(
class Pick<T, K> {
  T item;
public:
  Pick(T item) : item(item) {}
  T get() { return this.item; }
};
class Pick<void, K> {
public:
  Pick() = default;
  int get() { return 0; }
};
class Hold<T, K> {
  T item;
public:
  Hold(T item) : item(item) {}
};
class Hold<T&, K> {
  T& item;
public:
  Hold(T& item) : item(item) {}
  T& value() { return this.item; }
};
int held() {
  int x = 1;
  Hold<int&, int> hold{x};
  return hold.value();
}
int changed() {
  mut int x = 1;
  Hold<int&, int> hold{x};
  int& seen = hold.value();
  x = 2;
  return seen;
}
int read<T, K>(Pick<T, K>& pick) { return 1; }
class Lease<lifetime held> {
  View<held> view;
public:
  Lease(View<_> view) : view(view) {}
  int get() { return this.view.get(); }
};
int count<Args...>(Args&... args) { return 1; }
int forward<Args...>(Args&... args) { return count(args...); }
int many() {
  int x = 1;
  View<_> view{x};
  Pick<View<_>, int> pick{view};
  Pick<void, int> none{};
  return forward(x, view, pick) + read(none);
}
int leased() {
  mut int x = 1;
  Lease<_> lease{View<_>(x)};
  x = 2;
  return lease.get();
}
int main() { return many() + leased() + held() + changed(); }
)",
               {{"many", accepted},
                {"forward", accepted},
                {"read", accepted},
                {"Hold::value", accepted},
                {"held", accepted},
                {"changed", rejected, "conflicts with a borrow"},
                {"Lease::constructor", accepted},
                {"leased", rejected, "conflicts with a borrow"}}) != 0;
}

// A reference to an interface keeps what the object behind it borrows, though
// the interface's own type names no lifetime.
GTI_UNIT_TEST(region_check_bases) {
  return check("bases", classes + R"(
interface Shape { int get(); };
class Seen<lifetime a> : public Shape {
  View<a> view;
public:
  Seen(View<a> view) : view(view) {}
  int get() override { return this.view.get(); }
};
int early() {
  mut int x = 1;
  Seen<_> seen{View<_>(x)};
  Shape& shape = seen;
  int got = shape.get();
  x = 2;
  return got;
}
int late() {
  mut int x = 1;
  Seen<_> seen{View<_>(x)};
  Shape& shape = seen;
  x = 2;
  return shape.get();
}
int main() { return early() + late(); }
)",
               {{"early", accepted},
                {"late", rejected, "conflicts with a borrow"}}) != 0;
}

// LC-3: every row of the table relates what enters with what comes out. In
// each pair of functions the first is wrong only through that row.
GTI_UNIT_TEST(region_check_flow_rows) {
  const int joins = check(
      "joins", R"(
import std.string;
bool joined(bool first) {
  std::string y = "b"; mut std::string x = "a";
  std::string_view seen = first ? x.view() : y.view();
  x = std::string("c");
  return seen == "a";
}
bool other(bool first) {
  std::string y = "b"; mut std::string x = "a";
  std::string_view seen = first ? x.view() : y.view();
  bool same = seen == "a";
  x = std::string("c");
  return same;
}
int main() { return joined(true) || other(false) ? 1 : 0; }
)",
      {{"joined", rejected, "conflicts with a borrow"}, {"other", accepted}});
  return joins + check("flow rows", classes + R"(
class Two<lifetime a, lifetime b> {
  mut View<a> one;
  View<b> two;
public:
  Two(View<a> one, View<b> two) : one(one), two(two) {}
  void crossed() mut { this.one = this.two; }
  void straight(View<a> next) mut { this.one = next; }
};
class Middle<lifetime a> {
  int&<a> value;
public:
  Middle(int&<a> value) : value(value) {}
  int middle() { return this.value; }
};
class Outer<lifetime a> : public Middle<a> {
public:
  Outer(int& value) : Middle<a>(value) {}
};
enum class Either { one(View<_> value), none };
View<a> keep<lifetime a>(View<a> view) { return view; }
int initialized() {
  mut int x = 1; View<_> seen{x}; View<_> copy = seen;
  x = 2;
  return copy.get();
}
int assigned() {
  int y = 1; mut int x = 1; mut View<_> copy{y}; View<_> seen{x};
  copy = seen;
  x = 2;
  return copy.get();
}
int called() {
  mut int x = 1; View<_> seen = keep(View<_>(x));
  x = 2;
  return seen.get();
}
View<a> returnedOwn<lifetime a, lifetime b>(View<a> one, View<b> two) {
  return one;
}
int constructed() {
  mut int x = 1; Box<View<_>> box{View<_>(x)};
  x = 2;
  return box.get().get();
}
int based() {
  mut int x = 1; Outer<_> outer{x};
  x = 2;
  return outer.middle();
}
int element() {
  mut int x = 1; int y = 1;
  View<_>[2] all = {View<_>(y), View<_>(x)};
  x = 2;
  return all[0].get();
}
int text() {
  mut int x = 1; int& seen = x; int& same = seen;
  x = 2;
  return same;
}
int used() {
  mut int x = 1; int y = 1;
  View<_> seen{x}; View<_> copy = seen; mut View<_> other{y}; other = seen;
  Box<View<_>> box{keep(copy)}; Outer<_> outer{x};
  View<_>[2] all = {View<_>(y), View<_>(x)};
  int sum = copy.get() + other.get() + box.get().get() + outer.middle() +
            all[1].get();
  x = 2;
  return sum;
}
int main() {
  return initialized() + assigned() + called() + constructed() + based() +
         element() + text() + used();
}
)",
                       {{"Two::crossed", rejected, "must outlive"},
                        {"Two::straight", accepted},
                        {"Outer::constructor", accepted},
                        {"initialized", rejected, "conflicts with a borrow"},
                        {"assigned", rejected, "conflicts with a borrow"},
                        {"called", rejected, "conflicts with a borrow"},
                        {"returnedOwn", accepted},
                        {"constructed", rejected, "conflicts with a borrow"},
                        {"based", rejected, "conflicts with a borrow"},
                        {"element", rejected, "conflicts with a borrow"},
                        {"text", rejected, "conflicts with a borrow"},
                        {"used", accepted}}) !=
         0;
}

// The same for unsafe code: a pointer's slots go where the pointer goes, and
// a construction behind one is a flow by type.
GTI_UNIT_TEST(region_check_raw_flows) {
  return check("raw flows",
               "import std.string;\nimport std.vector;\n" + classes + R"(
class Name<lifetime a> {
  std::string_view<a> text;
public:
  Name(std::string_view<a> text) : text(text) {}
  int size() { return int(this.text.size()); }
};
int constructed() {
  std::string y = "b"; mut std::string x = "a";
  mut std::vector<Name<_>> all{};
  all.emplace_back(x.view());
  x = std::string("c");
  return all[0u64].size();
}
int constructedOwn() {
  std::string y = "b"; mut std::string x = "a";
  mut std::vector<Name<_>> all{};
  all.emplace_back(y.view());
  x = std::string("c");
  return all[0u64].size();
}
int moved() {
  mut int x = 1; int y = 1;
  mut View<_>[2] all = {View<_>(y), View<_>(y)};
  unsafe {
    *(&all[0] + 1) = View<_>(x);
  }
  x = 2;
  return all[1].get();
}
int main() { return constructed() + constructedOwn() + moved(); }
)",
               {{"constructed", rejected, "conflicts with a borrow"},
                {"constructedOwn", accepted},
                {"moved", rejected, "conflicts with a borrow"}}) != 0;
}

// A definition outside its class can swap the names of the method's lifetimes.
// Its callers follow the positions, not the names.
GTI_UNIT_TEST(region_check_renamed_lifetimes) {
  return check("renamed lifetimes", classes + R"(
class Both {
public:
  Both() {}
  int&<m> pick<lifetime m, lifetime n>(int&<m> first, int&<n> second);
  void other<lifetime m, lifetime n>(mut View<m>& to, View<m> same, View<n> from);
  void swapped<lifetime m, lifetime n>(mut View<m>& to, View<m> same, View<n> from);
};
int&<n> Both::pick<lifetime n, lifetime m>(int&<n> first, int&<m> second) {
  return first;
}
void Both::other<lifetime n, lifetime m>(mut View<n>& to, View<n> same, View<m> from) {
  to = from;
}
void Both::swapped<lifetime n, lifetime m>(mut View<n>& to, View<n> same, View<m> from) {
  to = same;
}
int right() {
  mut int one = 1; mut int two = 2; Both both = Both();
  int& kept = both.pick(one, two);
  two = 3;
  return kept;
}
int wrong() {
  mut int one = 1; mut int two = 2; Both both = Both();
  int& kept = both.pick(one, two);
  one = 3;
  return kept;
}
int main() {
  int n = 1; Both both = Both(); mut View<_> to{n};
  both.other(to, View<_>(n), View<_>(n));
  both.swapped(to, View<_>(n), View<_>(n));
  return right() + wrong();
}
)",
               {{"Both::pick", accepted},
                {"Both::other", rejected, "'n' must outlive 'm'"},
                {"Both::swapped", accepted},
                {"right", accepted},
                {"wrong", rejected, "conflicts with a borrow"}});
}

// LC-10: what a callee without a body needs is unknown, not nothing.
GTI_UNIT_TEST(region_check_missing_bodies) {
  return check("missing bodies", classes + R"(
void put(mut View<_>& to, View<_> value);
void putWritten<lifetime a, lifetime b>(mut View<a>&<b> to, View<a> value);
int look(View<_> value);
int lookWritten<lifetime a>(View<a> value);
int count(int value);
int identity(int value) { return value; }
extern "C" { c_int other_count(c_int value); }
int unknown() {
  int y = 1; mut View<_> seen{y};
  { int x = 2; put(seen, View<_>(x)); }
  return seen.get();
}
int written() {
  int y = 1; mut View<_> seen{y};
  { int x = 2; putWritten(seen, View<_>(x)); }
  return seen.get();
}
int writtenOwn() {
  int y = 1; int x = 2; mut View<_> seen{y};
  putWritten(seen, View<_>(x));
  return seen.get();
}
int looked() { int x = 2; return look(View<_>(x)); }
int lookedWritten() { int x = 2; return lookWritten(View<_>(x)); }
int counted() { return count(1); }
int fromBody() { return identity(1); }
int external() { unsafe { return int(other_count(c_int(1))); } }
int conflict() {
  mut int x = 1; View<_> seen{x};
  int first = look(seen);
  x = 2;
  return first + seen.get();
}
class Two<lifetime a, lifetime b> {
  mut View<a> one;
  View<b> two;
public:
  Two(View<a> one, View<b> two) : one(one), two(two) {}
  void crossed() mut { [[discard]] look(this.two); this.one = this.two; }
  void perhaps(View<_> next) mut { [[discard]] look(next); this.one = next; }
};
int both() {
  int n = 1; mut Two two{View<_>(n), View<_>(n)};
  two.crossed(); two.perhaps(View<_>(n));
  return 0;
}
int main() {
  return unknown() + written() + writtenOwn() + looked() + lookedWritten() +
         counted() + fromBody() + external() + conflict() + both();
}
)",
               {{"unknown", unsupported},
                {"written", rejected, "conflicts"},
                // Written lifetimes constrain the call even if nobody has
                // checked that the callee satisfies its declaration.
                {"writtenOwn", unsupported},
                // `look` could keep its argument in a global.
                {"looked", unsupported},
                {"lookedWritten", unsupported},
                {"counted", unsupported},
                {"fromBody", accepted},
                {"external", accepted},
                // No body of `look` could undo these two errors.
                {"conflict", rejected, "conflicts"},
                {"Two::crossed", rejected, "'b' must outlive 'a'"},
                // If `look` keeps `next` in a global, `next` is `static`.
                {"Two::perhaps", unsupported}});
}

// A callee whose own body is not judged leaves its needs open, like one without
// a body. An error of the caller stands if no need could make it right.
GTI_UNIT_TEST(region_check_unjudged_callees) {
  return check("unjudged callees", classes + R"(
class Beside<T, lifetime a> {
public:
  T own; int&<a> other;
  Beside(T own, int&<a> other) : own(own), other(other) {}
};
int only<T, U = Beside<T, static>>(T value) { return 1; }
int look(View<_> value) { return only(1) + value.get(); }
void take<T>(T value) {}
int fixed<lifetime a>(View<a> value) { return only(1) + value.get(); }
int conflict() {
  mut int x = 1; View<_> seen{x};
  int first = look(seen);
  x = 2;
  return first + seen.get();
}
int fine() { int x = 1; return look(View<_>(x)); }
class Two<lifetime a, lifetime b> {
  mut View<a> one;
  View<b> two;
public:
  Two(View<a> one, View<b> two) : one(one), two(two) {}
  void crossed() mut { [[discard]] look(this.two); this.one = this.two; }
  void perhaps(View<_> next) mut { [[discard]] look(next); this.one = next; }
  void both(View<_> next) mut {
    [[discard]] look(next); this.one = next; this.one = this.two;
  }
  void judged(View<_> next) mut { [[discard]] fixed(next); this.one = next; }
  void written(View<_> next) mut { take<View<static>>(next); this.one = next; }
};
int main() {
  int n = 1; mut Two two{View<_>(n), View<_>(n)};
  two.written(View<_>(n));
  two.crossed(); two.perhaps(View<_>(n)); two.both(View<_>(n));
  two.judged(View<_>(n));
  return conflict() + fine();
}
)",
               {{"look", unsupported},
                {"fixed", unsupported},
                {"conflict", rejected, "conflicts"},
                {"fine", unsupported},
                {"Two::crossed", rejected, "'b' must outlive 'a'"},
                // If `look` keeps `next` in a global, `next` is `static`.
                {"Two::perhaps", unsupported},
                {"Two::both", rejected, "'b' must outlive 'a'"},
                // `fixed` writes all that it could need.
                {"Two::judged", rejected, "must outlive 'a'"},
                // The written `static` makes `next` one, and then the store is
                // right. The caller has to provide it.
                {"Two::written", accepted},
                {"main", rejected, "conflicts"}});
}

// LC-7: a global keeps only what is `static`. Where the lifetime of an input
// is not written, its callers have to provide that.
GTI_UNIT_TEST(region_check_stores_in_globals) {
  const std::string text = R"(
import std.string;
import std.string_view;
mut std::string_view kept = "none";
void store(std::string_view text) { kept = text; }
)";
  const int callers = check("callers of a store in a global", text + R"(
struct Label { mut std::string_view text = ""; Label() {} void keep() { kept = this.text; } };
void forward(std::string_view text) { store(text); }
void behind(std::string_view& text) { kept = text; }
int look(std::string_view text) { return int(text.size()); }
void literal() { store("a literal"); forward("another"); std::string_view name = "name"; behind(name); }
void dead() { { std::string s = "text"; store(s.view()); } }
void reset() { std::string s = "text"; store(s.view()); kept = "none"; }
void through() { std::string s = "text"; forward(s.view()); }
void inside() { std::string s = "text"; std::string_view v = s.view(); behind(v); }
void label() { mut Label l{}; l.text = "text"; l.keep(); }
void labelDead() { std::string s = "text"; mut Label l{}; l.text = s.view(); l.keep(); }
void looked() { std::string s = "text"; [[discard]] look(s.view()); }
int main() {
  literal(); dead(); reset(); through(); inside(); label(); labelDead(); looked();
  return 0;
}
)",
                            {{"store", accepted},
                             {"Label::keep", accepted},
                             {"forward", accepted},
                             {"behind", accepted},
                             {"literal", accepted},
                             {"dead", rejected, "conflicts with a borrow"},
                             {"reset", rejected, "conflicts with a borrow"},
                             {"through", rejected, "conflicts with a borrow"},
                             {"inside", rejected, "conflicts with a borrow"},
                             {"label", accepted},
                             {"labelDead", rejected, "conflicts with a borrow"},
                             {"looked", accepted}});
  // What a body needs to be `static` outlives everything. That hides no error
  // about anything else in the body.
  const int unrelated =
      check("other errors beside a store in a global", text + R"(
class Seen<lifetime a> { int&<a> n; public: Seen(int&<a> n) : n(n) {} int get() { return this.n; } };
int conflict(std::string_view text) {
  kept = text;
  mut int x = 1; Seen<_> seen{x};
  x = 2;
  return seen.get();
}
class Two<lifetime a, lifetime b> {
  mut Seen<a> one; Seen<b> two;
public:
  Two(Seen<a> one, Seen<b> two) : one(one), two(two) {}
  void crossed(std::string_view text) mut { kept = text; this.one = this.two; }
  void right(std::string_view text, Seen<a> next) mut { kept = text; this.one = next; }
};
int main() {
  int n = 1;
  mut Two two{Seen<_>(n), Seen<_>(n)};
  two.crossed("a"); two.right("a", Seen<_>(n));
  return conflict("a");
}
)",
            {{"conflict", rejected, "conflicts with a borrow"},
             {"Two::crossed", rejected, "'b' must outlive 'a'"},
             {"Two::right", accepted}});
  const int written = check("a written lifetime stored in a global", text + R"(
void named<lifetime a>(std::string_view<a> text) { kept = text; }
void fixed(std::string_view<static> text) { kept = text; }
std::string_view<static> returned(std::string_view text) { return text; }
std::string_view both(std::string_view text) { kept = text; return text; }
class Base { public: Base() {} virtual void put(std::string_view text) { kept = text; } };
int main() {
  std::string_view v = "v";
  named(v); fixed(v); [[discard]] returned(v); [[discard]] both(v); Base b{}; b.put(v);
  return 0;
}
)",
                            {{"named", rejected, "'a' must outlive static"},
                             {"fixed", accepted},
                             {"returned", rejected, "must outlive static"},
                             {"both", accepted},
                             {"Base::put", rejected, "must outlive static"}});
  // An object behind a base or interface is all that a caller sees.
  const int dispatched =
      check("dispatched stores in a global", text + R"(
interface Sink { void put(std::string_view text) mut; void keep(std::string_view<static> text) mut; };
class Hidden : public Sink {
public:
  Hidden() = default;
  void put(std::string_view text) mut override { kept = text; }
  void keep(std::string_view<static> text) mut override { kept = text; }
};
class More : public Sink {
public:
  More() = default;
  void put(std::string_view<static> text) mut override { kept = text; }
  void keep(std::string_view<static> text) mut override { store(text); }
};
int main() {
  mut Hidden h{}; mut More m{};
  h.put("a"); h.keep("b"); m.put("a"); m.keep("b");
  return 0;
}
)",
            {{"Hidden::put", rejected, "must outlive static"},
             {"Hidden::keep", accepted},
             {"More::put", rejected, "the method it overrides"},
             {"More::keep", accepted}});
  return callers + unrelated + written + dispatched;
}

// LC-6: what a raw pointer refers to has a lifetime like any other input.
GTI_UNIT_TEST(region_check_lifetimes_behind_pointers) {
  return check("lifetimes behind raw pointers", R"(
import std.string;
import std.string_view;
std::string_view at(std::string_view* item) { unsafe { return *item; } }
int dead() {
  mut std::string_view out = "n";
  {
    std::string s = "a string on the heap that is long enough";
    mut std::string_view v = s.view();
    unsafe { out = at(&v); }
  }
  return out[0u64] == 'a' ? 0 : 2;
}
int alive() {
  std::string s = "a string on the heap that is long enough";
  mut std::string_view v = s.view();
  unsafe { return at(&v)[0u64] == 'a' ? 0 : 2; }
}
int main() { return dead() + alive(); }
)",
               {{"at", accepted},
                {"dead", rejected, "conflicts with a borrow"},
                {"alive", accepted}}) +
         // Another input comes first, and the body is held to it.
         check("a raw pointer beside a reference", R"(
import std.string;
import std.string_view;
std::string_view behind(std::string& s, std::string_view* item) { unsafe { return *item; } }
std::string_view own(std::string& s, std::string_view* item) { return s.view(); }
int& number(int& x, std::string_view* item) { return x; }
int pastOwner() {
  mut std::string_view out = "n";
  std::string other = "other";
  mut std::string_view v = other.view();
  { std::string s = "a string on the heap"; out = own(s, &v); }
  return int(out.size());
}
int pastPointee() {
  mut std::string_view out = "n";
  std::string keep = "k";
  { std::string s = "a string on the heap"; mut std::string_view v = s.view(); out = own(keep, &v); }
  return int(out.size());
}
int main() {
  std::string s = "s"; mut std::string_view v = s.view(); int x = 0;
  return pastOwner() + pastPointee() + number(x, &v) + int(behind(s, &v).size());
}
)",
               {{"behind", rejected, "does not say so"},
                {"own", accepted},
                {"number", accepted},
                {"pastOwner", rejected, "conflicts with a borrow"},
                {"pastPointee", accepted}});
}

// LC-9: a caller through the interface sees only the interface's signature.
GTI_UNIT_TEST(region_check_overrides) {
  const std::string keeper = R"(
import std.vector;
class View<lifetime a> {
  int&<a> value;
public:
  View(int&<a> value) : value(value) {}
  int get() { return this.value; }
};
)";
  const int kept = check("an override that keeps its argument", keeper + R"(
interface Sink<lifetime a> { void put(int&<a> x) mut; int first(); };
class Keeper<lifetime a> : public Sink<a> {
public:
  mut std::vector<View<a>> items{};
  Keeper() = default;
  void put(int&<a> x) mut override { this.items.push_back(View<_>(x)); }
  int first() override { return this.items[0u64].get(); }
};
void send<lifetime a>(mut Sink<a>& s, int&<a> x) { s.put(x); }
int main() { int n = 4; mut Keeper<_> k{}; send(k, n); return k.first(); }
)",
                         {{"Keeper::put", accepted}, {"main", accepted}});
  const int dangling = check("the same with an argument that ends", keeper + R"(
interface Sink<lifetime a> { void put(int&<a> x) mut; int first(); };
class Keeper<lifetime a> : public Sink<a> {
public:
  mut std::vector<View<a>> items{};
  Keeper() = default;
  void put(int&<a> x) mut override { this.items.push_back(View<_>(x)); }
  int first() override { return this.items[0u64].get(); }
};
void send<lifetime a>(mut Sink<a>& s, int&<a> x) { s.put(x); }
int main() {
  mut Keeper<_> k{};
  { int n = 4; send(k, n); }
  return k.first();
}
)",
                             {{"main", rejected, "conflicts with a borrow"}});
  const int more = check("an override that asks for more", keeper + R"(
interface Sink { void put(int& x) mut; int first(); };
class Keeper<lifetime a> : public Sink {
public:
  mut std::vector<View<a>> items{};
  Keeper() = default;
  void put(int&<a> x) mut override { this.items.push_back(View<_>(x)); }
  int first() override { return this.items[0u64].get(); }
};
void send(mut Sink& s, int& x) { s.put(x); }
int main() {
  mut Keeper<_> k{};
  { int n = 4; send(k, n); }
  return k.first();
}
)",
                         {{"Keeper::put", rejected, "the override needs"}});
  // A call can name the method in the middle, whose signature is wider.
  const int middle = check("an override of a wider override", keeper + R"(
interface Sink<lifetime a> { void put(int&<a> x) mut; int first(); };
class Any<lifetime a> : public Sink<a> {
public:
  Any() = default;
  void put(int& x) mut override { int seen = x; }
  int first() override { return 0; }
};
class Keeper<lifetime a> : public Any<a> {
public:
  mut std::vector<View<a>> items{};
  Keeper() = default;
  void put(int&<a> x) mut override { this.items.push_back(View<_>(x)); }
  int first() override { return this.items[0u64].get(); }
};
int main() { mut Keeper<_> k{}; int n = 4; k.put(n); return k.first(); }
)",
                           {{"Any::put", accepted},
                            {"Keeper::put", rejected, "the override needs"}});
  // The class in between repeats the promise and keeps nothing itself.
  const int silent = check("an override behind a silent class", keeper + R"(
interface Sink { void put(int& x) mut; int first(); };
class Quiet : public Sink {
public:
  Quiet() = default;
  void put(int& x) mut override { int seen = x; }
  int first() override { return 0; }
};
class Keeper<lifetime a> : public Quiet {
public:
  mut std::vector<View<a>> items{};
  Keeper() = default;
  void put(int&<a> x) mut override { this.items.push_back(View<_>(x)); }
  int first() override { return this.items[0u64].get(); }
};
int main() { mut Keeper<_> k{}; int n = 4; k.put(n); return k.first(); }
)",
                           {{"Quiet::put", accepted},
                            {"Keeper::put", rejected, "the override needs"}});
  // A signature counts whatever the body does, and may ask for less.
  const int empty = check("overrides that keep nothing", keeper + R"(
interface Pair { int& pick(int& left, int& right); void put(int& x) mut; };
class First<lifetime a> : public Pair {
  int&<a> own;
public:
  First(int&<a> own) : own(own) {}
  int& pick(int& left, int& right) override { return this.own; }
  void put(int&<a> x) mut override {}
};
class Second<lifetime a> : public Pair {
  int&<a> own;
public:
  Second(int&<a> own) : own(own) {}
  int&<a> pick(int& left, int& right) override { return this.own; }
  void put(int& x) mut override {}
};
int main() {
  int n = 4; First<_> one{n}; Second<_> two{n};
  return one.pick(n, n) + two.pick(n, n);
}
)",
                          {{"First::pick", accepted},
                           {"First::put", rejected, "the override needs"},
                           {"Second::pick", accepted}});
  const int unwritten = check("an override that keeps silently", keeper + R"(
interface Sink { void put(int& x) mut; int first(); };
class Keeper<lifetime a> : public Sink {
public:
  mut std::vector<View<a>> items{};
  Keeper() = default;
  void put(int& x) mut override { this.items.push_back(View<_>(x)); }
  int first() override { return this.items[0u64].get(); }
};
int main() { mut Keeper<_> k{}; int n = 4; k.put(n); return k.first(); }
)",
                              {{"Keeper::put", rejected, "does not say so"}});
  return kept + dangling + more + middle + silent + empty + unwritten;
}

// LC-5 and LC-8: replacing a whole object destroys the old value and ends its
// borrows. A destructor is known where the class is, and not behind an owner.
GTI_UNIT_TEST(region_check_destroyed_values) {
  const int replaced = check("replaced", R"(
import std.string;
class Peek<lifetime a> {
  mut std::string_view<a> seen;
public:
  Peek(std::string_view<a> seen) : seen(seen) {}
  ~Peek() { int last = int(this.seen.size()); }
};
int replacedFirst() {
  std::string y = "b"; mut std::string x = "a";
  mut Peek<_> peek = Peek<_>(x.view());
  peek = Peek<_>(y.view());
  x = std::string("c");
  return int(x.size());
}
int changedFirst() {
  std::string y = "b"; mut std::string x = "a";
  mut Peek<_> peek = Peek<_>(x.view());
  x = std::string("c");
  peek = Peek<_>(y.view());
  return int(x.size());
}
int replacedLater() {
  std::string y = "b"; mut std::string x = "a";
  mut Peek<_> peek = Peek<_>(y.view());
  peek = Peek<_>(x.view());
  x = std::string("c");
  return int(x.size());
}
int replacedMaybe(bool now) {
  std::string y = "b"; mut std::string x = "a";
  mut Peek<_> peek = Peek<_>(x.view());
  if (now) { peek = Peek<_>(y.view()); }
  x = std::string("c");
  return int(x.size());
}
int main() {
  return replacedFirst() + changedFirst() + replacedLater() +
         replacedMaybe(true);
}
)",
                             {{"replacedFirst", accepted},
                              {"changedFirst", rejected, "conflicts"},
                              {"replacedLater", rejected, "conflicts"},
                              {"replacedMaybe", rejected, "conflicts"}});
  const int dispatched = check("dispatched",
                               "import std.memory;\n" + classes +
                                   R"(
interface Look<lifetime a> { int look(); };
class Plain<lifetime a> : public Look<a> {
  View<a> seen;
public:
  Plain(View<a> seen) : seen(seen) {}
  int look() override { return this.seen.get(); }
};
class Loud<lifetime a> : public Look<a> {
  View<a> seen;
public:
  Loud(View<a> seen) : seen(seen) {}
  int look() override { return this.seen.get(); }
  ~Loud() { int last = this.seen.get(); }
};
class Holder<lifetime a> {
  Plain<a> plain;
public:
  Holder(View<a> seen) : plain(Plain<a>(seen)) {}
};
int plain() {
  mut int x = 1; Plain<_> plain{View<_>(x)};
  x = 2;
  return x;
}
int loud() {
  mut int x = 1; Loud<_> loud{View<_>(x)};
  x = 2;
  return x;
}
int lookedLater() {
  mut int x = 1; Plain<_> plain{View<_>(x)}; Look<_>& look = plain;
  x = 2;
  return look.look();
}
int held() {
  mut int x = 1; Holder<_> holder{View<_>(x)};
  x = 2;
  return x;
}
int main() { return plain() + loud() + lookedLater() + held(); }
)",
                               {{"plain", accepted},
                                {"loud", rejected, "conflicts"},
                                {"lookedLater", rejected, "conflicts"},
                                {"held", accepted}});
  return replaced + dispatched;
}

// What is put into raw storage is kept by the owner that is named for it, also
// when the address reached the operation through an untyped pointer.
GTI_UNIT_TEST(region_check_raw_owners) {
  return check("raw owners", "import std.memory;\n" + classes + R"(
unsafe T* typed<T>(int64_t* from) {
  return std::typed_address<T>(std::erase_address(from));
}
class Hidden {
  mut std::uninitialized<int64_t> bytes{};
public:
  Hidden() {}
  int64_t* address() mut { return this.bytes.data(); }
  void put<std::layout_queryable T>(T value) mut {
    unsafe {
      std::construct_owned_at(typed<T>(this.bytes.data()), this, value);
    }
  }
  void init<std::layout_queryable T>(T value) mut
      requires std::move_constructible<T> {
    unsafe {
      std::initialize_owned_at(typed<T>(this.bytes.data()), this,
                               std::move(value));
    }
  }
};
class Shown<std::layout_queryable T> {
  mut std::uninitialized<int64_t> bytes{};
public:
  Shown() {}
  void put(T value) mut {
    unsafe {
      std::construct_owned_at(typed<T>(this.bytes.data()), this, value);
    }
  }
  void init(T value) mut requires std::move_constructible<T> {
    unsafe {
      std::initialize_owned_at(typed<T>(this.bytes.data()), this,
                               std::move(value));
    }
  }
  int64_t* address() mut { return this.bytes.data(); }
  int size() { return 1; }
};
unsafe void place(mut Shown<View<_>>& owner, View<_> value) {
  unsafe {
    std::construct_owned_at(typed<View<_>>(owner.address()), owner, value);
  }
}
int placed() {
  mut Shown<View<_>> shown{};
  { int x = 1; View<_> seen{x}; unsafe { place(shown, seen); } }
  return shown.size();
}
int placedOwn() {
  int x = 1; mut Shown<View<_>> shown{};
  { View<_> seen{x}; unsafe { place(shown, seen); } }
  return shown.size();
}
// The address is typed here, so only the owner hides the borrow.
unsafe void hide(View<_>* address, mut Hidden& owner, View<_> value) {
  unsafe { std::construct_owned_at(address, owner, value); }
}
int hiding() {
  mut Hidden hidden{};
  { int x = 1; View<_> seen{x}; unsafe { hide(nullptr, hidden, seen); } }
  return 0;
}
// A handle hides it as well, and naming another owner does not show it.
class Handle {
  mut void* address = nullptr;
public:
  Handle(void* address) : address(address) {}
  void* raw() { return this.address; }
};
unsafe View<_>* pointed(void* address) {
  return std::typed_address<View<_>>(address);
}
int handled() {
  mut Hidden hidden{}; int y = 1; mut Shown<View<_>> other{};
  Handle handle{std::erase_address(hidden.address())};
  { int x = 1; View<_> seen{x};
    mut Shown<View<_>> named{};
    unsafe { std::construct_owned_at(pointed(handle.raw()), named, seen); } }
  return other.size();
}
int handledTyped() {
  mut Hidden hidden{}; int y = 1; mut Shown<View<_>> other{};
  Handle handle{std::erase_address(hidden.address())};
  { int x = 1; View<_> seen{x};
    mut Shown<View<_>> named{};
    unsafe { std::construct_owned_at(std::typed_address<View<_>>(handle.raw()), named, seen); } }
  return other.size();
}
int hiddenPut() {
  mut Hidden hidden{};
  { int x = 1; View<_> seen{x}; hidden.put(seen); }
  return 0;
}
int hiddenInit() {
  mut Hidden hidden{};
  { int x = 1; View<_> seen{x}; hidden.init(seen); }
  return 0;
}
int hiddenNumber() {
  mut Hidden hidden{};
  { int x = 1; hidden.put(x); }
  return 0;
}
int shownPut() {
  mut Shown<View<_>> shown{};
  { int x = 1; View<_> seen{x}; shown.put(seen); }
  return shown.size();
}
int shownInit() {
  mut Shown<View<_>> shown{};
  { int x = 1; View<_> seen{x}; shown.init(seen); }
  return shown.size();
}
int shownOwn() {
  int x = 1; mut Shown<View<_>> shown{};
  { View<_> seen{x}; shown.put(seen); shown.init(seen); }
  return shown.size();
}
int main() {
  return hiddenPut() + hiddenInit() + hiddenNumber() + shownPut() +
         shownInit() + shownOwn() + placed() + placedOwn() + handled() +
         handledTyped() + hiding();
}
)",
               {{"hide", accepted},
                {"hiding", rejected, "conflicts with a borrow"},
                // An unwritten result that no parameter gives is `static`.
                {"handled", rejected, "conflicts with a borrow"},
                {"handledTyped", unsupported},
                {"hiddenPut", rejected, "conflicts"},
                {"hiddenInit", rejected, "conflicts"},
                {"hiddenNumber", accepted},
                {"shownPut", rejected, "conflicts with a borrow"},
                {"shownInit", rejected, "conflicts with a borrow"},
                {"shownOwn", accepted},
                {"placed", rejected, "conflicts with a borrow"},
                {"placedOwn", accepted}});
}

// Rules that one program each depends on.
GTI_UNIT_TEST(region_check_single_rules) {
  // LC-4: a class that writes through its type argument may not shorten it.
  const int variance = check("a written type argument", classes + R"(
class Link<T, lifetime a> {
  mut T&<a> to;
public:
  Link(mut T&<a> to) : to(to) {}
  void put(T value) mut { this.to = value; }
};
int linked() {
  int y = 1; mut int x = 1; mut View<_> seen{y};
  mut Link<View<_>, _> link{seen};
  link.put(View<_>(x));
  x = 2;
  return seen.get();
}
int linkedOwn() {
  int y = 1; mut int x = 1; mut View<_> seen{y};
  mut Link<View<_>, _> link{seen};
  link.put(View<_>(y));
  x = 2;
  return seen.get();
}
int main() { return linked() + linkedOwn(); }
)",
                             {{"linked", rejected, "conflicts with a borrow"},
                              {"linkedOwn", accepted}});
  // LC-8: a destructor writes what it reaches through a `mut` reference, and
  // a value that was moved away has no destructor left to run.
  const int drops = check("destructors that write", classes + R"(
class Clear<lifetime a> {
public:
  mut int&<a> to;
  Clear(mut int&<a> to) : to(to) {}
  ~Clear() { this.to = 0; }
};
class Quiet<lifetime a> {
public:
  mut int&<a> to;
  Quiet(mut int&<a> to) : to(to) {}
};
int cleared(int& start) {
  mut int x = 1; mut View<_> seen{start};
  { mut Clear<_> clear{x}; seen = View<_>(clear.to); }
  return seen.get();
}
int quiet(int& start) {
  mut int x = 1; mut View<_> seen{start};
  { mut Quiet<_> clear{x}; seen = View<_>(clear.to); }
  return seen.get();
}
void take(Clear<_> clear) {}
int moved() {
  mut int x = 1; mut Clear<_> clear{x};
  take(std::move(clear));
  x = 2;
  return x;
}
int movedMaybe(bool away) {
  mut int x = 1; mut Clear<_> clear{x};
  if (away) { take(std::move(clear)); }
  x = 2;
  return x;
}
int kept() {
  mut int x = 1; mut Clear<_> clear{x};
  x = 2;
  return x;
}
int main() { int x = 1; return cleared(x) + quiet(x) + moved() +
         movedMaybe(true) + kept(); }
)",
                          {{"cleared", rejected, "a destructor"},
                           {"quiet", accepted},
                           {"moved", accepted},
                           {"movedMaybe", rejected, "conflicts with a borrow"},
                           {"kept", rejected, "conflicts with a borrow"}});
  // LC-7: the second round of a recursive function finds what the first
  // did not know.
  const int rounds = check("recursion", classes + R"(
void turns(mut Box<View<_>>& to, View<_> one, View<_> two, int left) {
  if (left > 0) { turns(to, two, one, left - 1); }
  else { to.set(one); }
}
int second() {
  int y = 1; mut int x = 1; mut Box<View<_>> box{View<_>(y)};
  turns(box, View<_>(y), View<_>(x), 1);
  x = 2;
  return box.get().get();
}
int neither() {
  int y = 1; mut int x = 1; mut Box<View<_>> box{View<_>(y)};
  turns(box, View<_>(y), View<_>(y), 1);
  x = 2;
  return box.get().get();
}
int main() { return second() + neither(); }
)",
                           {{"turns", accepted},
                            {"second", rejected, "conflicts with a borrow"},
                            {"neither", accepted}});
  // A two-phase borrow only reads until its call starts.
  const int phases =
      check("two-phase borrows", R"(
class Count {
  mut int n;
public:
  Count(int n) : n(n) {}
  void add(int by) mut { this.n = this.n + by; }
  int& look() { return this.n; }
};
int reserved() {
  mut Count count{0};
  int& seen = count.look();
  count.add(seen);
  return count.look();
}
int usedAfter() {
  mut Count count{0};
  int& seen = count.look();
  count.add(seen);
  return seen;
}
int main() { return reserved() + usedAfter(); }
)",
            {{"reserved", accepted},
             {"usedAfter", rejected, "conflicts with a borrow"}});
  // A field of the reference that a call returned is borrowed from the call's
  // argument.
  const int chains = check("a field of a returned reference", R"(
class Inner {
public:
  mut int n;
  Inner(int n) : n(n) {}
};
class Outer {
public:
  mut Inner inner;
  mut int other;
  Outer(int n) : inner(Inner(n)), other(n) {}
  Inner& get() { return this.inner; }
};
int chained() {
  mut Outer outer{1};
  int& seen = outer.get().n;
  outer = Outer(2);
  return seen;
}
int chainedOwn() {
  mut Outer outer{1};
  int& seen = outer.get().n;
  int last = seen;
  outer = Outer(2);
  return last;
}
Inner&<static> kept(Outer& outer) { return outer.inner; }
int main() { return chained() + chainedOwn(); }
)",
                           {{"chained", rejected, "conflicts with a borrow"},
                            {"chainedOwn", accepted},
                            {"kept", rejected, "must outlive static"}});
  return variance + drops + rounds + phases + chains;
}

// Relations through a value that has ended outlast it: what enters the last
// handle later still reaches the box the first one was made for.
GTI_UNIT_TEST(region_check_ended_links) {
  return check("ended links", classes + R"(
mut Box<View<b>>&<a> same<lifetime a, lifetime b>(mut Box<View<b>>&<a> to) {
  return to;
}
class Handle<lifetime a, lifetime b> {
  mut Box<View<b>>&<a> to;
public:
  Handle(mut Box<View<b>>&<a> to) : to(to) {}
  mut Box<View<b>>&<a> target() mut { return this.to; }
};
int temporaries() {
  int y = 1; mut int x = 1; mut Box<View<_>> box{View<_>(y)};
  mut auto& last = same(same(same(box)));
  last.set(View<_>(x));
  x = 2;
  return box.get().get();
}
int temporariesOwn() {
  int y = 1; mut int x = 1; mut Box<View<_>> box{View<_>(y)};
  mut auto& last = same(same(same(box)));
  last.set(View<_>(y));
  x = 2;
  return box.get().get();
}
void fill<lifetime a>(mut Box<View<a>>& to, View<a> view) {
  mut auto& last = same(same(to));
  last.set(view);
}
void mixed<lifetime a, lifetime b>(mut Box<View<a>>& to, View<b> view) {
  mut auto& last = same(same(to));
  last.set(view);
}
int main() { return temporaries() + temporariesOwn(); }
)",
               {{"temporaries", rejected, "conflicts with a borrow"},
                {"temporariesOwn", accepted},
                {"fill", accepted},
                {"mixed", rejected, "must outlive"}}) != 0;
}

// LC-5: what one pass round a loop stores is seen by the next, through as
// many variables as it takes.
GTI_UNIT_TEST(region_check_loop_passes) {
  return check("loop passes", classes + R"(
int chain(mut int& x, int& start) {
  mut View<_> a{start}; mut View<_> b{start}; mut View<_> c{start};
  mut int sum = 0;
  while (sum < 9) {
    sum = sum + a.get();
    a = b;
    b = c;
    x = x + 1;
    c = View<_>(x);
  }
  return sum;
}
int replaced(mut int& x, int& start) {
  mut View<_> a{start}; mut View<_> b{start}; mut View<_> c{start};
  mut int sum = 0;
  while (sum < 9) {
    c = View<_>(start);
    b = c;
    a = b;
    x = x + 1;
    c = View<_>(x);
    sum = sum + a.get() + c.get();
  }
  return sum;
}
int main() {
  mut int x = 1; int y = 1;
  return chain(x, y) + replaced(x, y);
}
)",
               {{"chain", rejected, "conflicts with a borrow"},
                {"replaced", accepted}}) != 0;
}

// The path a failure takes is a path: these bodies have no other way out, and
// `here` ends on it while the caller still has a view of it.
GTI_UNIT_TEST(region_check_failure_paths) {
  return check("failure paths", "import std.panic;\n" + classes + R"(
void fails<lifetime a>(mut View<a>& to, int&<a> kept) {
  int here = 1;
  to = View<_>(here);
  std::panic("no other way out");
}
void cannot<lifetime a>(mut View<a>& to, int&<a> kept) {
  int here = 1;
  to = View<_>(kept);
  std::panic("no other way out");
}
int main() { return 0; }
)",
               {{"fails", rejected, "conflicts with a borrow"},
                {"cannot", accepted}}) != 0;
}

// Nothing leaves a function with a failure. MIR that hands one a borrowed
// value is not understood.
GTI_UNIT_TEST(region_check_failures_with_values) {
  return check(
      "failures with values", classes + R"(
int half(View<_> view, int by) { return view.get() / by; }
int main() { int x = 1; return half(View<_>(x), 1); }
)",
      {{"half", unsupported}}, [](const HirProgram &hir, MirProgram &mir) {
        MirBody &body = bodyOf(hir, mir, "half");
        for (MirBlock &block : body.blocks)
          if (block.terminator.kind == MirTerminatorKind::PropagateFailure) {
            MirOperand value;
            value.kind = MirOperandKind::Copy;
            for (const MirPlace &place : body.places)
              if (place.type.kind == SemanticType::Class) {
                value.place = place.id;
                value.type = place.type;
              }
            block.terminator.value = value;
          }
      });
}

// Which loans a caller made and which wait for their write is seen from the
// instructions. What a loan says of itself has no part in it.
GTI_UNIT_TEST(region_check_notes_on_loans) {
  const std::string source = classes + R"(
struct Pair<lifetime a> {
  int&<a> first;
  Pair(int&<a> first) : first(first) {}
};
int inner(Pair<_>& pair) { int& x = pair.first; return x; }
int& through<lifetime a>(int&<a> x) { return x; }
int captured(int& x) {
  auto read = [&x]() -> int { return x; };
  return read();
}
struct Count {
  mut int n;
  Count(int n) : n(n) {}
  int size() { return this.n; }
  void add(int by) mut { this.n = this.n + by; }
  mut int& slot(int at) mut { return this.n; }
};
class Line {
  mut int cells[2] = {1, 2};
public:
  Line() = default;
  mut int& operator[](int i) mut { return this.cells[i]; }
  int& operator[](int i) { return this.cells[i]; }
};
void waits(mut Line& row, mut Count& count) {
  row[0] = row[1];
  count.add(count.size());
}
struct Grid {
  mut Count one;
  Grid(Count one) : one(one) {}
  mut Count& part() mut { return this.one; }
};
void chain(mut Grid& grid) {
  mut int& n = grid.part().slot(0);
  n = 1;
}
void changed(mut Count& count) {
  int& n = count.n;
  count.add(1);
  int m = n;
}
int main() { return 0; }
)";
  const std::vector<Expected> expected = {
      {"inner", accepted},    {"through", accepted},
      {"captured", accepted}, {"waits", accepted},
      {"chain", accepted},    {"changed", rejected, "conflicts"}};
  int failures = check("loans as they are", source, expected);
  std::size_t entries = 0, waiting = 0;
  failures += check(
      "loans that deny it", source, expected,
      [&](const HirProgram &, MirProgram &mir) {
        for (const MirBodyAddress address : enumerateMirBodyAddresses(mir))
          for (MirLoan &loan :
               const_cast<MirBody *>(findMirBody(mir, address))->loans) {
            entries += loan.entry;
            waiting += loan.twoPhase;
            loan.entry = !loan.entry;
            loan.twoPhase = !loan.twoPhase;
          }
      });
  if (entries == 0 || waiting == 0) {
    std::cerr << "no loan of a caller or none that waits: " << entries << ' '
              << waiting << '\n';
    ++failures;
  }
  return failures != 0;
}

// A constructor's list says which field keeps which borrow. A loan that names
// another field would let a borrow end while the object still has it.
GTI_UNIT_TEST(region_check_field_of_a_loan) {
  const std::string source = R"(
struct Two<lifetime a, lifetime b> {
  int&<a> first;
  int&<b> second;
  Two(int&<a> x, int&<b> y) : first(x), second(y) {}
};
int main() { int x = 1; int y = 2; Two<_, _> two{x, y}; return two.first; }
)";
  int failures =
      check("fields as written", source, {{"Two::constructor", accepted}});
  std::size_t moved = 0;
  const Edit exchange = [&](const HirProgram &hir, MirProgram &mir) {
    std::vector<MirLoan *> kept;
    for (MirLoan &loan : bodyOf(hir, mir, "Two::constructor").loans)
      if (loan.storedField != 0)
        kept.push_back(&loan);
    moved = kept.size();
    if (moved == 2)
      std::swap(kept[0]->storedField, kept[1]->storedField);
  };
  failures += check(
      "fields exchanged", source,
      {{"Two::constructor", unsupported, "its initializer does not name"}},
      exchange);
  if (moved != 2) {
    std::cerr << "the constructor fills " << moved << " fields with loans\n";
    ++failures;
  }
  // A mutable reference moves into its field without an instruction.
  std::string changing = source;
  for (const std::string_view field : {"int&<a> f", "int&<b> s", "int&<a> x",
                                       "int&<b> y", "int x = 1", "int y = 2"})
    changing.insert(changing.find(field), "mut ");
  failures += check("mutable fields as written", changing,
                    {{"Two::constructor", accepted}});
  moved = 0;
  failures += check(
      "mutable fields exchanged", changing,
      {{"Two::constructor", unsupported, "its initializer does not name"}},
      exchange);
  if (moved != 2) {
    std::cerr << "the constructor moves " << moved << " loans to fields\n";
    ++failures;
  }
  // Code generation takes the address of such a field from the loan's source.
  // With one lifetime for both parameters, no flow can tell them apart.
  std::string together = changing;
  for (const auto &[from, to] :
       {std::pair<std::string_view, std::string_view>{"a, lifetime b>", "a>"},
        {"&<b> second", "&<a> second"},
        {"&<b> y", "&<a> y"},
        {"Two<_, _>", "Two<_>"}})
    together.replace(together.find(from), from.size(), to);
  failures += check("one lifetime for both fields", together,
                    {{"Two::constructor", accepted}});
  moved = 0;
  failures += check(
      "parameters exchanged", together,
      {{"Two::constructor", unsupported, "its initializer does not name"}},
      [&](const HirProgram &hir, MirProgram &mir) {
        std::vector<MirLoan *> kept;
        for (MirLoan &loan : bodyOf(hir, mir, "Two::constructor").loans)
          if (loan.storedField != 0)
            kept.push_back(&loan);
        moved = kept.size();
        if (moved == 2)
          std::swap(kept[0]->source, kept[1]->source);
      });
  if (moved != 2) {
    std::cerr << "the constructor stores " << moved << " loans in fields\n";
    ++failures;
  }
  return failures != 0;
}

// The relations a body asks of its callers are its own: neither the order of
// the functions nor which caller comes first changes them.
GTI_UNIT_TEST(region_check_declaration_order) {
  const std::string keep = R"(
void keep(mut Box<View<_>>& to, View<_> view) { pass(to, view, 1); }
)";
  const std::string pass = R"(
void pass(mut Box<View<_>>& to, View<_> view, int left) {
  if (left > 0) { pass(to, view, left - 1); }
  to.set(view);
}
)";
  const std::string good = R"(
int good() {
  int y = 1; mut int x = 1; mut Box<View<_>> box{View<_>(y)};
  keep(box, View<_>(x));
  int seen = box.get().get();
  x = 2;
  return seen;
}
)";
  const std::string bad = R"(
int bad() {
  int y = 1; mut int x = 1; mut Box<View<_>> box{View<_>(y)};
  keep(box, View<_>(x));
  x = 2;
  return box.get().get();
}
)";
  const std::string run = "int main() { return good() + bad(); }";
  const std::vector<Expected> expected = {
      {"keep", accepted},
      {"pass", accepted},
      {"good", accepted},
      {"bad", rejected, "conflicts with a borrow"}};
  return check("callees first", classes + pass + keep + good + bad + run,
               expected) +
         check("callers first", classes + run + bad + good + keep + pass,
               expected);
}

// A class that only runs callbacks over another one does not hold it. One that
// also stores it does, and lends itself for good.
GTI_UNIT_TEST(region_check_callback_recursion) {
  return check("callback recursion", R"(
import std.functional;
import std.vector;
class Registry {
  mut std::vector<std::function<void(mut Context&)>> later{};
  mut int seen = 0;
public:
  Registry() {}
  void note(int id) mut { this.seen += id; }
};
class Context {
  mut Registry& registry;
public:
  Context(mut Registry& registry) : registry(registry) {}
  void open(int id) mut { this.registry.note(id); }
};
void update(mut Context& cx) { cx.open(1); }
void drive(mut Registry& registry) {
  for (mut int i = 0; i < 2; i++) {
    mut Context cx{registry};
    update(cx);
  }
  registry.note(1);
}
class Keeper {
  mut std::vector<std::function<void(mut Kept&)>> later{};
  mut std::vector<Kept> kept{};
  mut int seen = 0;
public:
  Keeper() {}
  void note(int id) mut { this.seen += id; }
};
class Kept {
  mut Keeper& keeper;
public:
  Kept(mut Keeper& keeper) : keeper(keeper) {}
  void open(int id) mut { this.keeper.note(id); }
};
void change(mut Kept& cx) { cx.open(1); }
void keep(mut Keeper& keeper) {
  for (mut int i = 0; i < 2; i++) {
    mut Kept cx{keeper};
    change(cx);
  }
  keeper.note(1);
}
int main() {
  mut Registry registry{};
  drive(registry);
  mut Keeper keeper{};
  keep(keeper);
  return 0;
}
)",
               {{"drive", accepted}, {"update", accepted}, {"keep", rejected}});
}

// A method's result that names a base is checked against this object's base.
GTI_UNIT_TEST(region_check_base_results) {
  return check("base results", R"(
class Base {
  int& value;
public:
  Base(int& value) : value(value) {}
  virtual mut Base& put(int n) mut { return this; }
  virtual Base copy(Base& other) { return this; }
  virtual Base other(Base& other) { return this; }
};
class Derived : public Base {
public:
  Derived(int& value) : Base(value) {}
  mut Base& put(int n) mut override { return this; }
  Base copy(Base& other) override { Base& mine = this; return mine; }
  Base other(Base& other) override { return other; }
};
int main() {
  int value = 1;
  mut Derived derived{value};
  mut Base& base = derived;
  mut Base& again = base.put(1).put(2);
  Base copy = base.copy(derived);
  Base other = base.other(copy);
  return 0;
}
)",
               {{"Base::put", accepted},
                {"Derived::put", accepted},
                {"Derived::copy", accepted},
                {"Derived::other", rejected}});
}

// A container's elements are its own, so they are shortened like a field
// (LC-4), and only while nothing can write a shorter one back.
GTI_UNIT_TEST(region_check_owned_elements) {
  int failures = check("owned elements", R"(
import std.vector;
import std.deque;
import std.list;
import std.map;
import std.memory;
import std.queue;
import std.unordered_map;
class V<lifetime a> { public: int&<a> r; V(int&<a> r) : r(r) {} };
class Kept<lifetime a> {
  mut std::vector<V<a>> items{};
public:
  Kept() {}
  std::vector<V<this>>&<this> list() { return this.items; }
};
std::vector<V<b>> vectors<lifetime a, lifetime b>(std::vector<V<a>> x, V<a>&<b> y) { return x; }
std::deque<V<b>> deques<lifetime a, lifetime b>(std::deque<V<a>> x, V<a>&<b> y) { return x; }
std::list<V<b>> lists<lifetime a, lifetime b>(std::list<V<a>> x, V<a>&<b> y) { return x; }
std::queue<V<b>> queues<lifetime a, lifetime b>(std::queue<V<a>> x, V<a>&<b> y) { return x; }
std::map<int, V<b>> ordered<lifetime a, lifetime b>(std::map<int, V<a>> x, V<a>&<b> y) { return x; }
std::unordered_map<int, std::string_view<b>> hashed<lifetime a, lifetime b>(std::unordered_map<int, std::string_view<a>> x, V<a>&<b> y) { return x; }
std::pool<std::string_view<b>> pools<lifetime a, lifetime b>(std::pool<std::string_view<a>> x, V<a>&<b> y) { return x; }
Kept<b> classes<lifetime a, lifetime b>(Kept<a> x, V<a>&<b> y) { return x; }
int main() { return 0; }
)",
                       {{"Kept::list", RegionVerdict::Accepted, ""},
                        {"vectors", RegionVerdict::Accepted, ""},
                        {"deques", RegionVerdict::Accepted, ""},
                        {"lists", RegionVerdict::Accepted, ""},
                        {"queues", RegionVerdict::Accepted, ""},
                        {"ordered", RegionVerdict::Accepted, ""},
                        {"hashed", RegionVerdict::Accepted, ""},
                        {"pools", RegionVerdict::Accepted, ""},
                        {"classes", RegionVerdict::Accepted, ""}});
  constexpr const char *fixed = "lifetime must outlive 'a'";
  failures += check("elements that may be written", R"(
import std.vector;
import std.span;
import std.ref_cell;
import std.mutex;
import std.unordered_map;
import std.unordered_set;
class V<lifetime a> { public: int&<a> r; V(int&<a> r) : r(r) {} };
class Raw<T> { mut T* p = nullptr; public: Raw() {} };
class Late<lifetime a> {
  int&<a> r;
public:
  Late(int&<a> r) : r(r) {}
  Late(Late<a>& other) = delete;
  Late(Late<a>&& other) = default;
  ~Late() { if (this.r == 3) { std::println("three"); } }
};
void grows<lifetime a, lifetime b>(mut std::vector<V<a>>& x, V<b> y) { x.push_back(y); }
mut std::unordered_map<int, std::string_view<b>>&<b> hashes<lifetime a, lifetime b>(mut std::unordered_map<int, std::string_view<a>>&<b> x) { return x; }
mut std::vector<V<b>>&<b> writes<lifetime a, lifetime b>(mut std::vector<V<a>>&<b> x) { return x; }
std::mutable_span<V<b>, b> spans<lifetime a, lifetime b>(std::mutable_span<V<a>, b> x, V<a>&<b> y) { return x; }
std::ref_cell<std::vector<V<b>>> cells<lifetime a, lifetime b>(std::ref_cell<std::vector<V<a>>> x, V<a>&<b> y) { return x; }
std::vector<std::ref_cell<V<b>>> listed<lifetime a, lifetime b>(std::vector<std::ref_cell<V<a>>> x, V<a>&<b> y) { return x; }
std::mutex<std::vector<V<b>>>&<b> locked<lifetime a, lifetime b>(std::mutex<std::vector<V<a>>>&<b> x) { return x; }
Raw<V<b>> raws<lifetime a, lifetime b>(Raw<V<a>> x, V<a>&<b> y) { return x; }
std::vector<Late<b>> shorter<lifetime a, lifetime b>(std::vector<Late<a>> x, Late<a>&<b> y) { return x; }
void outlives() {
  mut int outer = 1;
  mut std::vector<Late> kept{};
  kept.push_back(Late(outer));
  mut std::vector<Late> last{};
  {
    Late inner = Late(outer);
    last = shorter(std::move(kept), inner);
  }
}
int main() { outlives(); return 0; }
)",
                    {{"shorter", RegionVerdict::Accepted, ""},
                     {"grows", RegionVerdict::Rejected, "'b' must outlive 'a'"},
                     {"hashes", RegionVerdict::Rejected, fixed},
                     {"writes", RegionVerdict::Rejected, fixed},
                     {"spans", RegionVerdict::Rejected, fixed},
                     {"cells", RegionVerdict::Rejected, fixed},
                     {"listed", RegionVerdict::Rejected, fixed},
                     {"locked", RegionVerdict::Rejected, fixed},
                     {"raws", RegionVerdict::Rejected, fixed},
                     // The destructor of the shortened elements still reads.
                     {"outlives", RegionVerdict::Rejected, "conflicts"}});
  return failures;
}

// `std::less<K>` and a hasher name the key and store nothing, so they do not
// keep a container's keys from taking a shorter lifetime (LC-4).
GTI_UNIT_TEST(region_check_empty_classes) {
  const std::string types = R"(
import std.functional;
import std.map;
import std.set;
import std.unordered_map;
import std.unordered_set;
class V<lifetime a> {
public:
  int&<a> r;
  V(int&<a> r) : r(r) {}
  bool operator<(V<_>& other) { return this.r < other.r; }
  bool operator>(V<_>& other) { return this.r > other.r; }
  bool operator<=(V<_>& other) { return this.r <= other.r; }
  bool operator>=(V<_>& other) { return this.r >= other.r; }
  bool operator==(V<_>& other) { return this.r == other.r; }
  bool operator!=(V<_>& other) { return this.r != other.r; }
};
class Order<K> { public: Order() {} };
class Sized<K> { int size = 0; public: Sized() {} };
class Virtual<K> { public: Virtual() {} virtual int f() { return 0; } };
class Token<lifetime brand> { public: Token() {} };
class ByOrder<K> { K v; Order<K> c{}; public: ByOrder(K v) : v(v) {} };
class BySized<K> { K v; Sized<K> c{}; public: BySized(K v) : v(v) {} };
class ByVirtual<K> { K v; Virtual<K> c{}; public: ByVirtual(K v) : v(v) {} };
class ByToken<lifetime a> { int&<a> v; Token<a> c{}; public: ByToken(int&<a> v) : v(v) {} };
class Ref<lifetime a, T> { public: T&<a> r; Ref(T&<a> r) : r(r) {} };
)";
  struct Row {
    std::string name, type;
    bool allowed;
  };
  const std::vector<Row> rows{
      {"map", "std::map<V<@>, int>", true},
      {"set", "std::set<V<@>>", true},
      {"hashed", "std::unordered_map<std::string_view<@>, int>", true},
      {"hashed_set", "std::unordered_set<std::string_view<@>>", true},
      {"own", "ByOrder<V<@>>", true},
      {"sized", "BySized<V<@>>", false},
      {"virtual_one", "ByVirtual<V<@>>", false},
      {"token", "ByToken<@>", false}};
  std::string source = types;
  std::vector<std::string> names;
  names.reserve(3 * rows.size());
  std::vector<Expected> expected;
  for (const auto &[name, type, allowed] : rows) {
    std::string longer = type, shorter = type;
    std::ranges::replace(longer, '@', 'a');
    std::ranges::replace(shorter, '@', 'b');
    const auto add = [&](const std::string &how, const std::string &before,
                         const std::string &after, bool accept) {
      const std::string &full = names.emplace_back(name + how);
      source += before + shorter + after + " " + full +
                "<lifetime a, lifetime b>(" + before + longer + after + " x" +
                ") requires outlives<a, b> { return x; }\n";
      expected.push_back({full, accept ? accepted : rejected,
                          accept ? "" : "lifetime must outlive 'a'"});
    };
    add("_value", "", "", allowed);
    add("_read", "", "&<b>", allowed);
    add("_written", "mut ", "&<b>", false);
  }
  int failures =
      check("empty classes", source + "int main() { return 0; }\n", expected);
  // The type of `r` lets the callee assume that 'x outlives 'a. The caller has
  // to prove it, although the class in between stores nothing.
  failures += check("implied through an empty class", types + R"(
void put<lifetime a, lifetime x>(Ref<a, Order<V<x>>> r, mut V<a>& out, V<x> v) { out = v; }
int wrong() {
  Order<V<_>> order{};
  mut int outer = 1;
  mut V<_> kept{outer};
  {
    mut int inner = 2;
    put(Ref<_, Order<V<_>>>(order), kept, V<_>(inner));
  }
  return kept.r;
}
int right() {
  Order<V<_>> order{};
  mut int outer = 1;
  mut int inner = 2;
  mut V<_> kept{outer};
  put(Ref<_, Order<V<_>>>(order), kept, V<_>(inner));
  return kept.r;
}
int main() { return wrong() + right(); }
)",
                    {{"put", accepted},
                     {"wrong", rejected, "the end of its storage"},
                     {"right", accepted}});
  return failures;
}

// Matching an argument with its parameter's type is not a check of it: every
// slot of the actual value must still flow into the parameter.
GTI_UNIT_TEST(region_check_repeated_parameters) {
  return check("repeated parameters", classes + R"(
class Pair<T, U> {
  T one;
  U two;
public:
  Pair(T one, U two) : one(one), two(two) {}
  T first() { return this.one; }
  U second() { return this.two; }
};
T second<T>(Pair<T, T>& pair) { return pair.second(); }
T either<T>(T one, T two, bool first) {
  if (first) { return one; }
  return two;
}
int pairs() {
  int x = 1; mut int y = 2;
  Pair<View<_>, View<_>> pair{View<_>(x), View<_>(y)};
  View<_> seen = second(pair);
  y = 3;
  return seen.get();
}
int pairsAfter() {
  int x = 1; mut int y = 2;
  Pair<View<_>, View<_>> pair{View<_>(x), View<_>(y)};
  int seen = second(pair).get();
  y = 3;
  return seen;
}
int values() {
  int x = 1; mut int y = 2;
  View<_> seen = either(View<_>(x), View<_>(y), false);
  y = 3;
  return seen.get();
}
int main() { return pairs() + pairsAfter() + values(); }
)",
               {{"second", accepted},
                {"either", accepted},
                {"pairs", rejected, "conflicts with a borrow"},
                {"pairsAfter", accepted},
                {"values", rejected, "conflicts with a borrow"}}) != 0;
}

// What a mutable raw pointer refers to keeps its lifetimes, so a store through
// the pointer reaches the object (gti#1353, gti#935).
GTI_UNIT_TEST(region_check_raw_pointers) {
  return check("raw pointers", R"(
import std.string;
mut std::string_view kept = "none";
struct Target {
  mut std::string_view* place = nullptr;
  std::string_view text;
  Target(mut std::string_view* place, std::string_view text)
      : place(place), text(text) {}
};
void keep(mut std::string_view* target, std::string_view text) {
  unsafe { *target = text; }
}
void keepAll(Target target) { unsafe { *target.place = target.text; } }
void relay(mut std::string_view& slot, std::string_view text) {
  keep(&slot, text);
}
bool byCall() {
  mut std::string_view slot = "none";
  { std::string owner{"text"}; keep(&slot, owner.view()); }
  return slot == "text";
}
bool byObject() {
  mut std::string_view slot = "none";
  { std::string owner{"text"}; keepAll(Target(&slot, owner.view())); }
  return slot == "text";
}
bool byRelay() {
  mut std::string_view slot = "none";
  { std::string owner{"text"}; relay(slot, owner.view()); }
  return slot == "text";
}
bool here() {
  mut std::string_view slot = "none";
  {
    std::string owner{"text"};
    mut std::string_view* place = &slot;
    unsafe { *place = owner.view(); }
  }
  return slot == "text";
}
void global() { std::string owner{"text"}; keep(&kept, owner.view()); }
void globalStatic() { keep(&kept, "text"); }
bool ownerLives() {
  std::string owner{"text"};
  mut std::string_view slot = "none";
  keep(&slot, owner.view());
  return slot == "text";
}
bool notReadAgain() {
  mut std::string_view slot = "none";
  { std::string owner{"text"}; keep(&slot, owner.view()); }
  slot = "other";
  return slot == "text";
}
int main() {
  global();
  globalStatic();
  return byCall() && byObject() && byRelay() && here() && ownerLives() &&
                 notReadAgain()
             ? 0
             : 1;
}
)",
               {{"keep", accepted},
                {"keepAll", accepted},
                {"relay", accepted},
                {"byCall", rejected, "conflicts with a borrow"},
                {"byObject", rejected, "conflicts with a borrow"},
                {"byRelay", rejected, "conflicts with a borrow"},
                {"here", rejected, "conflicts with a borrow"},
                {"global", rejected, "conflicts with a borrow"},
                {"globalStatic", accepted},
                {"ownerLives", accepted},
                {"notReadAgain", accepted}}) != 0;
}

// What callers provide for a store also proves a `return` that needs no more.
GTI_UNIT_TEST(region_check_kept_and_returned) {
  return check("kept and returned", R"(
import std.memory;
import std.string;
import std.utility;
import std.vector;
class Node {
public:
  mut std::vector<std::string_view> names{};
  Node() = default;
  Node keep(std::string_view name) && {
    this.names.push_back(name);
    return std::move(this);
  }
  std::string_view other(std::string_view name) { return name; }
};
enum class Text { none, some(std::string_view value) };
interface Shape { bool check(); };
class Label : public Shape {
  Text text;
public:
  Label(Text text) : text(text) {}
  bool check() override { return true; }
};
std::unique_ptr<Shape> hide<T>(std::unique_ptr<T> object) {
  return std::upcast_unique<Shape, T>(std::move(object));
}
bool fixed() {
  auto shape = hide<Label>(std::make_unique<Label>(Text::some("text")));
  return shape->check();
}
bool borrowed() {
  std::string owner{"text"};
  auto shape = hide<Label>(std::make_unique<Label>(Text::some(owner.view())));
  return shape->check();
}
std::size_t alive() {
  std::string owner{"text"};
  return Node().keep(owner.view()).names.size();
}
std::size_t dead() {
  mut Node node{};
  { std::string owner{"text"}; node = Node().keep(owner.view()); }
  return node.names.size();
}
int main() {
  return fixed() && borrowed() && alive() == dead() &&
                 Node().other("text") == "text"
             ? 0
             : 1;
}
)",
               {{"Node::keep", accepted},
                {"Node::other", rejected, "must outlive"},
                {"hide", accepted},
                {"fixed", accepted},
                {"borrowed", rejected, "conflicts with a borrow"},
                {"alive", accepted},
                {"dead", rejected, "conflicts with a borrow"}}) != 0;
}

// A call through an erased callable is not covered yet. The library's part of
// it is unsupported, and says nothing false about the program's.
GTI_UNIT_TEST(region_check_erased_calls) {
  return check("erased calls", R"(
import std.functional;
import std.string;
import std.vector;
void add(mut std::vector<std::string_view>& list, std::string_view text) {
  list.push_back(text);
}
void run<X, Y>(std::function<void(mut X&, Y)>& target, mut X& x, Y y) {
  target(x, y);
}
int main() {
  std::function<void(mut std::vector<std::string_view>&, std::string_view)>
      target{add};
  std::string owner = "ab";
  mut std::vector<std::string_view> list{};
  run(target, list, owner.view());
  return list[0u64].size() == 2u64 ? 0 : 1;
}
)",
               {{"add", accepted},
                {"run", accepted},
                {"main", accepted},
                {"function::__gti_operator_call", accepted},
                {"function_model::invoke", accepted}}) +
             // What the callable stores is charged to the call that lent it.
             check("an erased call that keeps a view of an ended text", R"(
import std.functional;
import std.string;
import std.vector;
void add(mut std::vector<std::string_view>& list, std::string_view text) {
  list.push_back(text);
}
int main() {
  std::function<void(mut std::vector<std::string_view>&, std::string_view)>
      target{add};
  mut std::vector<std::string_view> list{};
  { std::string owner = "ab"; target(list, owner.view()); }
  return list[0u64].size() == 2u64 ? 0 : 1;
}
)",
                   {{"add", accepted}, {"main", rejected}}, {}, {}, true) !=
         0;
}

// A closure's result can borrow what the closure captured. Its signature says
// that the result lives as long as the parameter, so the caller has to provide
// that for the captured variable.
GTI_UNIT_TEST(region_check_closure_returns_capture) {
  return check("a closure that returns what it captured", R"(
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int ended() {
  int g = 1;
  mut V<_> keep{g};
  {
    int k = 2;
    auto l = [&k](int& x) -> int& { return k; };
    keep = V<_>(l(g));
  }
  return keep.n;
}
int changed() {
  int g = 1;
  mut int k = 2;
  auto l = [&k](int& x) -> int& { return k; };
  int& r = l(g);
  k = 3;
  return r;
}
int used() {
  int g = 1;
  int k = 2;
  auto l = [&k](int& x) -> int& { return k; };
  int& r = l(g);
  return r;
}
int parameterUsed() {
  int g = 1;
  mut V<_> keep{g};
  {
    int k = 2;
    auto l = [&k](int& x) -> int& { return x; };
    keep = V<_>(l(g));
  }
  return keep.n;
}
int main() { return 0; }
)",
               {{"ended", rejected, "the end of its storage"},
                {"changed", rejected, "an assignment"},
                {"used", accepted},
                {"parameterUsed", accepted}},
               {}, {}, true) +
             check("the same in other forms", R"(
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
T& through<F, T>(F f, T& x) { return f(x); }
int referenceEnded() {
  int g = 1;
  mut V<_> keep{g};
  {
    int k = 2;
    int& q = k;
    auto l = [&q](int& x) -> int& { return q; };
    keep = V<_>(l(g));
  }
  return keep.n;
}
int genericEnded() {
  int g = 1;
  mut V<_> keep{g};
  {
    int k = 2;
    keep = V<_>(through([&k](int& x) -> int& { return k; }, g));
  }
  return keep.n;
}
int genericUsed() {
  int g = 1;
  int k = 2;
  V<_> keep = V<_>(through([&k](int& x) -> int& { return k; }, g));
  return keep.n;
}
T& returned<T>(T t, T& other) {
  T k = t;
  auto l = [&k](T& x) -> T& { return k; };
  return l(other);
}
int mutableChanged() {
  mut int k = 2;
  mut auto l = [mut &k](mut int& x) -> mut int& { return k; };
  mut int g = 1;
  mut int& r = l(g);
  k = 3;
  r = 4;
  return k;
}
int mutableUsed() {
  mut int k = 2;
  {
    mut auto l = [mut &k](mut int& x) -> mut int& { return k; };
    mut int g = 1;
    mut int& r = l(g);
    r = 4;
  }
  k = 3;
  return k;
}
int nestedEnded() {
  int g = 1;
  mut V<_> keep{g};
  {
    int k = 2;
    auto outer = [&k](int& x) -> int& {
      auto inner = [&k](int& y) -> int& { return k; };
      return inner(x);
    };
    keep = V<_>(outer(g));
  }
  return keep.n;
}
int main() {
  int g = 1;
  return returned<int>(1, g);
}
)",
                   {{"referenceEnded", rejected, "the end of its storage"},
                    {"through", rejected, "must outlive the result's"},
                    {"genericEnded", accepted},
                    {"genericUsed", accepted},
                    {"returned", rejected, "the end of its storage"},
                    {"mutableChanged", rejected, "an assignment"},
                    {"mutableUsed", accepted},
                    {"nestedEnded", unsupported}},
                   {}, {}, true) !=
         0;
}

// An unwritten result of a closure comes from whatever its body returns: an
// argument, a capture, or the closure itself. Nothing else has to live on.
GTI_UNIT_TEST(region_check_closure_result_source) {
  return check("the source of a closure's result", R"(
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int argumentEnded() {
  int k = 2;
  mut V<_> keep{k};
  {
    int g = 1;
    auto l = [&k](int& x) -> int& { return k; };
    keep = V<_>(l(g));
  }
  return keep.n;
}
int argumentChanged() {
  int k = 2;
  mut int g = 1;
  auto l = [&k](int& x) -> int& { return k; };
  V<_> keep = V<_>(l(g));
  g = 3;
  return keep.n;
}
int captureEnded() {
  int g = 1;
  mut V<_> keep{g};
  {
    int k = 2;
    auto l = [&k](int& x) -> int& { return k; };
    keep = V<_>(l(g));
  }
  return keep.n;
}
int otherCaptureEnded() {
  int g = 1;
  mut V<_> keep{g};
  {
    int k = 2;
    auto l = [&k](int& x) -> int& { return x; };
    keep = V<_>(l(g));
  }
  return keep.n;
}
int takenArgumentEnded() {
  int k = 2;
  mut V<_> keep{k};
  {
    int g = 1;
    auto l = [&k](int& x) -> int& { return x; };
    keep = V<_>(l(g));
  }
  return keep.n;
}
int ownedUsed() {
  int k = 2;
  mut V<_> keep{k};
  auto l = [k](int& x) -> int& { return k; };
  {
    int g = 1;
    keep = V<_>(l(g));
  }
  return keep.n;
}
int ownedEnded() {
  int g = 1;
  mut V<_> keep{g};
  {
    int k = 2;
    auto l = [k](int& x) -> int& { return k; };
    keep = V<_>(l(g));
  }
  return keep.n;
}
class Box {
public:
  mut int own = 4;
  Box() = default;
  int& via() { auto l = [&this]() -> int& { return this.own; }; return l(); }
  int read() { auto l = [&this]() -> int& { return this.own; }; return l(); }
};
int alive() { Box b{}; return b.via() - 4; }
int readAlive() { Box b{}; return b.read() - 4; }
int gone() {
  int g = 1;
  mut V<_> keep{g};
  {
    Box b{};
    keep = V<_>(b.via());
  }
  return keep.n;
}
int main() { return 0; }
)",
               {{"argumentEnded", accepted},
                {"argumentChanged", accepted},
                {"captureEnded", rejected, "the end of its storage"},
                {"otherCaptureEnded", accepted},
                {"takenArgumentEnded", rejected, "the end of its storage"},
                {"ownedUsed", accepted},
                {"ownedEnded", rejected, "the end of its storage"},
                {"Box::via", accepted},
                {"alive", accepted},
                {"Box::read", accepted},
                {"readAlive", accepted},
                {"gone", rejected, "the end of its"}},
               {}, {}, true) != 0;
}

GTI_UNIT_TEST(region_check_closure_result_forms) {
  return check("more results of closures", R"(
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int noParameterEnded() {
  int g = 1;
  mut V<_> keep{g};
  {
    int k = 2;
    auto l = [&k]() -> int& { return k; };
    keep = V<_>(l());
  }
  return keep.n;
}
int noParameterUsed() {
  int k = 2;
  auto l = [&k]() -> int& { return k; };
  V<_> keep = V<_>(l());
  return keep.n;
}
int roundEnded() {
  int g = 1;
  mut V<_> keep{g};
  mut int sum = 0;
  for (mut int i = 0; i < 3; i += 1) {
    sum += keep.n;
    int k = i;
    auto l = [&k](int& x) -> int& { return k; };
    keep = V<_>(l(g));
  }
  return sum;
}
int roundUsed() {
  int g = 1;
  int k = 2;
  mut V<_> keep{g};
  mut int sum = 0;
  for (mut int i = 0; i < 3; i += 1) {
    sum += keep.n;
    int x = i;
    auto l = [&k](int& x) -> int& { return k; };
    keep = V<_>(l(x));
  }
  return sum;
}
class M<lifetime a> { public: mut int&<a> n; M(mut int&<a> n) : n(n) {} };
int ownerChanged() {
  mut int k = 2;
  mut auto l = [mut &k]() -> mut int& { return k; };
  mut M<_> kept = M<_>(l());
  k = 5;
  kept.n = 4;
  return k;
}
int ownerUnchanged() {
  mut int k = 2;
  mut auto l = [mut &k]() -> mut int& { return k; };
  mut M<_> kept = M<_>(l());
  kept.n = 4;
  return k;
}
int main() { return 0; }
)",
               {{"noParameterEnded", rejected, "the end of its storage"},
                {"noParameterUsed", accepted},
                {"roundEnded", rejected, "the end of its storage"},
                {"roundUsed", accepted},
                {"ownerChanged", rejected, "an assignment"},
                {"ownerUnchanged", accepted}},
               {}, {}, true) != 0;
}

// What a callee keeps is known before its caller is accepted, whichever of them
// comes first, and also if they call each other or the callee has an error.
GTI_UNIT_TEST(region_check_needs_before_callers) {
  return check("needs before callers", R"(
import std.string;
struct Named { mut std::string_view name = ""; Named() {} };
int chainEnded() {
  mut Named h{};
  {
    std::string s{"a text"};
    first(h, s.view());
  }
  return int(h.name.size());
}
void first(mut Named& h, std::string_view t) { second(h, t); }
void second(mut Named& h, std::string_view t) { third(h, t); }
void third(mut Named& h, std::string_view t) { h.name = t; }
void even(mut Named& h, std::string_view t, int d) {
  if (d > 0) { odd(t, h, d - 1); }
}
void odd(std::string_view t, mut Named& h, int d) {
  if (d == 0) { h.name = t; } else { even(h, t, d - 1); }
}
int mutualEnded() {
  mut Named h{};
  {
    std::string s{"a text"};
    even(h, s.view(), 3);
  }
  return int(h.name.size());
}
int mutualUsed() {
  mut Named h{};
  std::string s{"a text"};
  even(h, s.view(), 3);
  return int(h.name.size());
}
void again(mut Named& h, std::string_view t, int d) {
  if (d > 0) { again(h, t, d - 1); } else { h.name = t; }
}
int selfEnded() {
  mut Named h{};
  {
    std::string s{"a text"};
    again(h, s.view(), 3);
  }
  return int(h.name.size());
}
void evenOf<T>(mut Named& h, std::string_view t, T d, int n) {
  if (n > 0) { oddOf<T>(h, t, d, n - 1); }
}
void oddOf<T>(mut Named& h, std::string_view t, T d, int n) {
  if (n == 0) { h.name = t; } else { evenOf<T>(h, t, d, n - 1); }
}
int genericEnded() {
  mut Named h{};
  {
    std::string s{"a text"};
    evenOf<int>(h, s.view(), 1, 3);
  }
  return int(h.name.size());
}
int genericUsed() {
  mut Named h{};
  std::string s{"a text"};
  evenOf<int>(h, s.view(), 1, 3);
  return int(h.name.size());
}
class Keeper {
public:
  Keeper() = default;
  void a(mut Named& h, std::string_view t, int d) {
    if (d > 0) { this.b(h, t, d - 1); }
  }
  void b(mut Named& h, std::string_view t, int d) {
    if (d == 0) { h.name = t; } else { this.a(h, t, d - 1); }
  }
};
int methodEnded() {
  mut Named h{};
  {
    std::string s{"a text"};
    Keeper().a(h, s.view(), 3);
  }
  return int(h.name.size());
}
void wrong(mut Named& h, std::string_view t) {
  h.name = t;
  mut std::string own{"x"};
  std::string_view v = own.view();
  own = std::string("y");
  int n = int(v.size());
}
int rejectedEnded() {
  mut Named h{};
  {
    std::string s{"a text"};
    wrong(h, s.view());
  }
  return int(h.name.size());
}
mut int counter = 0;
void open(mut Named& h, std::string_view t) {
  int& c = counter;
  counter = c + 1;
  h.name = t;
}
int openEnded() {
  mut Named h{};
  {
    std::string s{"a text"};
    open(h, s.view());
  }
  return int(h.name.size());
}
int openUsed() {
  mut Named h{};
  std::string s{"a text"};
  open(h, s.view());
  return int(h.name.size());
}
int main() { return 0; }
)",
               {{"chainEnded", rejected, "the end of its value"},
                {"mutualEnded", rejected, "the end of its value"},
                {"mutualUsed", accepted},
                {"selfEnded", rejected, "the end of its value"},
                {"genericEnded", rejected, "the end of its value"},
                {"genericUsed", accepted},
                {"methodEnded", rejected, "the end of its value"},
                {"wrong", rejected},
                {"rejectedEnded", rejected, "the end of its value"},
                {"open", unsupported},
                {"openEnded", unsupported},
                {"openUsed", unsupported}},
               incompleteFunctions({"open"})) != 0;
}

// What a global holds counts as `static`. A parameter, a local and a captured
// variable have a symbol too, and none of them may pass for a global.
GTI_UNIT_TEST(region_check_local_is_no_global) {
  int globals = 0, locals = 0, captured = 0, wrong = 0;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &,
                           const MirProgram &mir) {
    const auto look = [&](const MirBody &body) {
      for (const MirPlace &place : body.places) {
        const bool global =
            place.root == MirPlaceRootKind::Symbol && place.capture == 0;
        if (place.symbol == 0 || (!global && place.capture == 0 &&
                                  place.root != MirPlaceRootKind::Binding))
          continue;
        ++(global ? globals : place.capture != 0 ? captured : locals);
        const RegionScheme &scheme = schemes.regionScheme(
            {.kind = SchemeOwner::Kind::Variable, .id = place.symbol});
        wrong += scheme.incomplete.has_value() == global;
      }
    };
    for (const MirFunctionInstance &function : mir.functionInstances())
      look(function.body);
    for (const MirLambdaInstance &lambda : mir.lambdaInstances())
      look(lambda.body);
  };
  (void)Frontend(options).analyze(
      std::filesystem::current_path() / "regions.gti", R"(
int number = 3;
class Holder { public: static int kept = 4; };
int sum(int first) {
  int second = first + number + Holder::kept;
  static int third = 5;
  auto add = [&second](int fourth) -> int { return second + fourth; };
  return add(third);
}
int main() { return sum(1); }
)",
      {}, {}, {});
  if (globals < 3 || locals == 0 || captured == 0 || wrong != 0) {
    std::cerr << globals << " globals, " << locals << " locals, " << captured
              << " captured, " << wrong << " wrong\n";
    return 1;
  }
  return 0;
}

// The program keeps a constant for each name in an enum, so a borrow of one can
// be kept forever. A local of the enum's type is a variable like any other.
GTI_UNIT_TEST(region_check_borrowed_enumerator) {
  return check("borrowed enumerators", R"(
enum class Mode { ready, stopped };
Mode& same(Mode& mode) { return mode; }
bool ready(Mode& mode) { return mode == Mode::ready; }
bool passed() { return ready(Mode::ready); }
bool kept() { Mode& mode = same(Mode::stopped); return ready(mode); }
Mode& returned() { return Mode::ready; }
Mode& through() { return same(Mode::ready); }
Mode& local() { Mode mode = Mode::ready; return mode; }
Mode& localThrough() { Mode mode = Mode::ready; return same(mode); }
int main() { return 0; }
)",
               {{"passed", accepted},
                {"kept", accepted},
                {"returned", accepted},
                {"through", accepted},
                {"local", rejected, "the end of its storage"},
                {"localThrough", rejected, "the end of its storage"}},
               {}, {}, true) != 0;
}

// LC-9: a callable for any lifetime can be used as one for a lifetime from
// outside, never the other way.
GTI_UNIT_TEST(region_check_callable_slots) {
  return check("callable slots", R"(
import std.functional;
import std.vector;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int seven = 7;
int read(V<_> v) { return v.n; }
int fixed(V<static> v) { return v.n; }
int& same(int& x) { return x; }
void keep<lifetime a>(mut std::vector<V<a>>& l, V<a> v) { l.push_back(v); }
int v_static() { std::function_ptr<int(V<static>)> f{fixed}; return f(V(seven)); }
int w_static() { std::function_ptr<int(V<static>)> f{fixed}; int k = 1; return f(V(k)); }
int v_any() { std::function_ptr<int(V<static>)> f{read}; return f(V(seven)); }
int w_bound() { std::function_ptr<int(V<_>)> f{fixed}; int k = 1; return f(V(k)); }
int v_out<lifetime a>(std::function_ptr<int(V<a>)> f, V<a> v) { return f(v); }
int w_out<lifetime a>(std::function_ptr<int(V<a>)> f) { int k = 1; return f(V(k)); }
int v_give() { return v_out(std::function_ptr<int(V<_>)>(read), V(seven)); }
int v_auto() { std::function_ptr<int&(int&)> f{same}; auto g = f; int k = 1; int& a = g(k); { int j = 2; int& b = g(j); } return a; }
int w_auto() { std::function_ptr<int(V<static>)> f{fixed}; auto g = f; int k = 1; return g(V(k)); }
int v_keep<lifetime a>(std::function_ptr<void(mut std::vector<V<a>>&, V<a>)> f, V<a> v) { mut std::vector<V<a>> l{}; f(l, v); return l[0].n; }
int w_keep<lifetime a>(std::function_ptr<void(mut std::vector<V<a>>&, V<a>)> f, mut std::vector<V<a>>& l) { int k = 1; f(l, V(k)); return 0; }
std::function_ptr<void(A)> back<A>(std::function_ptr<void(A)> f, A a) { return f; }
class Slot<lifetime a> { public: mut std::function_ptr<int(V<a>)> f; Slot(std::function_ptr<int(V<a>)> f) : f(f) {} };
int v_slot<lifetime a>(std::function_ptr<int(V<a>)> f, V<a> v) { Slot<a> s{f}; return s.f(v); }
int w_slot<lifetime a>(std::function_ptr<int(V<a>)> f, V<a> v) { Slot<a> s{f}; int k = 1; return s.f(V(k)); }
void w_mut(mut std::function_ptr<int(V<_>)>& f) { f = std::function_ptr<int(V<static>)>(fixed); }
void w_grow<lifetime a>(mut std::vector<std::function_ptr<int(V<_>)>>& l, std::function_ptr<int(V<a>)> f) { l.push_back(f); }
int v_vec() { mut std::vector<std::function_ptr<int(V<_>)>> l{}; l.push_back(std::function_ptr<int(V<_>)>(read)); int k = 1; return l[0](V(k)); }
int w_vec() { mut std::vector<std::function_ptr<int(V<static>)>> l{}; l.push_back(std::function_ptr<int(V<static>)>(fixed)); int k = 1; return l[0](V(k)); }
int v_back(std::function_ptr<void(V<_>)> f, V<_> kept) {
  auto g = back(f, kept);
  int k = 1;
  g(V(k));
  return kept.n;
}
int w_back(std::function_ptr<void(V<_>)> f, V<_> kept) {
  auto g = back(f, kept);
  {
    int k = 1;
    g(V(k));
  }
  g(kept);
  return 0;
}
int v_unbacked(std::function_ptr<void(V<_>)> f, V<_> kept) {
  {
    int k = 1;
    f(V(k));
  }
  f(kept);
  return 0;
}
int main() { return 0; }
)",
               {{"v_static", accepted},
                {"w_static", rejected},
                {"v_any", accepted},
                {"w_bound", rejected},
                {"v_out", accepted},
                {"w_out", rejected},
                {"v_give", accepted},
                {"v_auto", accepted},
                {"w_auto", rejected},
                {"v_keep", accepted},
                {"w_keep", rejected},
                {"v_slot", accepted},
                {"w_slot", rejected},
                {"w_mut", rejected, "a callable for one lifetime where"},
                {"w_grow", rejected, "a callable for one lifetime where"},
                {"v_vec", accepted},
                {"w_vec", rejected},
                {"v_back", accepted},
                {"w_back", rejected},
                {"v_unbacked", accepted}});
}

// A generic holder whose type parameter occurs only inside a callable field
// retains the callable's per-call slots rather than its arguments' borrows.
GTI_UNIT_TEST(region_check_generic_callable_holder) {
  return check("generic callable holder", R"(
import std.functional;
import std.utility;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int read(V<_> v) { return v.n; }
class Runner<X> {
  std::function<int(X)> f;
public:
  Runner(std::function<int(X)> f) : f(std::move(f)) {}
  int go(X x) { return this.f(x); }
};
int run() {
  std::function<int(V<_>)> f{read};
  Runner<V<_>> r{std::move(f)};
  { int k = 1; int a = r.go(V(k)); }
  int j = 2;
  return r.go(V(j));
}
int main() { return run(); }
)",
               {{"run", accepted}});
}

// Material fields, explicit outside slots and a generic result tied to its
// input keep their lifetimes even beside a stored callable.
GTI_UNIT_TEST(region_check_generic_callable_holder_rejections) {
  return check("generic callable holder rejections", R"(
import std.functional;
import std.vector;
import std.utility;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int seven = 7;
int read(V<_> v) { return v.n; }
int fixed(V<static> v) { return v.n; }
class Runner<X> {
  std::function<int(X)> f;
public:
  Runner(std::function<int(X)> f) : f(std::move(f)) {}
  int go(X x) { return this.f(x); }
};
class Mixed<X> {
  std::function<int(X)> f;
public:
  mut X kept;
  Mixed(std::function<int(X)> f, X kept) : f(std::move(f)), kept(kept) {}
  int go(X x) { return this.f(x); }
};
class Patterned<int(X)> {
public:
  std::function<int(X)> f;
  mut X kept;
  Patterned(std::function<int(X)> f, X kept) : f(std::move(f)), kept(kept) {}
};
int patternedHolder() {
  std::function<int(V<_>)> f{read};
  mut Patterned<int(V<_>)> r{std::move(f), V(seven)};
  { int k = 1; r.kept = V(k); }
  return r.kept.n;
}
class DelayedMixed<std::vector_element X> {
  std::function<int(X)> f;
public:
  mut std::vector<X> kept{};
  DelayedMixed(std::function<int(X)> f) : f(std::move(f)) {}
  void put(X value) mut { this.kept.push_back(std::move(value)); }
};
int delayedMixedHolder() {
  std::function<int(V<_>)> f{read};
  mut DelayedMixed<V<_>> r{std::move(f)};
  { int k = 1; r.put(V(k)); }
  return r.kept[0].n;
}
int fixedHolder() {
  std::function<int(V<static>)> f{fixed};
  Runner<V<static>> r{std::move(f)};
  int k = 1;
  return r.go(V(k));
}
int mixedHolder() {
  std::function<int(V<_>)> f{read};
  mut Mixed<V<_>> r{std::move(f), V(seven)};
  { int k = 1; r.kept = V(k); }
  return r.kept.n;
}
Runner<X> narrowed<X>(Runner<X> r, X value) { return std::move(r); }
int narrowedHolder() {
  std::function<int(V<_>)> f{read};
  Runner<V<_>> r{std::move(f)};
  int outer = 1;
  auto next = narrowed(std::move(r), V(outer));
  { int inner = 2; int a = next.go(V(inner)); }
  return next.go(V(outer));
}
int main() { return 0; }
)",
               {{"fixedHolder", rejected},
                {"mixedHolder", rejected},
                {"narrowedHolder", rejected},
                {"delayedMixedHolder", rejected},
                {"patternedHolder", rejected}},
               {}, {}, true);
}

// The same through generic code, containers and closures. A generic body that
// calls its argument with its own local needs one for any lifetime.
GTI_UNIT_TEST(region_check_callables_in_generic_code) {
  return check("callables in generic code", R"(
import std.functional;
import std.optional;
import std.vector;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int seven = 7;
int read(V<_> v) { return v.n; }
int fixed(V<static> v) { return v.n; }
int& same(int& x) { return x; }
using Any = std::function_ptr<int(V<_>)>;
using Fix = std::function_ptr<int(V<static>)>;
T pass<T>(T t) { return t; }
int local<F>(F f) { int k = 1; return f(V(k)); }
int twice<F>(F f) { return local<F>(pass(f)); }
int v_pass() { int k = 1; return pass(Any(read))(V(k)); }
int w_pass() { int k = 1; return pass(Fix(fixed))(V(k)); }
int v_local() { return local(Any(read)) + twice(Any(read)); }
int w_local() { return local(Fix(fixed)); }
int w_twice() { return twice(Fix(fixed)); }
int w_relay<lifetime a>(std::function_ptr<int(V<a>)> f) { return local(pass(f)); }
int v_opt<lifetime a>(std::function_ptr<int(V<a>)> f, V<a> v) { std::optional<std::function_ptr<int(V<a>)>> o{f}; return o.value()(v); }
int w_opt<lifetime a>(std::function_ptr<int(V<a>)> f) { std::optional<std::function_ptr<int(V<a>)>> o{f}; int k = 1; return o.value()(V(k)); }
class Hold<T> { public: T t; Hold(T t) : t(t) {} T get() { return this.t; } int run() { int k = 1; return this.t(V(k)); } };
int v_hold() { Hold<Any> h{Any(read)}; return h.run() + h.get()(V(seven)); }
int w_hold() { Hold<Fix> h{Fix(fixed)}; return h.run(); }
int v_hold_get() { Hold<Fix> h{Fix(fixed)}; return h.get()(V(seven)); }
int w_hold_get() { Hold<Fix> h{Fix(fixed)}; int k = 1; return h.get()(V(k)); }
int v_if(bool c) { mut Any f{read}; if (c) { f = Any(read); } int k = 1; return f(V(k)); }
int w_if(bool c) { mut auto f = Any(read); if (c) { f = Fix(fixed); } int k = 1; return f(V(k)); }
int v_closure() { Any f{read}; auto g = [f](int x) -> int { return f(V(x)); }; return g(3); }
int w_closure() { Fix f{fixed}; auto g = [f](int& x) -> int { return f(V(x)); }; int k = 1; return g(k); }
int& v_res(std::function_ptr<int&(int&)> f, int& k) { return f(k); }
int main() { return 0; }
)",
               {{"v_pass", accepted},
                {"w_pass", rejected},
                {"v_local", accepted},
                {"w_local", rejected, "a callable for one lifetime where"},
                {"w_twice", rejected, "a callable for one lifetime where"},
                {"w_relay", rejected, "a callable for one lifetime where"},
                {"v_opt", accepted},
                {"w_opt", rejected},
                {"v_hold", accepted},
                {"w_hold", rejected, "a callable for one lifetime where"},
                {"v_hold_get", accepted},
                {"w_hold_get", rejected},
                {"v_if", accepted},
                {"w_if", rejected},
                {"v_closure", accepted},
                {"w_closure", rejected},
                {"v_res", accepted}});
}

// A generic function that calls a closure with two lifetimes. A closure that
// keeps what it is given needs them to be one, and the shorter one ends first.
GTI_UNIT_TEST(region_check_closure_called_twice) {
  return check("a closure called twice", R"(
import std.vector;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int both<F>(mut F f, V<_> x) {
  int a = f(x);
  {
    int k = 2;
    int b = f(V(k));
  }
  return a;
}
int bothKept<F>(mut F f, V<_> x) {
  int a = f(x);
  {
    int k = 2;
    int b = f(V(k));
  }
  return a;
}
int reads(V<_> x) { return both([](V<_> v) -> int { return v.n; }, x); }
int keeps(V<_> x) {
  mut std::vector<V<_>> kept{};
  int a = bothKept([mut &kept](V<_> v) -> int {
    kept.push_back(v);
    return v.n;
  }, x);
  return kept[1].n;
}
int main() { return 0; }
)",
               {{"reads", accepted},
                {"both", accepted},
                {"bothKept", rejected, "the end of its storage"}},
               {}, {}, true) != 0;
}

// A callable that lives longer than what it is called with: right if each call
// chooses the lifetime. If its type has one, its destructor could use that.
GTI_UNIT_TEST(region_check_callable_before_owner) {
  return check(
      "callable before owner", R"(
import std.functional;
import std.string;
import std.utility;
import std.vector;
int size(std::string_view text) { return int(text.size()); }
struct Fixed<T> {
  std::function<int(T)> call;
  mut T first;
  Fixed(std::function<int(T)> call, T first)
      : call(std::move(call)), first(first) {}
};
int use<T>(std::function<int(T)>& f, T x) { return f(x); }
int perCall() {
  std::function<int(std::string_view)> f{size};
  std::string owner = "ab";
  return f(owner.view());
}
int perCallTwice() {
  std::function<int(std::string_view)> f{size};
  mut int sum = 0;
  {
    std::string one = "ab";
    sum += use(f, one.view());
  }
  std::string two = "cd";
  return sum + use(f, two.view());
}
int fixed() {
  std::function<int(std::string_view)> any{size};
  mut Fixed<std::string_view> f{std::move(any), ""};
  std::string owner = "ab";
  f.first = owner.view();
  return use(f.call, f.first);
}
int main() { return 0; }
)",
      {{"perCall", accepted}, {"perCallTwice", accepted}, {"fixed", rejected}});
}

// LC-9: each call through a `std::function` has its own lifetimes, and what the
// function needs beyond the signature is asked where the call is.
GTI_UNIT_TEST(region_check_calls_through_function) {
  return check("calls through a function", R"(
import std.functional;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int read(V<_> v) { return v.n; }
int v_read() { std::function<int(V<_>)> f{read}; int k = 1; { int j = 2; int s = f(V(j)); } return f(V(k)); }
void unsure(std::function<void(int&)>& f, int& k) { f(k); }
int main() { return 0; }
)",
               {{"v_read", accepted}, {"unsure", accepted}}) +
         // The wrong ones share the interface's method with the valid ones.
         // One that needs `static` asks for it at every call.
         check("calls through a function that needs more", R"(
import std.functional;
import std.string;
import std.utility;
import std.string_view;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int seven = 7;
int& same(int& x) { return x; }
V<_> always(int& x) { return V(seven); }
V<a> wrap<lifetime a>(int&<a> x) { return V<a>(x); }
int fixed(V<static> v) { return v.n; }
int fixedRef(int&<static> v) { return v; }
int read(V<_> v) { return v.n; }
int w_lent() {
  std::function<V<_>(int&)> f{wrap}; int j = 1; mut V<_> kept = V(j);
  { int k = 2; kept = f(k); }
  return kept.n;
}
int v_lent() {
  int k = 2; int j = 1; mut V<_> kept = V(j);
  { std::function<V<_>(int&)> f{wrap}; kept = f(k); }
  return kept.n;
}
int v_always() { std::function<V<_>(int&)> f{always}; int k = 1; return f(k).n; }
int w_wrap() {
  std::function<V<_>(int&)> f{wrap}; int j = 1; mut V<_> kept = V(j);
  { int k = 2; kept = f(k); }
  return kept.n;
}
int w_fixed() { std::function<int(V<_>)> f{fixed}; int k = 1; return f(V(k)); }
int w_fixedRef() { std::function<int(int&)> f{fixedRef}; int k = 1; return f(k); }
int w_fixedType() { std::function<int(V<static>)> f{fixed}; int k = 1; return f(V(k)); }
int v_fixedType() { std::function<int(V<static>)> f{fixed}; return f(V(seven)); }
int v_read() { std::function<int(V<_>)> f{read}; int k = 1; { int j = 2; int s = f(V(j)); } return f(V(k)); }
int v_move() { mut std::function<int(V<_>)> f{read}; std::function<int(V<_>)> g{std::move(f)}; int k = 1; return g(V(k)); }
int w_move() { mut std::function<int(V<static>)> f{fixed}; std::function<int(V<static>)> g{std::move(f)}; int k = 1; return g(V(k)); }
int main() { return 0; }
)",
               {{"w_lent", rejected},
                {"w_wrap", rejected},
                {"w_fixed", rejected, "the end of its storage"},
                {"w_fixedRef", rejected, "the end of its storage"},
                {"w_fixedType", rejected},
                {"w_move", rejected}},
               {}, {}, true);
}

// A callable for any lifetime must not become one for a single lifetime where
// an object keeps others: the next call would get what this one put there.
GTI_UNIT_TEST(region_check_shared_callable_slot) {
  return check("shared callable slot", R"(
import std.functional;
import std.memory;
import std.utility;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
interface Slot<A> {
  void put(std::function_ptr<int(A)> f);
};
class Kept<A> : public Slot<A> {
  mut std::function_ptr<int(A)>* at = nullptr;
public:
  Kept(mut std::function_ptr<int(A)>* at) : at(at) {}
  void put(std::function_ptr<int(A)> f) override { unsafe { *this.at = f; } }
};
interface Call<A> { int call(A x); };
class Plain<A> : public Call<A> {
  std::function_ptr<int(A)> f;
public:
  Plain(std::function_ptr<int(A)> f) : f(f) {}
  int call(A x) override { return this.f(x); }
};
class Shared<R(A)> {
public:
  std::unique_ptr<Slot<A>> slot;
  Shared(std::unique_ptr<Slot<A>> slot) : slot(std::move(slot)) {}
};
class Simple<R(A)> {
public:
  std::unique_ptr<Call<A>> slot;
  Simple(std::unique_ptr<Call<A>> slot) : slot(std::move(slot)) {}
};
int swap<T>(Shared<int(T)>& s, T x) { return 1; }
int call<T>(Simple<int(T)>& s, T x) { return 1; }
int changed<lifetime a>(Shared<int(V<_>)>& s, V<a> x) { return swap(s, x); }
int called<lifetime a>(Simple<int(V<_>)>& s, V<a> x) { return call(s, x); }
Shared<int(V<_>)> keeping(mut std::function_ptr<int(V<_>)>* at) {
  std::unique_ptr<Slot<V<_>>> slot =
      std::upcast_unique<Slot<V<_>>, Kept<V<_>>>(std::make_unique<Kept<V<_>>>(at));
  return Shared<int(V<_>)>(std::move(slot));
}
Simple<int(V<_>)> simple(std::function_ptr<int(V<_>)> f) {
  std::unique_ptr<Call<V<_>>> slot =
      std::upcast_unique<Call<V<_>>, Plain<V<_>>>(std::make_unique<Plain<V<_>>>(f));
  return Simple<int(V<_>)>(std::move(slot));
}
int main() { return 0; }
)",
               {{"changed", rejected, "a callable for one lifetime where"},
                {"called", accepted}});
}

// A temporary without a destructor ends where its own full expression does: on
// every way out of it, and not with a statement that a macro runs inside it.
GTI_UNIT_TEST(region_check_full_expressions) {
  return check("full expressions", R"(
class V<lifetime a> { public: int&<a> p; V(int&<a> p) : p(p) {} };
class Plain {
public:
  int n;
  Plain(int n) : n(n) {}
  V<_> view(int by) { return V<_>(this.n); }
  int size(int by) { return this.n + by; }
};
int sum(V<_> view, int by) { return view.p + by; }
V<a> after<lifetime a>(V<a> view, int by) { return view; }
expected<int, int> check(int x) {
  if (x > 5) { return unexpected<int>(1); }
  return x;
}
#macro int inner(int by) {
  int here = by;
  int& alias = here;
  return alias;
}
#macro int dies(int by) {
  V<_> kept = Plain(by).view(by);
  return kept.p;
}
expected<int, int> kept() {
  V<_> kept = Plain(4).view(?check(1));
  return kept.p;
}
expected<int, int> keptAfterTwo() {
  V<_> kept = Plain(4).view(?check(1) + ?check(2));
  return kept.p;
}
expected<int, int> used() { return sum(Plain(4).view(2), ?check(1)); }
expected<int, int> usedInTry() { return ?check(sum(Plain(4).view(1), 2)); }
expected<int, int> keptBehindOr(bool b) {
  V<_> kept = Plain(4).view(b || ?check(1) > 0 ? 1 : 2);
  return kept.p;
}
expected<int, int> keptInLoop() {
  int k = 1;
  mut V<_> kept{k};
  for (mut int i = 0; i < 2; ++i) {
    kept = Plain(4).view(?check(i));
    if (i == 0) { continue; }
    break;
  }
  return kept.p;
}
int chosen(bool b) {
  V<_> kept = Plain(4).view(b ? 1 : 2);
  return kept.p;
}
int besideMacro() { return sum(Plain(4).view(1), inner!(2)); }
int afterMacro() {
  V<_> kept = Plain(4).view(inner!(2));
  return kept.p;
}
int insideMacro() { return dies!(2); }
int field() {
  V<_> kept = V<_>(Plain(4).n);
  return kept.p;
}
expected<int, int> fieldAfterTwo() {
  V<_> kept = after(V<_>(Plain(4).n), ?check(1) + ?check(2));
  return kept.p;
}
expected<int, int> fieldInLoop() {
  int k = 1;
  mut V<_> kept{k};
  for (mut int i = 0; i < 2; ++i) {
    kept = after(V<_>(Plain(4).n), ?check(i));
    if (i == 0) { continue; }
    break;
  }
  return kept.p;
}
int fieldAfterMacro() {
  V<_> kept = after(V<_>(Plain(4).n), inner!(2));
  return kept.p;
}
expected<int, int> fieldUsed() {
  return sum(after(V<_>(Plain(4).n), ?check(1)), inner!(2));
}
int main() {
  [[discard]] kept();
  [[discard]] keptAfterTwo();
  [[discard]] keptBehindOr(true);
  [[discard]] keptInLoop();
  [[discard]] used();
  [[discard]] usedInTry();
  [[discard]] fieldAfterTwo();
  [[discard]] fieldInLoop();
  [[discard]] fieldUsed();
  return chosen(true) + besideMacro() + afterMacro() + insideMacro() +
         field() + fieldAfterMacro();
}
)",
               {{"kept", rejected, "the end of its value"},
                {"keptAfterTwo", rejected, "the end of its value"},
                {"keptBehindOr", rejected, "the end of its value"},
                {"keptInLoop", rejected, "the end of its value"},
                {"used", accepted},
                {"usedInTry", accepted},
                {"chosen", rejected, "the end of its value"},
                {"besideMacro", accepted},
                {"afterMacro", rejected, "the end of its value"},
                {"insideMacro", rejected, "the end of its value"},
                {"field", rejected, "the end of its storage"},
                {"fieldAfterTwo", rejected, "the end of its storage"},
                {"fieldInLoop", rejected, "the end of its storage"},
                {"fieldAfterMacro", rejected, "the end of its storage"},
                {"fieldUsed", accepted}},
               {}, {}, true) != 0;
}

// The same where only one way through an expression makes the temporary. Its
// end is on every way, and says nothing about a borrow that was never made.
GTI_UNIT_TEST(region_check_conditional_temporaries) {
  return check("temporaries made on one way", R"(
class V<lifetime a> { public: int&<a> p; V(int&<a> p) : p(p) {} };
class Plain {
public:
  int n;
  Plain(int n) : n(n) {}
  V<_> view(int by) { return V<_>(this.n); }
  V<_> also(bool by) { return V<_>(this.n); }
  V<_> with(Plain by) { return V<_>(this.n); }
};
class Loud { public: int n; Loud(int n) : n(n) {} ~Loud() { int gone = this.n; } V<_> view(int by) { return V<_>(this.n); } };
expected<int, int> check(int x) { if (x > 5) { return unexpected<int>(1); } return x; }
bool test(int x) { return x > 2; }
bool put<lifetime a>(mut V<a>& into, V<a> v) { into = v; return true; }
int read(V<_> v) { return v.p; }
V<a> after<lifetime a>(V<a> v, int by) { return v; }
expected<int, int> okArg() { int got = read(Plain(4).view(?check(1))); return got; }
expected<int, int> okTwo() { int got = read(Plain(4).view(?check(1) + ?check(2))); return got; }
expected<int, int> okLoud() { int got = read(Loud(4).view(?check(1))); return got; }
expected<int, int> okInner() { int got = read(Plain(4).with(Plain(?check(1)))); return got; }
expected<int, int> okShort() { int got = read(Plain(4).also(test(1) && ?check(1) > 0)); return got; }
expected<int, int> okChoice(bool b) { int got = read(Plain(4).view(b ? ?check(1) : 2)); return got; }
expected<int, int> okAssign() { mut int got = 0; got = read(Plain(4).view(?check(1))); return got; }
expected<int, int> okLoop() { mut int got = 0; for (mut int i = 0; i < 2; ++i) { got = read(Plain(4).view(?check(i))); if (i == 1) { break; } else { continue; } } return got; }
int oneAnd(bool b) { bool got = b && read(Plain(4).view(1)) > 0; return got ? 1 : 0; }
int oneAndLoud(bool b) { bool got = b && read(Loud(4).view(1)) > 0; return got ? 1 : 0; }
expected<int, int> oneAndTry(bool b) { bool got = b && read(Plain(4).view(?check(1))) > 0; return got ? 1 : 0; }
int oneArm(bool b) { int got = b ? read(Plain(4).view(1)) : 2; return got; }
int oneArmLoud(bool b) { int got = b ? read(Loud(4).view(1)) : 2; return got; }
expected<int, int> oneArmTry(bool b) { int got = b ? read(Plain(4).view(?check(1))) : 2; return got; }
expected<int, int> twoArmsTry(bool b) { int got = b ? read(Plain(4).view(?check(1))) : read(Loud(5).view(?check(2))); return got; }
expected<int, int> oneLoop(bool b) { int k = 1; mut V<_> kept{k}; mut int got = 0; for (mut int i = 0; i < 3; ++i) { got += b && read(Loud(4).view(?check(i))) > 0 ? read(kept) : 2; kept = V<_>(k); } return got + kept.p; }
int badAnd(bool b) { int k = 1; mut V<_> kept{k}; bool did = b && put(kept, Plain(4).view(1)); return kept.p; }
expected<int, int> badAndTry(bool b) { int k = 1; mut V<_> kept{k}; bool did = b && put(kept, Plain(4).view(?check(1))); return kept.p; }
expected<int, int> badAndLoud(bool b) { int k = 1; mut V<_> kept{k}; bool did = b && put(kept, Loud(4).view(?check(1))); return kept.p; }
expected<int, int> badArmTry(bool b) { int k = 1; mut V<_> kept{k}; bool did = b ? put(kept, Plain(4).view(?check(1))) : false; return kept.p; }
expected<int, int> badAndLoop(bool b) { int k = 1; mut V<_> kept{k}; for (mut int i = 0; i < 2; ++i) { bool did = b && put(kept, Loud(4).view(?check(i))); } return kept.p; }
int oneField(bool b) { bool got = b && read(V<_>(Plain(4).n)) > 0; return got ? 1 : 0; }
expected<int, int> oneFieldTry(bool b) { int got = b ? read(after(V<_>(Plain(4).n), ?check(1))) : 2; return got; }
int badField(bool b) { int k = 1; mut V<_> kept{k}; bool did = b && put(kept, V<_>(Plain(4).n)); return kept.p; }
int main() { return 0; }
)",
               {{"okArg", accepted},
                {"okTwo", accepted},
                {"okLoud", accepted},
                {"okInner", accepted},
                {"okShort", accepted},
                {"okChoice", accepted},
                {"okAssign", accepted},
                {"okLoop", accepted},
                {"oneAnd", accepted},
                {"oneAndLoud", accepted},
                {"oneAndTry", accepted},
                {"oneArm", accepted},
                {"oneArmLoud", accepted},
                {"oneArmTry", accepted},
                {"oneLoop", accepted},
                {"badAnd", rejected, "the end of its value"},
                {"badAndTry", rejected, "the end of its value"},
                {"badAndLoud", rejected, "the end of its value"},
                {"badArmTry", rejected, "the end of its value"},
                {"badAndLoop", rejected, "the end of its value"},
                {"oneField", accepted},
                {"oneFieldTry", accepted},
                {"badField", rejected, "the end of its storage"}},
               {}, {}, true) != 0;
}

// A view of a temporary, kept (`w_`) or only used (`v_`), in each kind of
// statement.
GTI_UNIT_TEST(region_check_temporary_statements) {
  return check("temporaries in every statement", R"(
import std.string;
import std.string_view;
import std.vector;
class V<lifetime a> { public: int&<a> p; V(int&<a> p) : p(p) {} };
class Plain {
public:
  int n;
  Plain(int n) : n(n) {}
  V<_> view(int by) { return V<_>(this.n); }
  int& num() { return this.n; }
};
class Loudp {
public:
  mut int n;
  Loudp(int n) : n(n) {}
  ~Loudp() { this.n = 0; }
  V<_> view(int by) { return V<_>(this.n); }
};
int sum(V<_> view, int by) { return view.p + by; }
expected<int, int> check(int x) { if (x > 5) { return unexpected<int>(1); } return x; }
void store<lifetime a>(mut std::vector<V<a>>& out, V<a> v) { out.push_back(v); }
#macro int inner(int by) { int here = by; return here; }
V<a> w_ret<lifetime a>(int&<a> x) { return Plain(4).view(1); }
int&<a> w_ret_ref<lifetime a>(int&<a> x) { return Plain(4).num(); }
int w_loop() { mut int s = 0; for (mut int i = 0; i < 3; i += 1) { V<_> k = Plain(i).view(1); s += k.p; } return s; }
expected<int, int> w_loop_try() { mut int s = 0; for (mut int i = 0; i < 3; i += 1) { V<_> k = Plain(i).view(?check(i)); s += k.p; } return s; }
int w_and(bool b, bool c) { V<_> k = Plain(4).view(b && c ? 1 : 2); return k.p; }
int w_macro_twice() { V<_> k = Plain(inner!(2)).view(inner!(1)); return k.p; }
int w_assign() { int g = 1; mut V<_> k = V<_>(g); k = Plain(4).view(1); return k.p; }
int w_assign_choice(bool b) { int g = 1; mut V<_> k = V<_>(g); if (b) { k = Plain(4).view(1); } return k.p; }
int w_store() { mut std::vector<V<_>> out{}; store(out, Plain(4).view(1)); return out[0u64].p; }
int w_destructor() { V<_> k = Loudp(4).view(1); return k.p; }
int w_string() { std::string_view sv = std::string("abcdefghijklmnopqrstuvwxyz").view(); return int(sv.size()); }
int w_ref() { int& r = Plain(4).num(); return r; }
int w_while(bool b) { mut int s = 0; while (b) { V<_> k = Plain(4).view(1); s += k.p; break; } return s; }
int w_if(bool b) { int g = 1; mut V<_> k = V<_>(g); if (sum(k = Plain(4).view(1), 1) > 0) { return k.p; } return 0; }
expected<int, int> w_try_after() { V<_> k = Plain(?check(1)).view(2); return k.p; }
int w_nested_block() { int g = 1; mut V<_> k = V<_>(g); { k = Plain(4).view(1); } return k.p; }
int w_lambda() { auto f = []() -> int { V<_> k = Plain(4).view(1); return k.p; }; return f(); }
int w_switch(int x) { int g = 1; mut V<_> k = V<_>(g); switch (x) { case 1: k = Plain(4).view(1); break; default: break; } return k.p; }
int v_same() { return sum(Plain(4).view(1), 2); }
int v_copy() { int k = Plain(4).view(1).p; return k; }
expected<int, int> v_loop() { mut int s = 0; for (mut int i = 0; i < 3; i += 1) { s += sum(Plain(i).view(1), ?check(i)); } return s; }
int v_choice(bool b) { int k = b ? sum(Plain(4).view(1), 1) : 2; return k; }
int v_local() { Plain p{4}; V<_> k = p.view(1); return k.p; }
int v_string() { std::string s{"abc"}; std::string_view sv = s.view(); return int(sv.size()); }
int v_macro() { return sum(Plain(inner!(2)).view(inner!(1)), inner!(3)); }
int main() { return 0; }
)",
               {{"w_ret", rejected, "the end of its value"},
                {"w_ret_ref", rejected, "the end of its value"},
                {"w_loop", rejected, "the end of its value"},
                {"w_loop_try", rejected, "the end of its value"},
                {"w_and", rejected, "the end of its value"},
                {"w_macro_twice", rejected, "the end of its value"},
                {"w_assign", rejected, "the end of its value"},
                {"w_assign_choice", rejected, "the end of its value"},
                {"w_store", rejected, "the end of its value"},
                {"w_destructor", rejected, "the end of its value"},
                {"w_string", rejected, "the end of its value"},
                {"w_ref", rejected, "the end of its value"},
                {"w_while", rejected, "the end of its value"},
                {"w_if", rejected, "the end of its value"},
                {"w_try_after", rejected, "the end of its value"},
                {"w_nested_block", rejected, "the end of its value"},
                {"closure 1", rejected, "the end of its value"},
                {"w_switch", rejected, "the end of its value"},
                {"v_same", accepted},
                {"v_copy", accepted},
                {"v_loop", accepted},
                {"v_choice", accepted},
                {"v_local", accepted},
                {"v_string", accepted},
                {"v_macro", accepted}},
               {}, {}, true) != 0;
}

// A destructor below the consumed object, in a base, a field or a type
// argument. `w_free` and `w_pass_deep` are accepted because the function they
// call is not.
GTI_UNIT_TEST(region_check_consumed_forms) {
  return check("consumed objects by form", R"(
import std.memory;
import std.utility;
import std.optional;
struct Box { mut int value; Box(int v) : value(v) {} };
class Quiet<lifetime o> {
public:
  mut Box&<o> direct;
  Quiet(mut Box&<o> direct) : direct(direct) {}
  int&<o> consumed() && { return this.direct.value; }
};
class Self<lifetime o> {
public:
  mut Box&<o> direct;
  Self(mut Box&<o> direct) : direct(direct) {}
  ~Self() { this.direct.value = 97; }
};
class Mid<lifetime o> : public Quiet<o> { public: Mid(mut Box&<o> d) : Quiet<o>(d) {} };
class Deep<lifetime o> : public Mid<o> { public: Deep(mut Box&<o> d) : Mid<o>(d) {} ~Deep() { this.direct.value = 96; } };
class Noisy { public: mut int n = 0; Noisy() {} ~Noisy() { this.n = 1; } };
class WithNoisy<lifetime o> : public Quiet<o> { public: mut Noisy extra{}; WithNoisy(mut Box&<o> d) : Quiet<o>(d) {} };
class Part<lifetime o> { public: mut Box&<o> direct; Part(mut Box&<o> d) : direct(d) {} ~Part() { this.direct.value = 95; } };
class HasPart<lifetime o> {
public:
  mut Part<o> part;
  HasPart(mut Box&<o> d) : part(Part<o>(d)) {}
  int&<o> consumed() && { return this.part.direct.value; }
};
class Wrap<T> { public: mut T inner; Wrap(T inner) : inner(std::move(inner)) {} };
int&<o> free_quiet<lifetime o>(Quiet<o> q) { return q.direct.value; }
int&<o> free_self<lifetime o>(Self<o> q) { return q.direct.value; }
int&<o> free_deep<lifetime o>(Deep<o> q) { return q.direct.value; }
int&<o> pass_quiet<lifetime o>(Quiet<o> q) { return std::move(q).consumed(); }
int w_deep() { mut Box b{3}; int& r = Deep<_>(b).consumed(); return r; }
int w_deep_moved() { mut Box b{3}; mut Deep<_> s{b}; int& r = std::move(s).consumed(); return r; }
int w_haspart() { mut Box b{3}; int& r = HasPart<_>(b).consumed(); return r; }
int w_wrapped() { mut Box b{3}; mut Wrap<Deep<_>> w{Deep<_>(b)}; int& r = std::move(w.inner).consumed(); return r; }
int w_free() { mut Box b{3}; int& r = free_self(Self<_>(b)); return r; }
int v_quiet() { mut Box b{3}; int& r = Quiet<_>(b).consumed(); return r; }
int v_mid() { mut Box b{3}; int& r = Mid<_>(b).consumed(); return r; }
int v_withnoisy() { mut Box b{3}; int& r = WithNoisy<_>(b).consumed(); return r; }
int v_free_quiet() { mut Box b{3}; int& r = free_quiet(Quiet<_>(b)); return r; }
int v_pass_quiet() { mut Box b{3}; int& r = pass_quiet(Quiet<_>(b)); return r; }
int&<o> pass_deep<lifetime o>(Deep<o> q) { return std::move(q).consumed(); }
int w_pass_deep() { mut Box b{3}; int& r = pass_deep(Deep<_>(b)); return r; }
int w_branch(bool c) { mut Box b{3}; mut Deep<_> s{b}; if (c) { int& r = std::move(s).consumed(); return r; } return 0; }
int w_loop() { mut Box b{3}; mut int t = 0; for (mut int i = 0; i < 2; i += 1) { int& r = Deep<_>(b).consumed(); t += r; } return t; }
int w_cond(bool c) { mut Box b{3}; mut Deep<_> d{b}; mut int t = 0; if (c) { int& r = std::move(d).consumed(); t = r; } return t; }
int main() { return 0; }
)",
               {{"free_quiet", accepted},
                {"free_self", rejected, "a destructor"},
                {"free_deep", rejected, "a destructor"},
                {"pass_quiet", accepted},
                {"w_deep", rejected, "a destructor"},
                {"w_deep_moved", rejected, "a destructor"},
                {"w_haspart", rejected, "a destructor"},
                {"w_wrapped", rejected, "a destructor"},
                {"w_free", accepted},
                {"v_quiet", accepted},
                {"v_mid", accepted},
                {"v_withnoisy", accepted},
                {"v_free_quiet", accepted},
                {"v_pass_quiet", accepted},
                {"pass_deep", rejected, "a destructor"},
                {"w_pass_deep", accepted},
                {"w_branch", rejected, "a destructor"},
                {"w_loop", rejected, "a destructor"},
                {"w_cond", rejected, "a destructor"}},
               {}, {}, true) != 0;
}

// A closure whose signature says `static`, called through a type parameter, a
// copy, another closure and beside other arguments. A generic function answers
// for its own call.
GTI_UNIT_TEST(region_check_closure_signatures) {
  return check("lifetimes in the signatures of closures", R"(
import std.string;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
class Sink { public: static mut int last = 0; };
int with_local<F>(F f) { int k = 1; return f(V<_>(k)); }
int with_other<F>(F f) { int k = 1; return f(V<_>(k)); }
int with_text<F>(F f) { std::string s{"abcdefghijklmnopqrstuvwxyz"}; std::string_view<static> w = f(s.view()); return int(w.size()); }
int twice<F>(F f) { F g = f; int k = 1; return g(V<_>(k)); }
int w_generic_param() { return with_local([](V<static> v) -> int { return v.n; }); }
int w_generic_result() { return with_text([](std::string_view v) -> std::string_view<static> { return v; }); }
int w_copy() { int k = 1; auto f = [](V<static> v) -> int { return v.n; }; auto g = f; return g(V<_>(k)); }
int w_copy_generic() { return twice([](V<static> v) -> int { return v.n; }); }
int w_capture_result() { std::string s{"abcdefghijklmnopqrstuvwxyz"}; std::string_view sv = s.view(); auto f = [sv]() -> std::string_view<static> { return sv; }; std::string_view<static> w = f(); return int(w.size()); }
int w_two_params() { int k = 1; int j = 2; auto f = [](V<static> a, V<_> b) -> int { return a.n + b.n; }; return f(V<_>(k), V<_>(j)); }
int w_second_call() { int g = 1; auto f = [](V<static> v) -> int { return v.n; }; int k = 2; return f(V<_>(k)) + 1; }
int w_nested() { int k = 1; auto f = [](V<_> v) -> int { auto h = [](V<_> u) -> int { auto g = [](V<static> w) -> int { return w.n; }; return g(u); }; return h(v); }; return f(V<_>(k)); }
int w_ref_result() { auto f = [](int& x) -> int&<static> { return x; }; int k = 1; int&<static> r = f(k); return r; }
int v_param() { auto f = [](V<_> v) -> int { return v.n; }; int k = 1; return f(V<_>(k)); }
int v_generic() { return with_other([](V<_> v) -> int { return v.n; }); }
int v_copy() { int k = 1; auto f = [](V<_> v) -> int { return v.n; }; auto g = f; return g(V<_>(k)); }
int main() { return 0; }
)",
               {{"with_local", rejected, "the end of its storage"},
                {"with_other", accepted},
                {"with_text", rejected, "the end of its value"},
                {"twice", rejected, "the end of its storage"},
                {"w_generic_param", accepted},
                {"w_generic_result", accepted},
                {"w_copy", rejected, "the end of its storage"},
                {"w_copy_generic", accepted},
                {"w_capture_result", rejected, "the end of its value"},
                {"w_two_params", rejected, "the end of its storage"},
                {"w_second_call", rejected, "the end of its storage"},
                {"w_nested", rejected, "the end of its storage"},
                {"w_ref_result", rejected, "the end of its storage"},
                {"v_param", accepted},
                {"v_generic", accepted},
                {"v_copy", accepted}},
               {}, {}, true) != 0;
}

// What a caller makes and a forwarding function of the library moves on.
GTI_UNIT_TEST(region_check_forwarded_objects) {
  return check("borrowing objects through forwarders", R"(
import std.memory;
import std.optional;
import std.vector;
class P<lifetime a> { public: int&<a> p; P(int&<a> p) : p(p) {} };
class K<lifetime a> {
public:
  mut std::vector<P<a>> items{};
  K() {}
  K(int& x) { this.items.push_back(P<_>(x)); }
  int first() { return this.items[0u64].p; }
};
int uniqueKept() { int k = 1; mut std::unique_ptr<K<_>> keep = std::make_unique<K<_>>(); keep = std::make_unique<K<_>>(K<_>(k)); return keep->first(); }
int uniqueDies() { mut std::unique_ptr<K<_>> keep = std::make_unique<K<_>>(); { int k = 1; keep = std::make_unique<K<_>>(K<_>(k)); } return keep->first(); }
int optionKept() { int k = 1; mut std::optional<K<_>> keep{}; keep.emplace(K<_>(k)); return keep.value().first(); }
int optionDies() { mut std::optional<K<_>> keep{}; { int k = 1; keep.emplace(K<_>(k)); } return keep.value().first(); }
int listKept() { int k = 1; mut std::vector<K<_>> keep{}; keep.emplace_back(K<_>(k)); return keep[0u64].first(); }
int listDies() { mut std::vector<K<_>> keep{}; { int k = 1; keep.emplace_back(K<_>(k)); } return keep[0u64].first(); }
int main() { return uniqueKept() + optionKept() + listKept(); }
)",
               {{"uniqueKept", accepted},
                {"uniqueDies", rejected, "the end of its storage"},
                {"optionKept", accepted},
                {"optionDies", rejected, "the end of its storage"},
                {"listKept", accepted},
                {"listDies", rejected, "the end of its storage"}},
               {}, {}, true) != 0;
}

// These functions take their arguments by value. An object that keeps one keeps
// a borrow of the library's own copy, which ends with the call.
GTI_UNIT_TEST(region_check_forwarded_arguments) {
  return check("borrowed arguments through forwarders", R"(
import std.memory;
import std.optional;
import std.vector;
class P<lifetime a> { public: int&<a> p; P(int&<a> p) : p(p) {} };
class K<lifetime a> {
public:
  mut std::vector<P<a>> items{};
  K() {}
  K(int& x) { this.items.push_back(P<_>(x)); }
  int first() { return this.items[0u64].p; }
};
int uniqueCopied() { int k = 1; std::unique_ptr<K<_>> keep = std::make_unique<K<_>>(k); return keep->first(); }
int optionCopied() { int k = 1; mut std::optional<K<_>> keep{}; keep.emplace(k); return keep.value().first(); }
int listCopied() { int k = 1; mut std::vector<K<_>> keep{}; keep.emplace_back(k); return keep[0u64].first(); }
int main() { return uniqueCopied() + optionCopied() + listCopied(); }
)",
               {{"make_unique", rejected, "the end of its storage"},
                {"optional::emplace", rejected, "the end of its storage"},
                {"construct_owned_at", rejected, "the end of its storage"}},
               {}, {}, true) != 0;
}

// A temporary of an initializer lives until the end of the program or of the
// object, where nothing can still use it.
GTI_UNIT_TEST(region_check_temporary_without_end) {
  return check("temporaries without an end", R"(
class Plain { public: int n; Plain(int n) : n(n) {} int get() { return this.n; } };
class Holder { public: mut int kept = Plain(4).get(); Holder() {} };
int start = Plain(4).get();
int main() { return start - Holder().kept; }
)",
               {{"Holder::fields", accepted},
                {"module", accepted},
                {"main", accepted}}) != 0;
}

// A `thread_local` ends with its thread, so a borrow of one is never `static`.
// Mutable ambient loans meet direct and transitive accesses at their actual
// points. A distinct field or a call after the last use remains valid.
GTI_UNIT_TEST(region_check_mutable_global_effects) {
  return check("direct and transitive mutable globals", R"(
mut int state = 1;
mut int other = 2;
class Fields { public: static mut int left = 1; static mut int right = 2; };
thread_local mut int threadState = 1;
void writeState() { state = 3; }
void writeChain() { writeState(); }
void writeOther() { other = 4; }
void writeRight() { Fields::right = 5; }
void writeThread() { threadState = 6; }
int readState() { return state; }
int writesArgument(int& r) { state = 7; return r; }
int onlyArgument(int& r) { return r; }
int directBad() { int& r = state; state = 3; return r; }
int directGood() { int& r = state; int value = r; state = 3; return value; }
int callBad() { int& r = state; writeChain(); return r; }
int callGood() { int& r = state; int value = r; writeChain(); return value; }
int disjoint() { int& r = state; writeOther(); return r; }
int fieldDisjoint() { int& r = Fields::left; writeRight(); return r; }
int fieldBad() { int& r = Fields::right; writeRight(); return r; }
int sharedRead() { int& r = state; return r + readState(); }
int exclusiveBad() { mut int& r = state; int value = readState(); return r + value; }
int childBad() { int& first = state; int& second = first; writeState(); return second; }
int argumentBad() { return writesArgument(state); }
int argumentGood() { int value = state; return writesArgument(value); }
int argumentOnly() { return onlyArgument(state); }
int threadBad() { int& r = threadState; writeThread(); return r; }
int threadGood() { int& r = threadState; int value = r; writeThread(); return value; }
int recursiveBad(bool again) { static mut int local = 1;
  if (!again) { local = 8; return 0; }
  int& r = local; [[discard]] recursiveBad(false); return r;
}
int recursiveGood(bool again) { static mut int local = 1;
  if (!again) { local = 8; return 0; }
  int& r = local; int value = r; [[discard]] recursiveGood(false); return value;
}
int main() { return directGood() + callGood() + disjoint() + fieldDisjoint() +
  sharedRead() + argumentGood() + argumentOnly() + threadGood() + recursiveGood(true); }
)",
               {{"directBad", rejected},
                {"directGood", accepted},
                {"callBad", rejected},
                {"callGood", accepted},
                {"disjoint", accepted},
                {"fieldDisjoint", accepted},
                {"fieldBad", rejected},
                {"sharedRead", accepted},
                {"exclusiveBad", rejected},
                {"childBad", rejected},
                {"argumentBad", rejected},
                {"argumentGood", accepted},
                {"argumentOnly", accepted},
                {"threadBad", rejected},
                {"threadGood", accepted},
                {"recursiveBad", rejected},
                {"recursiveGood", accepted}},
               {}, {}, true) != 0;
}

// A global-dependent requirement cannot repeatedly publish and retract its
// own recursive input relation. Unrelated acyclic inference still converges.
GTI_UNIT_TEST(region_check_global_inference_cycles) {
  return check("recursive global inference revocation", R"(
mut int state = 1;
void need(int&<static> p) {}
void direct(int& p, bool again) {
  need(p); if (again) direct(state, false);
}
void second(int& p, bool again);
void first(int& p, bool again) {
  need(p); if (again) second(state, false);
}
void second(int& p, bool again) { first(p, again); }
void directCaller(int& p) { direct(p, true); }
void directLocalCaller() { int local = 1; direct(local, true); }
void mutualCaller(int& p) { first(p, true); }
void mutualLocalCaller() { int local = 1; first(local, true); }
void acyclic(int& p) { need(p); }
void acyclicCaller(int&<static> p) { acyclic(p); }
void acyclicBad() { int local = 1; acyclic(local); }
int independent() { return 2; }
int main() { return independent(); }
)",
               {{"direct", rejected, "a mutable global"},
                {"first", rejected, "a mutable global"},
                {"second", accepted},
                {"directCaller", accepted},
                {"directLocalCaller", rejected},
                {"mutualCaller", accepted},
                {"mutualLocalCaller", rejected},
                {"acyclic", accepted},
                {"acyclicCaller", accepted},
                {"acyclicBad", rejected},
                {"independent", accepted},
                {"main", accepted}},
               {}, {}, true) != 0;
}

// Global mutable receivers reserve first and activate at the call, exactly as
// local receivers do. Activation must meet previously live shared borrows.
GTI_UNIT_TEST(region_check_global_borrow_activation) {
  return check("global receiver activation", R"(
struct State {
  mut int n = 1;
  State() = default;
  int& look() { return this.n; }
  int read() { return this.n; }
  void set(int value) mut { this.n = value; }
};
mut State state{};
class Statics { public: static mut State state{}; };
thread_local mut State localState{};
void change() { state.set(6); }
int directBad() { int& r = state.look(); state.set(6); return r; }
int directGood() { int& r = state.look(); int value = r; state.set(6); return value; }
int callBad() { int& r = state.look(); change(); return r; }
int callGood() { int& r = state.look(); int value = r; change(); return value; }
int argumentBad() { int& r = state.look(); state.set(r); return r; }
int nestedGood() { state.set(state.read()); return state.n; }
int fieldBad() { int& r = Statics::state.look(); Statics::state.set(6); return r; }
int fieldGood() { int& r = Statics::state.look(); int value = r; Statics::state.set(6); return value; }
int threadBad() { int& r = localState.look(); localState.set(6); return r; }
int threadGood() { int& r = localState.look(); int value = r; localState.set(6); return value; }
int main() { return directGood() + callGood() + nestedGood() + fieldGood() + threadGood(); }
)",
               {{"directBad", rejected},
                {"directGood", accepted},
                {"callBad", rejected},
                {"callGood", accepted},
                {"argumentBad", rejected},
                {"nestedGood", accepted},
                {"fieldBad", rejected},
                {"fieldGood", accepted},
                {"threadBad", rejected},
                {"threadGood", accepted}},
               {}, {}, true) != 0;
}

// Scalar failure detectors do not access globals. Actual calls and cleanup
// reached through their failure successors still contribute their effects.
GTI_UNIT_TEST(region_check_global_failure_detectors) {
  return check("global loans across scalar failure detectors", R"(
namespace numbers { using Number = uint64_t; }
mut int state = 1;
mut int other = 2;
int narrow(int value) { return int(numbers::Number(value)); }
void write(int value) { int converted = int(numbers::Number(value)); state = 3; }
void writeOther(int value) { int converted = int(numbers::Number(value)); other = 4; }
class Cleanup {
public:
  Cleanup() {}
  ~Cleanup() { state = 5; }
};
int withCleanup(int value) { Cleanup cleanup{}; return int(numbers::Number(value)); }
int readOnly(int value) { int& r = state; int converted = narrow(value); return r + converted; }
int exclusive(int value) { mut int& r = state; int converted = narrow(value); return r + converted; }
int explicitWrite(int value) { int& r = state; write(value); return r; }
int disjointWrite(int value) { int& r = state; writeOther(value); return r; }
int cleanupWrite(int value) { int& r = state; [[discard]] withCleanup(value); return r; }
int endedBeforeCleanup(int value) { int& r = state; int result = r;
  [[discard]] withCleanup(value); return result; }
int main() { return readOnly(1) + exclusive(2) +
  disjointWrite(3) + endedBeforeCleanup(4); }
)",
               {{"readOnly", accepted},
                {"exclusive", accepted},
                {"explicitWrite", rejected},
                {"disjointWrite", accepted},
                {"cleanupWrite", rejected},
                {"endedBeforeCleanup", accepted}},
               {}, {}, true) != 0;
}

// A sealed read through an owner witness does not become an ambient write.
// An operation of a container reaches a global only through the code that it
// runs: a read of another global leaves an exclusive borrow alone, and the end
// of an element is what its destructor does.
GTI_UNIT_TEST(region_check_global_read_effect_modes) {
  return check("global loans across unknown reads", R"(
import std.vector;
mut std::vector<int> values{};
mut int state = 1;
int read() { return values[0]; }
void destroy() { values.pop_back(); }
class Loud { public: Loud() {} ~Loud() { state = 2; } };
mut std::vector<Loud> louds{};
void destroyLoud() { louds.pop_back(); }
int same() { return state; }
int sameRead() { mut int& r = state; int v = same(); r = 2; return r + v; }
int destroyedLoud() { int& r = state; destroyLoud(); return r; }
int shared() { int& r = state; int v = read(); return r + v; }
int exclusive() { mut int& r = state; int v = read(); return r + v; }
int ended() { mut int& r = state; int v = r; return v + read(); }
int local() { mut int value = 1; mut int& r = value;
  int v = read(); return r + v; }
int destroyed() { int& r = state; destroy(); return r; }
int main() { return shared() + ended() + local(); }
)",
               {{"shared", accepted},
                {"exclusive", accepted},
                {"sameRead", rejected},
                {"ended", accepted},
                {"local", accepted},
                {"destroyed", accepted},
                {"destroyedLoud", rejected}},
               {}, {}, true) != 0;
}

GTI_UNIT_TEST(region_check_thread_local_borrows) {
  const std::string ends = "the end of the thread that 'name' belongs to";
  return check("borrows of a thread_local", R"(
import std.string;
import std.string_view;
class Text { public: std::string body; Text() : body("held") {} };
class Keep<lifetime a> { public: std::string&<a> r; Keep(std::string&<a> s) : r(s) {} };
thread_local std::string name{"a text of this thread"};
thread_local int count = 7;
thread_local Text held{};
class Named { public: static thread_local int field = 3; };
int size(std::string& s) { return int(s.size()); }
int far(std::string&<static> s) { return int(s.size()); }
std::string&<static> reference() { return name; }
std::string&<static> unnamed(bool b) { if (b) { return name; } return name; }
std::string&<static> throughLocal() { std::string& near = name; std::string&<static> kept = near; return kept; }
std::string_view<static> view() { return name.view(); }
std::string&<static> member() { return held.body; }
int&<static> number() { return count; }
int&<static> staticField() { return Named::field; }
int argument() { return far(name); }
Keep<static> object() { return Keep<static>(name); }
int nearArgument() { return size(name); }
int nearView() { std::string_view v = name.view(); return int(v.size()); }
int nearMember() { std::string& r = held.body; return size(r); }
int nearNumber() { int& r = count; return r; }
int nearObject() { Keep<_> k{name}; return size(k.r); }
int main() {
  return nearArgument() + nearView() + nearMember() + nearNumber() + nearObject();
}
)",
               {{"reference", rejected, ends},
                {"unnamed", rejected, ends},
                {"throughLocal", rejected, ends},
                {"view", rejected, ends},
                {"member", rejected, "thread that 'held'"},
                {"number", rejected, "thread that 'count'"},
                {"staticField", rejected, "thread that 'field'"},
                {"argument", rejected, ends},
                {"object", rejected, ends},
                {"nearArgument", accepted},
                {"nearView", accepted},
                {"nearMember", accepted},
                {"nearNumber", accepted},
                {"nearObject", accepted}},
               {}, {}, true) != 0;
}

// A scope ends its tasks before it returns, so they borrow like any call. The
// front end gives a thread of its own only tasks that borrow nothing.
GTI_UNIT_TEST(region_check_thread_tasks) {
  return check(
      "thread tasks", R"(
import std.string;
import std.thread;
int shared = 5;
void need(int&<static> p) {}
class Set { mut int& out; int v; public: Set(mut int& out, int v) : out(out), v(v) {} void operator()() mut { this.out = this.v; } };
class Need { int& in; public: Need(int& in) : in(in) {} void operator()() mut { need(this.in); } };
class Named<lifetime a> { int&<a> in; public: Named(int&<a> in) : in(in) {} void operator()() mut { need(this.in); } };
int apart() { mut int a = 1; mut int b = 2; auto d = std::parallel_invoke(Set(a, 3), Set(b, 4)); return a + b; }
int same() { mut int a = 1; auto d = std::parallel_invoke(Set(a, 3), Set(a, 4)); return a; }
int seen() { mut int a = 1; int& old = a; auto d = std::parallel_invoke(Set(a, 3)); return old; }
int fixed() { auto d = std::parallel_invoke(Need(shared)); return 0; }
int fixedLocal() { int k = 1; auto d = std::parallel_invoke(Need(k)); return 0; }
int named() { auto d = std::parallel_invoke(Named(shared)); return 0; }
int aloneResult() { mut std::thread_result<int> r{}; auto ok = r.start([]() -> int { return 4; }); auto v = r.join(); return 0; }
int alone() { auto t = std::thread::start([s = std::string("a text")]() -> void { auto n = s.size(); }); return 0; }
int main() { return 0; }
)",
      {{"apart", accepted},
       {"same", rejected},
       {"seen", rejected},
       {"fixed", accepted},
       {"fixedLocal", rejected},
       {"named", accepted},
       {"Named::__gti_operator_call", rejected, "'a' must outlive static"},
       {"alone", accepted},
       {"aloneResult", accepted}},
      {}, {}, true);
}

// What a consumed object borrowed may leave a consuming method. The caller,
// who destroys the object, answers for a destructor that may still use it.
GTI_UNIT_TEST(region_check_consumed_objects) {
  return check("consumed objects", R"(
import std.memory;
import std.utility;
struct Box { mut int value; Box(int v) : value(v) {} };
class Quiet<lifetime o> {
protected:
  mut Box&<o> direct;
  mut int own = 0;
public:
  Quiet(mut Box&<o> direct) : direct(direct) {}
  int&<o> consumed() && { return this.direct.value; }
  int&<o> inside() && { return this.own; }
};
class Loud<lifetime o> : public Quiet<o> {
public:
  Loud(mut Box&<o> direct) : Quiet<o>(direct) {}
  ~Loud() { this.direct.value = 99; }
};
class Reader<lifetime o> {
  Box&<o> direct;
public:
  Reader(Box&<o> direct) : direct(direct) {}
  ~Reader() { int last = this.direct.value; }
  int&<o> consumed() && { return this.direct.value; }
};
class Inner<lifetime o> {
public:
  mut Box&<o> direct;
  Inner(mut Box&<o> direct) : direct(direct) {}
  ~Inner() { this.direct.value = 98; }
};
class Outer<lifetime o> {
  mut Inner<o> inner;
public:
  Outer(mut Box&<o> direct) : inner(Inner<o>(direct)) {}
  int&<o> consumed() && { return this.inner.direct.value; }
};
class Ref<lifetime a> {
public:
  mut Box&<a> direct;
  Ref(mut Box&<a> direct) : direct(direct) {}
};
class Two<lifetime a, lifetime b> {
  mut Ref<a>&<b> far;
public:
  Two(mut Ref<a>&<b> far) : far(far) {}
  int&<b> near() && { return this.far.direct.value; }
  int&<a> wide() && { return this.far.direct.value; }
};
class LoudTwo<lifetime a, lifetime b> : public Two<a, b> {
public:
  LoudTwo(mut Ref<a>&<b> far) : Two<a, b>(far) {}
  ~LoudTwo() {}
};
class Owner<lifetime o> {
  mut std::unique_ptr<Ref<o>> item;
public:
  Owner(std::unique_ptr<Ref<o>> item) : item(std::move(item)) {}
  int&<o> pointed() && { return this.item->direct.value; }
};
enum class Maybe<lifetime a> { none, some(Ref<a> value) };
class Hold<lifetime o> {
  mut Maybe<o> held;
  mut Box&<o> other;
public:
  Hold(Maybe<o> held, mut Box&<o> other)
      : held(std::move(held)), other(other) {}
  int&<o> chosen() && {
    switch (this.held) {
    case Maybe::some(mut auto& r): return r.direct.value;
    case Maybe::none: return this.other.value;
    }
  }
};
class Row<lifetime o> {
  mut Ref<o> cells[1];
public:
  Row(mut Ref<o> cells[1]) : cells(std::move(cells)) {}
  int&<o> element() && { return this.cells[0].direct.value; }
};
class Open<lifetime o> {
  mut Box&<o> direct;
public:
  Open(mut Box&<o> direct) : direct(direct) {}
  virtual int&<o> consumed() && { return this.direct.value; }
};
class Borrowed<lifetime o> {
  mut Box&<o> direct;
public:
  Borrowed(mut Box&<o> direct) : direct(direct) {}
  int&<o> kept() mut { return this.direct.value; }
};

int quiet() { mut Box b{3}; int& r = Quiet<_>(b).consumed(); return r; }
int loud() { mut Box b{3}; int& r = Loud<_>(b).consumed(); return r; }
int copied() { mut Box b{3}; int k = Loud<_>(b).consumed(); return k; }
int moved() {
  mut Box b{3};
  mut Loud<_> l{b};
  int& r = std::move(l).consumed();
  return r;
}
int movedQuiet() {
  mut Box b{3};
  mut Quiet<_> l{b};
  int& r = std::move(l).consumed();
  return r;
}
int movedCopied() {
  mut Box b{3};
  mut Loud<_> l{b};
  int k = std::move(l).consumed();
  return k;
}
int reader() { Box b{3}; int& r = Reader<_>(b).consumed(); return r; }
int nested() { mut Box b{3}; int& r = Outer<_>(b).consumed(); return r; }
int farther() {
  mut Box b{3};
  mut Ref<_> f{b};
  int& r = LoudTwo<_, _>(f).near();
  return r;
}
int&<a> leaves<lifetime a>(mut Box&<a> b) { return Loud<_>(b).consumed(); }
int&<a> leavesQuiet<lifetime a>(mut Box&<a> b) {
  return Quiet<_>(b).consumed();
}
int main() {
  mut Box b{3};
  mut Ref<_> f{b};
  int first = Two<_, _>(f).near();
  int second = Two<_, _>(f).wide();
  int third = Quiet<_>(b).inside();
  mut Borrowed<_> k{b};
  int fourth = k.kept();
  int fifth = leaves(b) + leavesQuiet(b);
  return quiet() + loud() + copied() + moved() + movedQuiet() +
         movedCopied() + reader() + nested() + farther() + first + second +
         third + fourth + fifth;
}
)",
               {{"Quiet::consumed", accepted},
                {"Quiet::inside", rejected},
                {"Reader::consumed", accepted},
                {"Outer::consumed", accepted},
                {"Two::near", accepted},
                {"Two::wide", rejected},
                {"Owner::pointed", rejected},
                {"Open::consumed", rejected},
                {"Hold::chosen", rejected},
                {"Row::element", rejected},
                {"Borrowed::kept", rejected},
                {"quiet", accepted},
                {"loud", rejected, "a destructor"},
                {"copied", accepted},
                {"moved", rejected, "a destructor"},
                {"movedQuiet", accepted},
                {"movedCopied", accepted},
                {"reader", accepted},
                {"nested", rejected, "a destructor"},
                {"farther", rejected, "a destructor"},
                {"leaves", rejected, "a destructor"},
                {"leavesQuiet", accepted}},
               {}, {}, true) != 0;
}

// A reference field of an enum without a copy takes only the address of its
// argument. The field has its borrow from there on: what the initializer list
// evaluates before it is free, and what comes after it is not.
GTI_UNIT_TEST(region_check_address_for_a_field) {
  const std::string tree = R"(
import std.memory;
import std.utility;
enum Tree { leaf, node(std::unique_ptr<int> value), };
void change(mut Tree& tree) { tree = Tree::leaf; }
void see(const Tree* tree) {}
void look(Tree& tree) {}
)";
  return check("the address for a reference field", tree + R"(
class Whole { mut Tree& tree; public: Whole(mut Tree& tree) : tree((tree)) {} };
class Read { Tree& tree; public: Read(Tree& tree) : tree(tree) {} };
class Earlier {
  Tree* at = nullptr; mut Tree& tree;
public:
  Earlier(mut Tree& tree) : at(&tree), tree(tree) {}
};
class Later {
  mut Tree& tree; Tree* at = nullptr;
public:
  Later(mut Tree& tree) : tree(tree), at(&tree) {}
};
class Inside {
  mut Tree& tree;
public:
  Inside(mut Tree& tree) : tree(tree) { see(&tree); change(this.tree); }
};
class Base { public: mut Tree& tree; Base(mut Tree& tree) : tree(tree) {} };
class Derived : public Base { public: Derived(mut Tree& tree) : Base(tree) {} };
class DerivedInside : public Base {
public:
  DerivedInside(mut Tree& tree) : Base(tree) { see(&tree); change(this.tree); }
};
int lent_before() {
  mut Tree tree = Tree::leaf;
  Tree& other = tree;
  mut Whole whole{tree};
  look(other);
  return 0;
}
int main() {
  mut Tree tree = Tree::leaf;
  { mut Whole one{tree}; }
  { mut Earlier one{tree}; }
  { mut Derived one{tree}; }
  { Read one{tree}; }
  return 0;
}
)",
               {{"Whole::constructor", accepted},
                {"Read::constructor", accepted},
                {"Earlier::constructor", accepted},
                {"Later::constructor", rejected},
                {"Inside::constructor", rejected},
                {"Base::constructor", accepted},
                {"Derived::constructor", accepted},
                {"DerivedInside::constructor", rejected},
                {"lent_before", rejected},
                {"main", accepted}},
               {}, {}, true) +
         // Both fields would have the only mutable borrow.
         check("one argument for two fields", tree + R"(
class Two {
  mut Tree& first; mut Tree& second;
public:
  Two(mut Tree& tree) : first(tree), second(tree) {}
};
int main() { return 0; }
)",
               {{"Two::constructor", rejected}}, {}, {}, true);
}

// MIR has its own list of what a cleanup runs. A destructor in it that the
// lifetimes know nothing of would leave a borrow of the value unchecked.
GTI_UNIT_TEST(region_check_cleanup_without_its_destructor) {
  const std::string source = R"(
import std.memory;
import std.string;
import std.vector;
class Flat { public: std::string_view name; Flat(std::string_view name) : name(name) {} };
class Loud { public: Loud() {} ~Loud() {} };
void loud() { Loud one = Loud(); }
void counted() { std::shared_ptr<int> one = std::make_shared<int>(3); }
int main() {
  mut std::string text{"a text"};
  mut std::shared_ptr<Flat> kept{};
  kept = std::make_shared<Flat>(Flat(text.view()));
  mut std::vector<Flat> list{};
  list.push_back(Flat(text.view()));
  loud();
  counted();
  return 0;
}
)";
  const Edit another = [](const HirProgram &hir, MirProgram &mir) {
    const auto &from = bodyOf(hir, mir, "loud").dropObligations;
    auto &to = const_cast<std::vector<MirDropObligation> &>(
        bodyOf(hir, mir, "counted").dropObligations);
    if (from.empty() || to.empty() || !from.front().dropType.destructor)
      throw std::runtime_error("no cleanup to change");
    for (MirDropObligation &duty : to)
      duty.dropType.destructor = from.front().dropType.destructor;
  };
  return check(
             "cleanups", source,
             {{"loud", accepted}, {"counted", accepted}, {"main", accepted}}) +
         check("a cleanup with another destructor", source,
               {{"loud", accepted},
                {"counted", unsupported,
                 "a type whose destructor the lifetimes do not know of"}},
               another);
}

// The address of a place is a read of it, wherever the place is. For one behind
// a raw pointer, it is a read of the pointer.
GTI_UNIT_TEST(region_check_addresses) {
  return check("addresses", R"(
struct Pair { mut int32_t left = 1; mut int32_t right = 2; Pair() = default; };
mut int32_t counter = 1;
mut Pair both{};

bool local() {
  mut int32_t x = 1;
  mut int32_t& lent = x;
  bool same = &x == &x;
  lent = 2;
  return same;
}
void global() {
  mut int32_t& lent = counter;
  int32_t* at = &counter;
  lent = 2;
}
void global_field() {
  mut int32_t& lent = both.left;
  int32_t* at = &both.left;
  lent = 2;
}
void field() {
  mut Pair p{};
  mut int32_t& lent = p.left;
  int32_t* at = &p.left;
  lent = 2;
}
void whole_of_a_field() {
  mut Pair p{};
  mut int32_t& lent = p.left;
  Pair* at = &p;
  lent = 2;
}
void element(int32_t i) {
  mut int32_t cells[3] = {1, 2, 3};
  mut int32_t& lent = cells[0];
  int32_t* at = &cells[i];
  lent = 2;
}
class Holder {
  mut int32_t own = 1;
public:
  Holder() {}
  void member() mut {
    mut int32_t& lent = this.own;
    int32_t* at = &this.own;
    lent = 2;
  }
};
void behind_a_reference(mut Pair& p) {
  mut int32_t& lent = p.left;
  int32_t* at = &p.left;
  lent = 2;
}
void captured() {
  mut int32_t x = 1;
  mut auto run = [mut &x]() -> void {
    mut int32_t& lent = x;
    int32_t* at = &x;
    lent = 2;
  };
  run();
}
void pointer_itself() {
  mut Pair p{};
  mut Pair* to = &p;
  mut Pair*& lent = to;
  unsafe {
    int32_t* at = &to->left;
  }
  lent = nullptr;
}
void looks() {
  mut int32_t x = 1;
  int32_t& lent = x;
  int32_t* at = &x;
  int32_t seen = lent;
}
void beside() {
  mut Pair p{};
  mut int32_t& lent = p.left;
  int32_t* at = &p.right;
  lent = 2;
}
int main() { return 0; }
)",
               {{"local", rejected, "a read"},
                {"global", rejected, "global storage"},
                {"global_field", rejected, "global storage"},
                {"field", rejected, "a read"},
                {"whole_of_a_field", rejected, "a read"},
                {"element", rejected, "a read"},
                {"Holder::member", rejected, "a read"},
                {"behind_a_reference", rejected, "a read"},
                {"closure 1", rejected, "a read"},
                {"pointer_itself", rejected, "a read"},
                {"looks", accepted},
                {"beside", accepted}}) != 0;
}

// An instruction that names a place without a rule for it is an error, not
// something that borrows nothing.
GTI_UNIT_TEST(region_check_places_without_a_rule) {
  const std::string source = R"(
int make() {
  mut int before = 4;
  int seen = before;
  return seen;
}
int main() { return make(); }
)";
  int failures = check("places as written", source, {{"make", accepted}});
  std::size_t changed = 0;
  const auto edit = [&](bool destination) -> Edit {
    return [&, destination](const HirProgram &hir, MirProgram &mir) {
      for (MirBlock &block : bodyOf(hir, mir, "make").blocks)
        for (MirInstruction &one : block.instructions)
          if (!one.tombstone && one.kind == MirInstructionKind::Load &&
              !one.operands.empty() && one.operands.front().place != 0) {
            if (destination)
              one.destination = one.operands.front().place;
            else
              one.kind = MirInstructionKind::AllocateObject;
            ++changed;
            return;
          }
    };
  };
  failures +=
      check("a destination of a read", source,
            {{"make", unsupported, "with a destination that is not filled"}},
            edit(true));
  failures +=
      check("an operand of an allocation", source,
            {{"make", unsupported, "with a place that nothing accesses"}},
            edit(false));
  if (changed != 2) {
    std::cerr << changed << " instructions changed\n";
    ++failures;
  }
  return failures;
}

// A call through a function pointer gets and gives what its signature says, as
// if nothing were written in it. What the function needs beyond that is lost at
// such a call, so the pointer to it is not judged where it is made.
GTI_UNIT_TEST(region_check_function_pointers) {
  return check("calls through function pointers", R"(
import std.functional;
import std.string;
import std.vector;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int& same(int& x) { return x; }
int&<a> first<lifetime a>(int&<a> x, int& y) { return x; }
mut int& slot(mut int& x) { return x; }
void push<lifetime a>(mut std::vector<V<a>>& list, V<a> v) { list.push_back(v); }
int read(V<_> v) { return v.n; }
int late(V<static> v) { return v.n; }
int count(std::string_view text) { return int(text.size()); }
int v_same() { int k = 1; std::function_ptr<int&(int&)> f{same}; int& r = f(k); return r; }
int w_changed() { mut int k = 1; std::function_ptr<int&(int&)> f{same}; int& r = f(k); k = 2; return r; }
int& w_escape() { int k = 1; std::function_ptr<int&(int&)> f{same}; return f(k); }
int v_both() { int k = 1; int j = 2; std::function_ptr<int&(int&, int&)> f{first}; int& r = f(k, j); return r; }
int w_first() { mut int k = 1; int j = 2; std::function_ptr<int&(int&, int&)> f{first}; int& r = f(k, j); k = 3; return r; }
int w_second() { int k = 1; mut int j = 2; std::function_ptr<int&(int&, int&)> f{first}; int& r = f(k, j); j = 3; return r; }
int n_push() { std::function_ptr<void(mut std::vector<V<_>>&, V<_>)> f{push}; int j = 1; mut std::vector<V<_>> list{}; list.push_back(V(j)); { int k = 2; f(list, V(k)); } return list[0].n; }
int v_slot() { mut int k = 1; std::function_ptr<mut int&(mut int&)> f{slot}; mut int& r = f(k); r = 2; return k; }
int w_slot() { mut int k = 1; std::function_ptr<mut int&(mut int&)> f{slot}; mut int& r = f(k); k = 3; r = 2; return k; }
int v_read() { int k = 1; std::function_ptr<int(V<_>)> f{read}; return f(V(k)); }
int n_late() { int k = 1; std::function_ptr<int(V<_>)> f{late}; return f(V(k)); }
int v_closure() { int k = 1; std::function_ptr<int(V<_>)> f{[](V<_> x) -> int { return x.n; }}; return f(V(k)); }
int n_closure() { std::function_ptr<int(V<_>)> f{[](V<static> x) -> int { return x.n; }}; int k = 1; return f(V(k)); }
int apply(std::function_ptr<int(std::string_view)> f) { std::string s{"abc"}; return f(s.view()); }
int v_argument() { return apply(std::function_ptr<int(std::string_view)>(count)); }
class Table { public: std::function_ptr<int&(int&)> f; Table() : f(std::function_ptr<int&(int&)>(same)) {} int&<a> run<lifetime a>(int&<a> x) { return this.f(x); } };
int v_table() { int k = 1; Table t{}; int& r = t.run(k); return r; }
int w_table() { mut int k = 1; Table t{}; int& r = t.run(k); k = 2; return r; }
int main() { return 0; }
)",
               {{"v_same", accepted},
                {"w_changed", rejected, "an assignment"},
                {"w_escape", rejected, "the end of its storage"},
                {"v_both", accepted},
                {"w_first", rejected, "an assignment"},
                {"w_second", rejected, "an assignment"},
                {"n_push", rejected, "the end of its storage"},
                {"v_slot", accepted},
                {"w_slot", rejected, "an assignment"},
                {"v_read", accepted},
                {"n_late", rejected, "the end of its storage"},
                {"v_closure", accepted},
                {"n_closure", rejected, "the end of its storage"},
                {"apply", accepted},
                {"v_argument", accepted},
                {"v_table", accepted},
                {"w_table", rejected, "an assignment"},
                {"Table::constructor", accepted},
                {"Table::run", accepted},
                {"function_ptr::__gti_operator_call", accepted}},
               {}, {}, true) != 0;
}

// Must-reject and valid pairs through a pointer: an argument that is kept, a
// result that outlives its source, two arguments that change places, and a
// pointer in a field that is called later. What is unsupported is not accepted
// either.
GTI_UNIT_TEST(region_check_function_pointer_pairs) {
  const std::string_view needs = "a callable for one lifetime where";
  const std::string_view related = "relates its own";
  return check("pairs through function pointers", R"(
import std.functional;
import std.vector;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int&<a> first<lifetime a, lifetime b>(int&<a> x, int&<b> y) { return x; }
int&<b> second<lifetime a, lifetime b>(int&<a> x, int&<b> y) { return y; }
int& same(int& x) { return x; }
void push<lifetime a>(mut std::vector<V<a>>& list, V<a> v) { list.push_back(v); }
void look<lifetime a, lifetime b>(mut std::vector<V<a>>& list, V<b> v) { int seen = v.n; }
using Swap = std::function_ptr<for<lifetime a, lifetime b> int&<a>(int&<a>, int&<b>)>;
class Table {
public:
  std::function_ptr<int&(int&)> f;
  Table(std::function_ptr<int&(int&)> f) : f(f) {}
  int&<a> run<lifetime a>(int&<a> x) { return this.f(x); }
};
class Sink {
public:
  std::function_ptr<void(mut std::vector<V<_>>&, V<_>)> put;
  Sink(std::function_ptr<void(mut std::vector<V<_>>&, V<_>)> put) : put(put) {}
};
int v_kept() { std::function_ptr<void(mut std::vector<V<_>>&, V<_>)> f{look}; int j = 1; mut std::vector<V<_>> list{}; list.push_back(V(j)); { int k = 2; f(list, V(k)); } return list[0].n; }
int w_kept() { std::function_ptr<void(mut std::vector<V<_>>&, V<_>)> f{push}; int j = 1; mut std::vector<V<_>> list{}; list.push_back(V(j)); { int k = 2; f(list, V(k)); } return list[0].n; }
int v_past() { int k = 1; std::function_ptr<int&(int&)> f{same}; int& r = f(k); return r; }
int w_past() { int j = 1; mut V<_> kept = V(j); std::function_ptr<int&(int&)> f{same}; { int k = 2; kept = V(f(k)); } return kept.n; }
int v_swapped() { Swap f{first}; int k = 1; mut int j = 2; int& r = f(k, j); j = 3; return r; }
int w_swapped() { Swap f{second}; int k = 1; mut int j = 2; int& r = f(k, j); j = 3; return r; }
int v_field() { Table t{std::function_ptr<int&(int&)>(same)}; int j = 1; mut V<_> kept = V(j); kept = V(t.run(j)); return kept.n; }
int w_field() { Table t{std::function_ptr<int&(int&)>(same)}; int j = 1; mut V<_> kept = V(j); { int k = 2; kept = V(t.run(k)); } return kept.n; }
int v_sink() { Sink s{std::function_ptr<void(mut std::vector<V<_>>&, V<_>)>(look)}; int j = 1; mut std::vector<V<_>> list{}; { int k = 2; s.put(list, V(k)); } return int(list.size()); }
int w_sink() { Sink s{std::function_ptr<void(mut std::vector<V<_>>&, V<_>)>(push)}; int j = 1; mut std::vector<V<_>> list{}; { int k = 2; s.put(list, V(k)); } return int(list.size()); }
int u_made() { auto f = Swap(first); int k = 1; int j = 2; return f(k, j); }
int u_inline() { std::function_ptr<for<lifetime a, lifetime b> int&<a>(int&<a>, int&<b>)> f{first}; int k = 1; int j = 2; return f(k, j); }
int main() { return 0; }
)",
               {{"v_kept", accepted},
                {"w_kept", rejected, "the end of its storage"},
                {"v_past", accepted},
                {"w_past", rejected, "the end of its storage"},
                {"v_swapped", unsupported, related},
                {"w_swapped", unsupported, related},
                {"v_field", accepted},
                {"w_field", rejected, "the end of its storage"},
                {"v_sink", accepted},
                {"w_sink", rejected, needs},
                {"u_made", unsupported, related},
                {"u_inline", unsupported, related}},
               {}, {}, true) != 0;
}

// C calls a native callback with what the callback's signature says. A caller
// can shorten both texts to one lifetime, so `same` and `order` need no more.
GTI_UNIT_TEST(region_check_native_callbacks) {
  const std::string_view needs =
      "a conversion to a callable that cannot say what the function needs";
  return check("signatures of native callbacks", R"(
import std.string;
import std.vector;
using One = (std::string_view) -> int32_t;
using Two = (std::string_view, std::string_view) -> int32_t;
extern "C" { void run_one(One f); void run_two(Two f); }
class Last { public: mut std::string_view<static> text = "none"; Last() {} };
int32_t read(std::string_view s) { return 1; }
int32_t both(std::string_view s, std::string_view t) { return 2; }
int32_t keep(std::string_view<static> s) { mut std::vector<std::string_view<static>> l{}; l.push_back(s); return 3; }
int32_t same<lifetime a>(std::string_view<a> s, std::string_view<a> t) { return 4; }
int32_t order<lifetime a, lifetime b>(std::string_view<a> s, std::string_view<b> t) requires outlives<a, b> { return 5; }
int32_t relates(std::string_view s, std::string_view t) { mut std::vector<std::string_view> l{}; l.push_back(s); l.push_back(t); return 6; }
void v_read() { unsafe { run_one(read); } }
void v_both() { unsafe { run_two(both); } }
void v_relates() { unsafe { run_two(relates); } }
void v_same() { unsafe { run_two(same); } }
void w_keep() { unsafe { run_one(keep); } }
void v_order() { unsafe { run_two(order); } }
int main() { return 0; }
)",
               {{"v_read", accepted},
                {"v_both", accepted},
                {"v_relates", accepted},
                {"v_same", accepted},
                {"w_keep", unsupported, needs},
                {"v_order", accepted}},
               {}, {}, true) != 0;
}

// What is written in a signature is not kept anywhere yet, so it has to say
// the same as one with nothing written, by whatever names.
GTI_UNIT_TEST(region_check_function_pointer_signatures) {
  const std::string_view outside = "names a lifetime from outside";
  return check("signatures of function pointers", R"(
import std.functional;
import std.vector;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
using Same = std::function_ptr<int&(int&)>;
int& same(int& x) { return x; }
int read(V<_> v) { return v.n; }
int apply(Same f) { int k = 1; return f(k); }
int nested(std::function_ptr<int(Same)> f) { return f(Same(same)); }
int v_nested() { return nested(std::function_ptr<int(Same)>(apply)); }
int&<a> deep<lifetime a>(V<a>& v) { return v.n; }
int sink<lifetime a, lifetime r>(V<a>&<r> v) requires outlives<a, r> { return v.n; }
int v_deep() { int k = 1; V<_> v = V<_>(k); std::function_ptr<int&(V<_>&)> f{deep}; return f(v); }
int v_sink() { int k = 1; V<_> v = V<_>(k); std::function_ptr<int(V<_>&)> f{sink}; return f(v); }
int v_named() { int k = 1; std::function_ptr<for<lifetime a> int&<a>(int&<a>)> f{same}; return f(k); }
int w_static() { std::function_ptr<int(V<static>)> f{read}; int k = 1; return f(V(k)); }
int u_related(std::function_ptr<for<lifetime a> void(mut std::vector<V<a>>&, V<a>)> f) { int j = 1; mut std::vector<V<_>> l{}; l.push_back(V(j)); f(l, V(j)); return l[0].n; }
int v_outside<lifetime a>(std::function_ptr<int(V<a>)> f, V<a> v) { return f(v); }
int u_inner(std::function_ptr<for<lifetime a> int(std::function_ptr<int&<a>(int&<a>)>)> f) { return f(Same(same)); }
int main() { return 0; }
)",
               {{"apply", accepted},
                {"nested", accepted},
                {"v_nested", accepted},
                {"v_deep", accepted},
                {"v_sink", accepted},
                {"v_named", accepted},
                {"w_static", rejected, "the end of its storage"},
                {"u_related", unsupported, outside},
                {"v_outside", accepted},
                {"u_inner", unsupported, outside}},
               {}, {}, true) != 0;
}

// LC-7: a requirement about a type argument is checked at every call that
// names one, also if no value has the type. An argument whose lifetimes the
// call doesn't show is not judged. `n_given` shows them with its value, and
// `v_result` with a result whose type names the same parameter.
GTI_UNIT_TEST(region_check_hidden_requirements) {
  const std::string_view hidden =
      "a requirement on a type argument that the call does not show";
  return check("requirements on type arguments", R"(
import std.functional;
int seven = 7;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
class Box<T> { public: T v; Box(T v) : v(v) {} };
void need<T>() requires outlives<T, static> {}
void given<T>(T x) requires outlives<T, static> {}
void order<lifetime a, lifetime b>() requires outlives<a, b> {}
void below<T, lifetime a>(int&<a> x) requires outlives<T, a> {}
class Tool { public: Tool() {} void ask<T>() requires outlives<T, static> {} static void say<T>() requires outlives<T, static> {} };
class Kept<T> { public: int k; Kept() requires outlives<T, static> : k(1) {} };
class Two<A, B> { public: int k; Two() : k(1) {} void take(A a, B b) {} };
Two<T, T> twice<T>() requires outlives<T, static> { return Two<T, T>(); }
V<static> other<T>() requires outlives<T, static> { return V<static>(seven); }
using Same = std::function_ptr<int&(int&)>;
void u_free<T>(T x) { need<T>(); }
void u_nested<T>(T x) { need<Box<T>>(); }
void u_method<T>(T x) { Tool t{}; t.ask<T>(); }
void u_static<T>(T x) { Tool::say<T>(); }
void u_made<T>(T x) { Kept<T> k{}; }
void u_said<T>(T x) requires outlives<T, static> { need<T>(); }
void n_given<T>(T x) { given<T>(x); }
void w_named<lifetime a>(V<a> v) { need<V<a>>(); }
void w_order<lifetime a, lifetime b>(V<a> v, V<b> w) { order<a, b>(); }
void w_made<lifetime a>(V<a> v) { Kept<V<a>> k = Kept<V<a>>(); }
void u_below<T>(T x) { int k = 1; below<T>(k); }
void v_order<lifetime a, lifetime b>(V<a> v, V<b> w) requires outlives<a, b> { order<a, b>(); }
void v_named() { need<V<static>>(); need<int>(); Kept<int> k{}; }
void v_result() { auto t = twice<V<_>>(); V<static> v = V<static>(seven); t.take(v, v); }
void w_result() { auto t = twice<V<_>>(); int k = 1; t.take(V<static>(seven), V<_>(k)); }
void u_other() { V<_> v = other<V<_>>(); }
void u_callable() { auto t = twice<Same>(); }
void x_free() { int k = 1; u_free(V<_>(k)); }
void x_nested() { int k = 1; u_nested(V<_>(k)); }
void x_method() { int k = 1; u_method(V<_>(k)); }
void x_static() { int k = 1; u_static(V<_>(k)); }
void x_said() { int k = 1; u_said(V<_>(k)); }
void v_below() { int k = 1; u_below(V<_>(k)); }
void user() { V<static> v = V<static>(seven); u_free(v); u_nested(v); u_method(v); u_static(v); u_made(v); u_said(v); n_given(v); u_below(v); w_named(v); w_order(v, v); w_made(v); v_order(v, v); }
int main() { user(); return 0; }
)",
               {{"u_free", accepted},
                {"u_nested", accepted},
                {"u_method", accepted},
                {"u_static", accepted},
                {"u_made", unsupported, hidden},
                {"u_said", accepted},
                {"n_given", accepted},
                {"w_named", rejected, "must outlive"},
                {"w_order", rejected, "must outlive"},
                {"w_made", rejected, "must outlive"},
                {"u_below", accepted},
                {"v_order", accepted},
                {"v_named", accepted},
                {"v_result", accepted},
                {"w_result", rejected, "the end of its storage"},
                {"u_other", unsupported, hidden},
                {"u_callable", unsupported, hidden},
                // The body asks its callers, and a wrong one is found.
                {"x_free", rejected, "the end of its storage"},
                {"x_nested", rejected, "the end of its storage"},
                {"x_method", rejected, "the end of its storage"},
                {"x_static", rejected, "the end of its storage"},
                {"x_said", rejected, "the end of its storage"},
                {"v_below", accepted},
                {"user", unsupported}},
               {}, {}, true) != 0;
}

// Whoever calls through a callable sees only its signature. A function whose
// body or signature asks for more is not accepted where it becomes one, also
// if nothing in sight calls it. Each has a twin that asks for nothing.
GTI_UNIT_TEST(region_check_lost_needs) {
  const std::string text = R"(
import std.functional;
import std.string;
class List<lifetime a> {
public:
  mut std::string_view<a> text;
  List() : text("") {}
};
class Look<lifetime a, lifetime b> {
public:
  List<a>&<b> list;
  Look(List<a>&<b> list) : list(list) {}
};
class Kept { public: static mut c_string text = nullptr; };
using Report = (int, c_string) -> void;
using Put = std::function_ptr<void(mut List<_>&, std::string_view)>;
using Show = std::function_ptr<void(std::string_view)>;

// Before their functions, which have to be judged first all the same.
void beforeStores() { Put put{stores}; }
void beforeKeeps() { Report report = keeps; }

void stores(mut List<_>& list, std::string_view text) { list.text = text; }
void reads(mut List<_>& list, std::string_view text) {}
void shares<lifetime a>(mut List<a>& list, std::string_view<a> text) {}
void relates<lifetime a, lifetime b>(mut List<a>& list, std::string_view<b> text)
    requires outlives<b, a> {}
void fixed(std::string_view<static> text) {}
void open(std::string_view text) {}
int nested(Look<_, _>& look) { return 0; }
void keeps(int code, c_string text) { unsafe { Kept::text = text; } }
void passes(int code, c_string text) { keeps(code, text); }
void looks(int code, c_string text) {}

void fromStores() { Put put{stores}; }
void fromReads() { Put put{reads}; }
void fromShares() { Put put{shares}; }
void fromRelates() { Put put{relates}; }
void fromFixed() { Show show{fixed}; }
void fromOpen() { Show show{open}; }
void fromNested() { std::function_ptr<int(Look<_, _>&)> look{nested}; }
void fromStoring() {
  Put put{[](mut List<_>& list, std::string_view text) { list.text = text; }};
}
void fromReading() {
  Put put{[](mut List<_>& list, std::string_view text) {}};
}
void fromKeeps() { Report report = keeps; }
void fromPasses() { Report report = passes; }
void fromLooks() { Report report = looks; }
int main() { return 0; }
)";
  const std::string_view lost = "cannot say what the function needs";
  const std::string_view through = "a body that is not covered";
  return check("lost needs", text,
               {{"stores", accepted},
                {"beforeStores", accepted},
                {"beforeKeeps", unsupported, lost},
                {"fromStores", accepted},
                {"fromReads", accepted},
                {"fromShares", accepted},
                {"fromRelates", accepted},
                {"fromFixed", accepted},
                {"fromOpen", accepted},
                {"fromNested", accepted},
                {"fromStoring", accepted},
                {"fromReading", accepted},
                {"keeps", accepted},
                {"fromKeeps", unsupported, lost},
                {"fromPasses", unsupported, lost},
                {"fromLooks", accepted}},
               {}, {}, true) +
             // Nobody knows what a function needs whose body is not judged.
             check("the needs of a body that is not judged", R"(
import std.functional;
import std.string;
using Show = std::function<void(std::string_view)>;
using Report = (int, c_string) -> void;
class Kept { public: static mut c_string text = nullptr; };
void keeps(int code, c_string text) { unsafe { Kept::text = text; } }
void unsure(Show& show, std::string_view text) { Report report = keeps; }
void convert() { std::function_ptr<void(Show&, std::string_view)> p{unsure}; }
int main() { return 0; }
)",
                   {{"unsure", unsupported},
                    {"function_ptr::constructor", unsupported, through},
                    {"convert", unsupported, through}}) !=
         0;
}

// A body's lifetimes come from the body and from the signatures and published
// relations of what it calls, never from a callee's code. What a call does to
// a global is published as well, so there the callee's code can decide.
GTI_UNIT_TEST(region_check_callee_bodies) {
  const std::string globals = R"(
import std.functional;
import std.string;
class Box { public: mut std::string name; Box() : name("text") {} };
mut Box global{};
mut int count = 0;
)";
  const std::string pointer = R"(
bool read(Box& box, std::function_ptr<void()> fn) {
  std::string_view view = box.name.view();
  fn();
  return view == "text";
}
int main() {
  std::function_ptr<void()> fn{clobber};
  return read(global, fn) ? 0 : 1;
}
)";
  // `read` borrows from its parameter. Whoever lends it the global answers for
  // the call that may change it.
  // A written signature promises the borrow whatever the body returns.
  const std::string written = R"(
int caller() {
  int x = 1; mut int y = 2;
  int& seen = pick(x, y);
  y = 3;
  return seen;
}
int main() { return caller(); }
)";
  const std::vector<Expected> kept = {
      {"pick", accepted}, {"caller", rejected, "conflicts with a borrow"}};
  return check("a pointer to a function that writes the global",
               globals +
                   R"(void clobber() { global.name = std::string("x"); })" +
                   pointer,
               {{"read", accepted}, {"main", rejected, "global storage"}}, {},
               {}, true) +
         check("a pointer to a function that writes something else",
               globals + "void clobber() { count = 1; }" + pointer,
               {{"read", accepted}, {"main", accepted}}) +
         check("a callee that returns either argument",
               "int&<a> pick<lifetime a>(int&<a> x, int&<a> y) "
               "{ if (x == 0) { return x; } return y; }" +
                   written,
               kept) +
         check("a callee that returns the other argument",
               "int&<a> pick<lifetime a>(int&<a> x, int&<a> y) { return x; }" +
                   written,
               kept);
}

// Constructors that nothing calls are checked too (gti#1187).
GTI_UNIT_TEST(region_check_uncalled_constructors) {
  return check("uncalled constructors", R"(
class Plain {
public:
  mut int k = 0;
  Plain() { mut int v = 1; int& q = v; v = 2; this.k = q; }
};
class Holder {
  int& held;
public:
  mut int k = 0;
  Holder(int& x) : held(x) { mut int v = 1; int& q = v; v = 2; this.k = q; }
};
class Shape {
public:
  mut int k = 0;
  Shape() { mut int v = 1; int& q = v; v = 2; this.k = q; }
  virtual int area() { return 0; }
};
class Fine {
public:
  mut int k = 0;
  Fine() { mut int v = 1; int& q = v; this.k = q; v = 2; }
};
int main() { return 0; }
)",
               {{"Plain::constructor", rejected, "conflicts with a borrow"},
                {"Holder::constructor", rejected, "conflicts with a borrow"},
                {"Shape::constructor", rejected, "conflicts with a borrow"},
                {"Fine::constructor", accepted}}) != 0;
}

// Reconstructing the class pattern cannot invent a static result, or
// remove the requirement when the caller actually writes static.
GTI_UNIT_TEST(region_check_specialized_result) {
  return check("specialized result", R"(
struct Callback<R&<environment>(Args...), lifetime environment> {
  R&<environment> value;
  Callback(R&<environment> input) : value(input) {}
};
int read<lifetime a>(int&<a> input) {
  Callback<int&<a>(), a> value{input};
  return value.value;
}
int fixed(int&<static> input) {
  Callback<int&<static>(), static> value{input};
  return value.value;
}
int wrong<lifetime a>(int&<a> input) {
  Callback<int&<static>(), static> value{input};
  return value.value;
}
int main(){return 0;}
)",
               {{"read", accepted},
                {"fixed", accepted},
                {"wrong", rejected, "must outlive static"},
                {"Callback::constructor", accepted}},
               {}, {}, true);
}

// LC-7: a constructor with an unwritten parameter lifetime says by its body
// that the object keeps it. With a lifetime of its own it has to write that.
GTI_UNIT_TEST(region_check_constructor_lifetimes) {
  const std::string common = R"(
class Plain<lifetime a> { public: int&<a> n; Plain(int&<a> x) : n(x) {} };
class Under<lifetime a> { public: int&<a> n; Under(int& x) : n(x) {} };
class Rows<lifetime a> { public: mut std::vector<Plain<a>> all{}; Rows() {}
  void keep(int&<a> x) mut { this.all.push_back(Plain<a>(x)); } };
)";
  const std::string missing =
      "must outlive 'a', and the signature does not say so";
  // Where the object keeps the parameter: C is the class, P what is before its
  // parameter list and I the end of the signature.
  const std::pair<std::string, std::string> places[] = {
      {"an initializer",
       "class C<lifetime a> { public: int&<a> n; CP(int&R x) I : n(x) {} "
       "int get() { return this.n; } };"},
      {"a nested object",
       "class C<lifetime a> { public: Plain<a> n; CP(int&R x) I : "
       "n(Plain<a>(x)) {} int get() { return this.n.n; } };"},
      {"a base",
       "class C<lifetime a> : public Plain<a> { public: CP(int&R x) I : "
       "Plain<a>(x) {} int get() { return this.n; } };"},
      {"a base with an unwritten parameter",
       "class C<lifetime a> : public Under<a> { public: CP(int&R x) I : "
       "Under<a>(x) {} int get() { return this.n; } };"},
      {"the body",
       "class C<lifetime a> { public: mut std::vector<Plain<a>> all{}; "
       "CP(int&R x) I { this.all.push_back(Plain<a>(x)); } "
       "int get() { return this.all[std::size_t(0)].n; } };"},
      {"a method", "class C<lifetime a> { public: mut Rows<a> rows{}; "
                   "CP(int&R x) I { this.rows.keep(x); } "
                   "int get() { return this.rows.all[std::size_t(0)].n; } };"},
  };
  const std::string use = R"(
int right() { int x = 1; C<_> c{x}; return c.get(); }
int wrong() { mut int x = 1; C<_> c{x}; x = 2; return c.get(); }
int main() { return right() + wrong(); }
)";
  int failures = 0;
  for (const auto &[place, shape] : places) {
    const auto source = [&](std::string own, std::string region,
                            std::string requirement) {
      std::string text;
      for (std::size_t at = 0; at < shape.size(); ++at)
        if (shape.compare(at, 3, "CP(") == 0) {
          text += "C" + own + "(";
          at += 2;
        } else if (shape.compare(at, 2, "&R") == 0) {
          text += "&" + region;
          ++at;
        } else if (shape.compare(at, 3, " I ") == 0) {
          text += " " + requirement + " ";
          at += 2;
        } else {
          text += shape[at];
        }
      return "import std.vector;\n" + common + text;
    };
    const std::vector<Expected> callers = {
        {"right", accepted}, {"wrong", rejected, "conflicts with a borrow"}};
    const auto with = [&](Expected made) {
      std::vector<Expected> all = callers;
      all.push_back(std::move(made));
      return all;
    };
    failures +=
        check(place + ": an unwritten lifetime", source("", "", "") + use,
              with({"C::constructor", accepted}), {}, {}, true) +
        check(place + ": the lifetime of the class",
              source("", "<a>", "") + use, with({"C::constructor", accepted}),
              {}, {}, true) +
        check(place + ": a lifetime of its own",
              source("<lifetime b>", "<b>", "") + "int main() { return 0; }",
              {{"C::constructor", rejected, missing}}, {}, {}, true) +
        check(place + ": one that is said to outlive the class's",
              source("<lifetime b>", "<b>", "requires outlives<b, a>") + use,
              with({"C::constructor", accepted}), {}, {}, true);
  }
  // A lifetime that a class has no name for is inferred for every parameter,
  // and one of its lifetimes says nothing about another.
  return failures +
         check("without a name in the class", R"(
class Ref { int& n; public: Ref<lifetime b>(int&<b> x) : n(x) {}
  int get() { return this.n; } };
int right() { int x = 1; Ref r{x}; return r.get(); }
int wrong() { mut int x = 1; Ref r{x}; x = 2; return r.get(); }
int main() { return right() + wrong(); }
)",
               {{"Ref::constructor", accepted},
                {"right", accepted},
                {"wrong", rejected, "conflicts with a borrow"}}) +
         check("a generic class", R"(
class H<lifetime a, T> {
public:
  T kept; int&<a> n;
  H(T kept, int& x) : kept(kept), n(x) {}
};
int main() { int x = 1; H<_, int> h{1, x}; return h.n - 1; }
)",
               {{"H::constructor", accepted}, {"main", accepted}}, {}, {},
               true) +
         check("a generic class with a lifetime of its own", R"(
class H<lifetime a, T> {
public:
  T kept; int&<a> n;
  H<lifetime b>(T kept, int&<b> x) : kept(kept), n(x) {}
};
int main() { int x = 1; H<_, int> h{1, x}; return h.n - 1; }
)",
               {{"H::constructor", rejected, missing}}, {}, {}, true) +
         check("two lifetimes of the class", R"(
class Pair<lifetime a, lifetime b> {
public:
  int&<a> n; int&<b> second;
  Pair(int&<b> x) : n(x), second(x) {}
};
int main() { return 0; }
)",
               {{"Pair::constructor", rejected, missing}}, {}, {}, true);
}

// The callee's signature says whether it borrows its argument. MIR passes a
// temporary receiver as a value.
GTI_UNIT_TEST(region_check_temporary_objects) {
  return check("temporary objects", classes + R"(
class Base {
public:
  mut int n = 3;
  Base() = default;
  View<this> look() { return View<_>(this.n); }
};
class Plain : public Base {
public:
  Plain() = default;
  View<this> own() { return View<_>(this.n); }
  int& operator[](int at) { return this.n; }
  int& operator*() { return this.n; }
  View<this> operator()(int at) { return View<_>(this.n); }
};
class Peek<lifetime o> {
  Plain&<o> owner;
public:
  Peek(Plain&<o> owner) : owner(owner) {}
  ~Peek() {}
  Plain&<this> operator->() { return this.owner; }
  Plain&<this> operator*() { return this.owner; }
  Plain&<this> operator[](int at) { return this.owner; }
  Plain&<this> operator()(int at) { return this.owner; }
};
class Arrow {
  mut Plain inner{};
public:
  Arrow() = default;
  Plain&<this> operator*() { return this.inner; }
};
class Keep<lifetime a> {
  Plain&<a> kept;
public:
  Keep(Plain&<a> kept) : kept(kept) {}
  int get() { return this.kept.n; }
};
Plain make() { return Plain(); }
Arrow makeArrow() { return Arrow(); }
View<a> of<lifetime a>(Plain&<a> from) { return View<_>(from.n); }
int index() { View<_> held = View<_>(make()[1]); return held.get(); }
int star() { View<_> held = View<_>(*make()); return held.get(); }
int called() { View<_> held = make()(1); return held.get(); }
int owned() { View<_> held = (*makeArrow()).own(); return held.get(); }
int arrow(Plain& p) { View<_> held = Peek<_>(p)->own(); return held.get(); }
int arrowBase(Plain& p) {
  View<_> held = Peek<_>(p)->look();
  return held.get();
}
int starred(Plain& p) {
  View<_> held = (*Peek<_>(p)).own();
  return held.get();
}
int indexed(Plain& p) {
  View<_> held = Peek<_>(p)[1].own();
  return held.get();
}
int calledPeek(Plain& p) {
  View<_> held = Peek<_>(p)(1).own();
  return held.get();
}
int argument(Plain& p) { View<_> held = of(*Peek<_>(p)); return held.get(); }
int construction(Plain& p) {
  Keep<_> held{*Peek<_>(p)};
  return held.get();
}
int named(Plain& p) {
  Peek<_> peek{p};
  View<_> held = peek->own();
  return held.get();
}
int within(Plain& p) { return Peek<_>(p)->n + *make(); }
int main() { return 0; }
)",
               {{"index", rejected, "conflicts with a borrow"},
                {"star", rejected, "conflicts with a borrow"},
                {"called", rejected, "conflicts with a borrow"},
                {"owned", rejected, "conflicts with a borrow"},
                {"arrow", rejected, "conflicts with a borrow"},
                {"arrowBase", rejected, "conflicts with a borrow"},
                {"starred", rejected, "conflicts with a borrow"},
                {"indexed", rejected, "conflicts with a borrow"},
                {"calledPeek", rejected, "conflicts with a borrow"},
                {"argument", rejected, "conflicts with a borrow"},
                {"construction", rejected, "conflicts with a borrow"},
                {"named", accepted},
                {"within", accepted}}) != 0;
}

// A reserved mutable borrow starts with its first use, whatever uses it.
GTI_UNIT_TEST(region_check_mutable_payloads) {
  return check("mutable payloads", R"(
enum class Cursor { at(mut int& target), done };
void write(mut Cursor& c) {
  switch (c) {
  case Cursor::at(mut auto& target): target = 3; break;
  case Cursor::done: break;
  }
}
int two() {
  mut int v = 1;
  mut Cursor a = Cursor::at(v);
  mut Cursor b = Cursor::at(v);
  write(a); write(b); write(a);
  return 0;
}
int read() {
  mut int v = 1;
  mut Cursor a = Cursor::at(v);
  int seen = v;
  write(a);
  return seen;
}
int after() {
  mut int v = 1;
  mut Cursor a = Cursor::at(v);
  write(a);
  return v;
}
int main() { return two() + read() + after(); }
)",
               {{"two", rejected, "conflicts with a borrow"},
                {"read", rejected, "conflicts with a borrow"},
                {"after", accepted}}) != 0;
}

// Lowering can give up on a part of a body and go on. The check must not
// accept what is left. An endless loop leaves nothing out. The programs below
// are lowered completely: a marked body stands for one that is not.
GTI_UNIT_TEST(region_check_incomplete_bodies) {
  const std::string source = R"(
class View<T> {
public:
  T& borrowed;
  mut int owned = 1;
  View(T& source) : borrowed(source) {}
  mut int& invalid() mut {
    mut View<T> local{this.borrowed};
    mut int& parent = local.owned;
    mut int& child = parent;
    return child;
  }
};
int number() { int x = 1; mut View<int> v{x}; return v.invalid(); }
int truth() { bool x = true; mut View<bool> v{x}; return v.invalid(); }
int other() { return 1; }
int main() { return number() + truth() + other(); }
)";
  const int instances =
      check("instances", source,
            {{"number", accepted}, {"truth", accepted}, {"other", accepted}}) +
      check("marked instances", source,
            {{"number", unsupported},
             {"truth", unsupported},
             {"other", accepted}},
            incompleteFunctions({"number", "truth"}));
  const std::string macro = R"(
import std.vector;
class View<lifetime a> {
  int&<a> value;
public:
  View(int&<a> value) : value(value) {}
  int&<a> ref() { return this.value; }
  int get() { return this.value; }
};
class One<lifetime a> {
public:
  mut std::vector<View<a>> items;
  One(int&<a> x) { this.items.push_back(View<a>(x)); }
};
class Two<lifetime a, lifetime b> {
public:
  mut std::vector<View<a>> lefts;
  mut std::vector<View<b>> rights;
  Two(int&<a> x, int&<b> y) {
    this.lefts.push_back(View<a>(x));
    this.rights.push_back(View<b>(y));
  }
};
#macro int first(int x, int y) {
  Two<_, _> t{x, y};
  View<_> v = t.lefts[0];
  int& r = v.ref();
  return r;
}
int uses(int& x, int& y) { return first!(x, y); }
int other() { return 1; }
int main() { int x = 1; int y = 2; return uses(x, y) + other(); }
)";
  const int expanded =
      check("a macro", macro, {{"uses", accepted}, {"other", accepted}}) +
      check("a marked macro", macro,
            {{"uses", unsupported}, {"other", accepted}},
            incompleteFunctions({"uses"}));
  return instances + expanded +
             check("incomplete bodies", R"(
class View {
public:
  int& borrowed;
  mut int owned = 1;
  View(int& source) : borrowed(source) {}
  mut int& invalid() mut {
    mut View local{this.borrowed};
    mut int& parent = local.owned;
    mut int& child = parent;
    return child;
  }
};
int endless(int n) {
  mut int i = 0;
  while (true) {
    i = i + 1;
    if (i > n) { return i; }
  }
}
int main() { return endless(3); }
)",
                   {{"View::invalid", rejected, "the end of its value"},
                    {"endless", accepted}}) !=
         0;
}

// A call through a base may run an override that the check does not cover.
GTI_UNIT_TEST(region_check_doubted_overrides) {
  return check("doubted overrides", classes + R"(
mut int calls = 1;
class Shape {
public:
  mut int n = 0;
  Shape() = default;
  virtual View<a> look<lifetime a>(int&<a> from) mut {
    this.n = 1;
    return View<_>(from);
  }
};
class Odd : public Shape {
public:
  Odd() = default;
  View<a> look<lifetime a>(int&<a> from) mut override {
    int& seen = calls;
    this.n = from + seen;
    return View<_>(from);
  }
};
int run(mut Shape& shape, int& v) {
  View<_> held = shape.look(v);
  return held.get();
}
int plain(mut Shape& shape) { return shape.n; }
int main() {
  mut Odd odd{};
  int v = 3;
  return run(odd, v) + plain(odd);
}
)",
               {{"Odd::look", unsupported},
                {"Shape::look", accepted},
                {"run", unsupported},
                {"plain", accepted}},
               incompleteFunctions({"Odd::look"})) != 0;
}

// A result is borrowed where the source names it, before the variables end. MIR
// makes the borrow there, and the return names it again after the drops.
GTI_UNIT_TEST(region_check_ended_places) {
  const std::string source = R"(
class Guard<lifetime a> {
public:
  mut int&<a> owner;
  Guard(mut int&<a> v) : owner(v) {}
  ~Guard() { this.owner = 0; }
};
class Outer<lifetime a> {
public:
  mut Guard<a> inner;
  Outer(mut int&<a> v) : inner(Guard<_>(v)) {}
};
class Hold<lifetime a> {
public:
  mut Guard<a> guard;
  mut int&<a> other;
  Hold(mut int&<a> v, mut int&<a> w) : guard(Guard<_>(v)), other(w) {}
};
class Quiet<lifetime a> {
public:
  mut int&<a> owner;
  Quiet(mut int&<a> v) : owner(v) {}
};
class Reads<lifetime a> {
public:
  int&<a> owner;
  Reads(int&<a> v) : owner(v) {}
  ~Reads() { int n = this.owner; }
};
mut int&<a> field<lifetime a>(mut int&<a> s) {
  mut Guard<_> v = Guard<_>(s);
  return v.owner;
}
mut int&<a> parameter<lifetime a>(mut Guard<a> v) { return v.owner; }
mut int&<a> nested<lifetime a>(mut int&<a> s) {
  mut Outer<_> v = Outer<_>(s);
  return v.inner.owner;
}
mut int&<a> branches<lifetime a>(mut int&<a> s, bool b) {
  mut Guard<_> v = Guard<_>(s);
  if (b) { return v.owner; }
  return s;
}
mut int&<a> beside<lifetime a>(mut int&<a> s, mut int&<a> t) {
  mut Hold<_> v = Hold<_>(s, t);
  return v.other;
}
mut int&<a> quiet<lifetime a>(mut int&<a> s) {
  mut Quiet<_> v = Quiet<_>(s);
  return v.owner;
}
int&<a> reads<lifetime a>(int&<a> s) {
  Reads<_> v = Reads<_>(s);
  return v.owner;
}
int main() { return 0; }
)";
  int failures = check("results of ending variables", source,
                       {{"field", rejected, "a destructor"},
                        {"parameter", rejected, "a destructor"},
                        {"nested", rejected, "a destructor"},
                        {"branches", rejected},
                        {"beside", accepted},
                        {"quiet", accepted},
                        {"reads", accepted}});
  // The same return, if it borrowed the place itself. The object is gone.
  failures +=
      check("a borrow after the end", source,
            {{"field", unsupported}, {"quiet", unsupported}},
            [&](const HirProgram &hir, MirProgram &mir) {
              for (const std::string_view name : {"field", "quiet"})
                for (MirBlock &block : bodyOf(hir, mir, name).blocks)
                  if (block.terminator.kind == MirTerminatorKind::Return)
                    block.terminator.value->kind = MirOperandKind::BorrowWrite;
            });
  return failures != 0;
}

// MIR leaves some base and field initializers out. What they would do with a
// borrowed argument is then unknown, and not nothing.
GTI_UNIT_TEST(region_check_missing_initializers) {
  const std::string source = R"(
class View<lifetime a> {
public:
  int&<a> value;
  View(int&<a> value) : value(value) {}
};
class Base<lifetime a> {
public:
  View<a> item;
  Base(View<a> item) : item(item) {}
};
class Named<lifetime a> {
public:
  std::string_view<a> text;
  Named(std::string_view<a> text) : text(text) {}
};
class Made<lifetime a> : public Base<a> {
public:
  Made(int& x) : Base<a>(View<a>(x)) {}
};
class Given<lifetime a> : public Base<a> {
public:
  Given(View<_> v) : Base<a>(v) {}
};
class Text<lifetime a> : public Named<a> {
public:
  Text(std::string_view text) : Named<a>(text) {}
};
class Written<lifetime a> {
public:
  mut View<a> item;
  Written(View<a> v) : item(v) { this.item = v; }
};
class Default {
public:
  int number = 1;
  Default() {}
};
class Plain : public Default {
public:
  int other;
  Plain(int n) : other(n) {}
};
int main() {
  int x = 1;
  Made<_> made{x};
  Given<_> given{View<_>(x)};
  Text<_> text{"text"};
  Written<_> written{View<_>(x)};
  Plain plain{2};
  return made.item.value + given.item.value + written.item.value +
         plain.other + plain.number;
}
)";
  int failures =
      check("missing initializers", source,
            {{"Made::constructor", unsupported, "a base initializer"},
             {"Given::constructor", unsupported, "a base initializer"},
             {"Text::constructor", accepted},
             {"Written::constructor", accepted},
             {"Default::constructor", accepted},
             {"Plain::constructor", accepted}});
  // The assignment in the body fills the same field. A constructor that keeps
  // no instruction at all is not an empty one.
  failures += check(
      "removed initializers", source,
      {{"Written::constructor", unsupported, "a field initializer"},
       {"Default::constructor", unsupported, "a field initializer"},
       {"Plain::constructor", unsupported, "a base initializer"}},
      [](const HirProgram &hir, MirProgram &mir) {
        for (const std::string_view name :
             {"Written::constructor", "Default::constructor",
              "Plain::constructor"})
          for (MirBlock &block : bodyOf(hir, mir, name).blocks) {
            std::erase_if(block.instructions, [&](const auto &instruction) {
              return name == "Default::constructor" ||
                     instruction.constructorInitializer == 1;
            });
            for (MirInstruction &instruction : block.instructions)
              instruction.hirValue = 0;
          }
      });
  return failures;
}

// A range loop keeps one borrow in a chain of variables, and a temporary in a
// loop is made again after each of its ends. Neither is a use after the end.
GTI_UNIT_TEST(region_check_repeated_places) {
  return check("repeated places", R"(
import std.iterator;
import std.vector;
class Counted {
public:
  mut int n = 0;
  Counted() = default;
  ~Counted() { this.n = 1; }
};
Counted made() { return Counted(); }
int number() {
  mut int sum = 0;
  for (mut int i = 0; i < 3; i++) { sum = sum + made().n; }
  return sum;
}
void fill<Range, std::copyable T>(mut Range& values, T& value)
  requires std::mutable_range_of<Range, T> {
  for (mut T& element : values) { element = value; }
}
int main() {
  mut std::vector<int> values{};
  values.push_back(1);
  fill(values, 2);
  return values[0u64] - 2 + number();
}
)",
               {{"number", accepted}, {"fill", accepted}});
}

// Each arm of a `?:` makes a temporary that ends behind the join. MIR borrows
// from the value there and destroys it under its other name.
GTI_UNIT_TEST(region_check_temporaries_of_arms) {
  return check("temporaries of arms", R"(
import std.vector;
bool yes() { return true; }
class View<lifetime a> {
  int&<a> value;
public:
  View(int&<a> value) : value(value) {}
  int get() { return this.value; }
};
class Guard<lifetime a> {
public:
  mut int&<a> owner;
  Guard(mut int&<a> v) : owner(v) {}
  ~Guard() { this.owner = 0; }
};
class Reads<lifetime a> {
public:
  int&<a> owner;
  Reads(int&<a> v) : owner(v) {}
  ~Reads() { int n = this.owner; }
};
std::vector<View<a>> list_of<lifetime a>(int&<a> x) {
  mut std::vector<View<_>> list{};
  list.push_back(View<_>(x));
  return list;
}
std::vector<View<a>> both<lifetime a>(mut int&<a> x) {
  return yes() ? list_of(Guard<_>(x).owner) : list_of(Guard<_>(x).owner);
}
std::vector<View<a>> one<lifetime a>(mut int&<a> x, int&<a> y) {
  return yes() ? list_of(y) : list_of(Guard<_>(x).owner);
}
std::vector<View<a>> reads<lifetime a>(int&<a> x) {
  return yes() ? list_of(Reads<_>(x).owner) : list_of(Reads<_>(x).owner);
}
int main() {
  mut int x = 1; int y = 2;
  int seen = reads(y)[0u64].get() + both(x)[0u64].get();
  return seen + one(x, y)[0u64].get();
}
)",
               {{"both", rejected, "a destructor"},
                {"one", rejected, "a destructor"},
                {"reads", accepted}});
}

// Nothing borrowed enters an operation in silence: each operand is related,
// or the operation states why it is not.
GTI_UNIT_TEST(region_check_unrelated_operands) {
  const std::string source = classes + R"(
int seen(int& x) {
  View<_> view{x};
  int n = view.get();
  int one = 1;
  return n;
}
int main() { int x = 1; return seen(x); }
)";
  int failures = check("the program itself", source, {{"seen", accepted}});
  const auto borrowed = [](const MirBody &body) {
    for (const MirBlock &block : body.blocks)
      for (const MirInstruction &instruction : block.instructions)
        if (instruction.receiver)
          return *instruction.receiver;
    throw std::runtime_error("no receiver");
  };
  // An operation that the check takes for one without operands.
  failures += check("an operand of a marker", source, {{"seen", unsupported}},
                    [&](const HirProgram &hir, MirProgram &mir) {
                      MirBody &body = bodyOf(hir, mir, "seen");
                      const MirOperand operand = borrowed(body);
                      for (MirBlock &block : body.blocks)
                        for (MirInstruction &instruction : block.instructions)
                          if (instruction.kind == MirInstructionKind::Lifecycle)
                            instruction.operands = {operand};
                    });
  // An operation that evaluates a borrow and does nothing with it.
  failures += check("an operand of a literal", source, {{"seen", unsupported}},
                    [&](const HirProgram &hir, MirProgram &mir) {
                      MirBody &body = bodyOf(hir, mir, "seen");
                      const MirOperand operand = borrowed(body);
                      bool changed = false;
                      for (MirBlock &block : body.blocks)
                        for (MirInstruction &instruction : block.instructions)
                          if (instruction.kind == MirInstructionKind::Compute &&
                              instruction.operation == MirOperation::Literal) {
                            instruction.operands = {operand};
                            changed = true;
                          }
                      if (!changed)
                        throw std::runtime_error("no literal");
                    });
  // `{}` takes nothing in.
  failures += check("an empty array", R"(
import std.string_view;
class Slots<T> {
  mut T values[3];
public:
  Slots() : values({}) {}
  T first() { return this.values[0]; }
};
int main() { return int(Slots<std::string_view>().first().size()); }
)",
                    {{"Slots::constructor", accepted}});
  // MIR gives this end no value today; one that had a value would hand it to
  // the caller.
  failures += check("a value of a failure", source, {{"seen", unsupported}},
                    [&](const HirProgram &hir, MirProgram &mir) {
                      MirBody &body = bodyOf(hir, mir, "seen");
                      const MirOperand operand = borrowed(body);
                      for (MirBlock &block : body.blocks)
                        if (block.terminator.kind == MirTerminatorKind::Return)
                          block.terminator = {
                              .kind = MirTerminatorKind::PropagateFailure,
                              .value = operand};
                    });
  // A reference that only reads must not turn into one that writes.
  failures += check(
      "a stronger reference", R"(
class Writer<lifetime a> {
  mut int&<a> to;
public:
  Writer(mut int&<a> to) : to(to) {}
  void put(int v) mut { this.to = v; }
};
int seen(mut int& x) {
  mut Writer<_> writer{x};
  writer.put(2);
  return x;
}
int main() { mut int x = 1; return seen(x); }
)",
      {{"seen", unsupported}}, [&](const HirProgram &hir, MirProgram &mir) {
        MirBody &body = bodyOf(hir, mir, "seen");
        bool changed = false;
        for (MirBlock &block : body.blocks)
          for (MirInstruction &instruction : block.instructions)
            if (!changed && instruction.kind == MirInstructionKind::CallInput) {
              changed = true;
              instruction.callInputKind = HirCallInputKind::ReadBorrow;
              instruction.operands.front().kind = MirOperandKind::BorrowRead;
            }
      });
  return failures != 0;
}

// Tools match these lines: every body of the program is accounted for, and a
// rejection names its place and kind.
GTI_UNIT_TEST(region_check_report_lines) {
  const std::string source = R"(
class View {
public:
  int& value;
  View(int& value) : value(value) {}
};
void escape(mut View& out) {
  int y = 1;
  out = View(y);
}
void none() {}
int written() {
  mut int x = 1;
  int& seen = x;
  x = 2;
  return seen;
}
int ended() {
  int x = 1;
  mut View view{x};
  {
    int y = 2;
    int z = 3;
    view = View(y);
  }
  return view.value;
}
int main() {
  int x = 1;
  mut View view{x};
  escape(view);
  none();
  return written() + ended() + view.value;
}
)";
  std::string text;
  FrontendOptions options;
  SourceManager sources;
  const std::filesystem::path path =
      std::filesystem::current_path() / "regions.gti";
  sources.set(path.string(), source);
  RegionCheckReport report;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    report = checkRegions(hir, mir, schemes);
    text = formatRegionReport(report, false, &sources);
  };
  (void)Frontend(options).analyze(path, source);
  int failures = 0;
  for (const std::string_view line :
       {"region-check reject: kind=lifetime-too-short function=escape line=9 ",
        "region-check reject: kind=written-while-borrowed function=written "
        "line=15 column=3 borrow-line=14 borrow-column=15 file=",
        "region-check reject: kind=destroyed-while-borrowed function=ended "
        "line=24 column=5 borrow-line=24 borrow-column=17 file=",
        " unaccounted=0 incomplete=0 "})
    if (text.find(line) == std::string::npos) {
      std::cerr << "missing: " << line << '\n';
      ++failures;
    }
  if (report.skipped["empty"] == 0)
    ++failures;
  if (report.bodies.empty()) {
    std::cerr << "no MIR\n";
    return failures + 1;
  }
  // A body the check misses must show.
  report.bodies.pop_back();
  if (formatRegionReport(report, false).find(" unaccounted=1 ") ==
      std::string::npos)
    ++failures;
  if (failures)
    std::cerr << text;
  return failures;
}

using Places = std::set<std::pair<std::size_t, std::size_t>>;
int checkPlaces(const std::string &source, const Places &expected) {
  Places found;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    for (const RegionBodyReport &body : checkRegions(hir, mir, schemes).bodies)
      for (const RegionCheckError &error : body.errors)
        found.emplace(error.source ? error.source->line : 0,
                      error.borrow ? error.borrow->line : 0);
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  (void)Frontend(options).analyze(std::filesystem::current_path() /
                                      "regions.gti",
                                  source, {root / "prelude.gti"}, {}, {root});
  if (found == expected)
    return 0;
  for (const auto &[line, borrow] : found)
    std::cerr << "an error at line " << line << " about " << borrow << '\n';
  return 1;
}

// `->` and a subscript lend their receiver as the use around them needs it. A
// use that only reads may overlap the borrow of the receiver of the call, and
// one that changes the element may not.
GTI_UNIT_TEST(region_check_accessor_in_argument) {
  return check("accessors in an argument", R"(
class Node {
public:
  mut int left = 0;
  Node() = default;
};
class Slot {
  mut Node node{};
public:
  Slot() = default;
  Node& operator->() { return this.node; }
  mut Node& operator->() mut { return this.node; }
};
int changed(mut int& value) { value += 1; return value; }
class Table {
  mut Slot slot{};
public:
  Table() = default;
  Slot& operator[](int index) { return this.slot; }
  mut Slot& operator[](int index) mut { return this.slot; }
  int height(int value) { return value; }
  int reads() mut { return this.height(this[0]->left); }
  int changes() mut { return this.height(changed(this[0]->left)); }
};
int main() {
  mut Table table{};
  return table.reads() + table.changes() - 1;
}
)",
               {{"Table::reads", RegionVerdict::Accepted},
                {"Table::changes", RegionVerdict::Accepted}});
}

// What a temporary's end destroys and an operator that is not spelled as a
// call have no place of their own. Both are on the line of their statement.
GTI_UNIT_TEST(region_check_error_places) {
  // The temporary ends with the statement, and not where it was borrowed.
  const std::string arm = R"(
import std.string;
import std.string_view;
std::string text() { return "a text"; }
int one(bool first) {
  std::string keep = text();
  std::string_view view =
      first
          ? text()
                .view()
          : keep.view();
  return int(view.size());
}
int main() { return one(true); }
)";
  // The subtraction can fail into another block. The stable receiver is
  // borrowed after the argument's mutation, so it adds no diagnostic.
  const std::string blocks = R"(
import std.memory;
import std.vector;
class Node {
public:
  mut int height = 0;
  mut std::size_t left = 0;
  Node() = default;
};
std::size_t next(mut std::size_t& value) { return ++value; }
class Tree {
  mut std::vector<std::unique_ptr<Node>> nodes{};
public:
  Tree() = default;
  int height(std::size_t node) { return this.nodes[
            node - 1]->height; }
  void refresh(std::size_t node) mut {
    int left = this.height(
        next(this.nodes[
            node - 1]
            ->left));
    this.nodes[
            node - 1]->height = left;
  }
};
int main() { mut Tree tree{}; return 0; }
)";
  return checkPlaces(R"(
class View<lifetime a> {
  int&<a> value;
public:
  View(int&<a> value) : value(value) {}
  int get() { return this.value; }
};
class Text {
public:
  int number = 1;
  Text() = default;
  View<_> view() { return View<_>(this.number); }
};
class Guard<lifetime a> {
  Text&<a> text;
public:
  Guard(Text&<a> text) : text(text) {}
  ~Guard() {}
  Text& operator->() { return this.text; }
};
Guard<_> lock(Text& text) { return Guard<_>(text); }
int main() {
  Text text{};
  View<_> held = lock(text)->view();
  return held.get();
}
)",
                     {{24, 24}}) +
         checkPlaces(arm, {{8, 9}}) +
         // The argument's mutation ends before borrowing the stable `this`.
         checkPlaces(blocks, {}) +
         // rustc 1.99 also marks `inner.as_str()` as the borrow that does not
         // live long enough, not the later use of `outer`.
         checkPlaces(R"(import std.string;
int outerScope() {
  mut std::string_view outer = "";
  {
    std::string inner{"temporary"};
    std::string_view w = inner.view();
    auto h = [w]() -> std::string_view { return w; };
    outer = h();
  }
  return int(outer.size());
}
int main() { return outerScope(); }
)",
                     {{6, 6}});
}

// Measuring tools read this line, so its form is fixed.
GTI_UNIT_TEST(region_check_summary) {
  RegionCheckReport report{.hasMir = true, .microseconds = 12.75};
  report.bodies.resize(3);
  report.bodies[1].verdict = RegionVerdict::Rejected;
  report.bodies[1].errors.resize(2);
  report.bodies[2].verdict = RegionVerdict::Unsupported;
  report.bodies[2].errors.resize(1);
  report.bodies[2].unsupported["a body that was not lowered completely"] = 1;
  if (formatRegionReport(report, false).find(" incomplete=1 ") ==
      std::string::npos) {
    std::cerr << "an incomplete body is not counted\n";
    return 1;
  }
  const std::string line = formatRegionSummary(report);
  if (line != "region-check summary: mir=yes checked=3 accepted=1 rejected=1 "
              "unsupported=1 errors=2 time-us=12\n" ||
      formatRegionSummary({}) !=
          "region-check summary: mir=no checked=0 accepted=0 rejected=0 "
          "unsupported=0 errors=0 time-us=0\n") {
    std::cerr << line;
    return 1;
  }
  return 0;
}

// An object that is replaced is destroyed then, whether or not the MIR spells
// the destruction out.
GTI_UNIT_TEST(region_check_replaced_object_is_destroyed) {
  const std::string source = R"(
import std.string;
import std.utility;
class Loud<lifetime a> {
  mut std::string_view<a> seen;
public:
  Loud(std::string_view<a> seen) : seen(seen) {}
  Loud(Loud<a>&& other) = default;
  ~Loud() { std::size_t last = this.seen.size(); }
};
int replaced() {
  std::string y = "y"; mut Loud<_> loud{y.view()};
  { std::string x = "x"; loud = Loud<_>(x.view()); }
  loud = Loud<_>(y.view());
  return 0;
}
int moved() {
  std::string y = "y";
  mut Loud<_> loud{y.view()};
  mut Loud<_> spare{y.view()};
  { std::string x = "x"; loud = Loud<_>(x.view()); }
  loud = std::move(spare);
  return 0;
}
int main() { return replaced() + moved(); }
)";
  const std::vector<Expected> expected{{"replaced", rejected, "conflicts"},
                                       {"moved", rejected, "conflicts"}};
  return check("as lowered", source, expected) +
         check("without its cleanup", source, expected,
               [](const HirProgram &, MirProgram &program) {
                 remove(program, MirInstructionKind::CleanupBeforeAssign);
                 // The ends that can fail need the old value as well.
                 for (const MirFunctionInstance &function :
                      program.functionInstances())
                   for (const MirBlock &block : function.body.blocks)
                     for (const MirInstruction &one : block.instructions)
                       if (block.terminator.invokeInstruction == one.id &&
                           (one.kind == MirInstructionKind::Drop ||
                            one.kind ==
                                MirInstructionKind::CleanupBeforeAssign)) {
                         auto &end =
                             const_cast<MirTerminator &>(block.terminator);
                         end.kind = MirTerminatorKind::Goto;
                         end.invokeInstruction = 0;
                         end.elseTarget = 0;
                         break;
                       }
               });
}

// A borrowed value that is used and that no instruction made is noticed.
GTI_UNIT_TEST(region_check_value_without_origin) {
  const std::string source = classes + R"(
int seen() { int x = 1; View<_> view{x}; return view.get(); }
int main() { return seen(); }
)";
  return check("as lowered", source, {{"seen", accepted}}) +
         check("without its construction", source, {{"seen", unsupported}},
               [](const HirProgram &, MirProgram &program) {
                 remove(program, MirInstructionKind::Construct);
               });
}

// LC-8: another class can stand behind an owner of an interface, and its
// destructor may look at what the interface borrows.
GTI_UNIT_TEST(region_check_owned_interface) {
  int failures = 1;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &,
                           const MirProgram &mir) {
    regions::TypeTable types(mir, schemes);
    for (const MirClassInstance &instance : mir.classInstances()) {
      if (!instance.abstract || types.slots(instance.type) != 1)
        continue;
      SemanticType owner(SemanticType::UniqueOwner);
      owner.arguments.push_back(instance.type);
      const std::vector<bool> exact = types.observed(instance.type);
      const std::vector<bool> owned = types.observed(owner);
      failures =
          exact != std::vector<bool>{false} || owned != std::vector<bool>{true};
    }
  };
  (void)Frontend(options).analyze(
      std::filesystem::current_path() / "regions.gti", R"(
interface Look<lifetime a> { int look(int&<a> at); };
class Plain<lifetime a> : public Look<a> {
public:
  Plain() = default;
  int look(int&<a> at) override { return at; }
};
int main() { int x = 1; Plain<_> plain{}; return plain.look(x); }
)",
      {}, {}, {});
  if (failures != 0)
    std::cerr << "an owned interface is judged like an exact object\n";
  return failures;
}

namespace {
// Asks about the types of a program. Its functions are found by name.
using Named = std::function<const MirFunctionInstance &(std::string_view)>;
int askTypes(const std::string &source,
             const std::function<int(regions::TypeTable &, const Named &,
                                     RegionSchemeProvider &)> &ask) {
  int failures = 1;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    regions::TypeTable types(mir, schemes);
    failures = ask(
        types,
        [&](std::string_view name) -> const auto & {
          for (const HirFunctionInstance &function : hir.functionInstances())
            if (function.source && function.source->name().lexeme == name)
              return *mir.findFunctionInstance(function.id);
          throw std::runtime_error("no such function");
        },
        schemes);
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const FrontendResult result =
      Frontend(options).analyze(std::filesystem::current_path() / "regions.gti",
                                source, {root / "prelude.gti"}, {}, {root});
  if (failures != 0)
    for (const Diagnostic &diagnostic : result.diagnostics)
      std::cerr << "  " << diagnostic.message << '\n';
  return failures;
}

int askTypes(
    const std::string &source,
    const std::function<int(regions::TypeTable &, const Named &)> &ask) {
  return askTypes(source,
                  [&](regions::TypeTable &types, const Named &named,
                      RegionSchemeProvider &) { return ask(types, named); });
}

} // namespace

// The signature of a callable in a body's own type parameter has no lifetimes
// left, only what it says about those that it binds. No program makes one that
// says something else than its type does, so these are made by hand.
GTI_UNIT_TEST(region_check_signature_in_a_type_parameter) {
  return askTypes(
      R"(
import std.functional;
import std.string_view;
import std.vector;
void add(mut std::vector<std::string_view>& list, std::string_view x) {}
void kept<F>(F x) {}
int main() { kept(add); return 0; }
)",
      [](regions::TypeTable &types, const Named &named,
         RegionSchemeProvider &schemes) {
        const SemanticType erased = named("kept").parameterTypes.front();
        SchemeRegion last = 0;
        RegionTypes made =
            schemes.instanceRegionType(erased, [&] { return ++last; });
        if (made.incomplete || made.types.size() != 1) {
          std::cerr << "a signature in a type parameter: no type "
                    << made.incomplete.value_or("") << '\n';
          return 1;
        }
        RegionType right = made.types.front();
        const std::function<void(RegionType &)> forget = [&](RegionType &type) {
          std::ranges::fill(type.regions, regions::boundRegion);
          std::ranges::for_each(type.arguments, forget);
        };
        forget(right);
        const auto refused =
            [&](const std::function<void(RegionBinder::Description &)>
                    &change) {
              RegionType type = right;
              change(RegionBinderContents::of(type.binder));
              bool found = false;
              types.setReport([&](const std::string &) { found = true; });
              types.checkSignatures(type, {}, false);
              types.setReport({});
              return found;
            };
        const RegionBinder::Description said = right.binder.printable();
        // What the list holds outlives the reference to it.
        if (said.regions.size() != 3 || said.bounds.size() != 1) {
          std::cerr << "a signature in a type parameter: binds "
                    << said.regions.size() << " with " << said.bounds.size()
                    << " relations, kind " << int(erased.kind) << " with "
                    << erased.arguments.size() << '\n';
          return 1;
        }
        const SchemeRegion longer =
            std::get<SchemeRegion>(said.bounds.front().longer);
        const SchemeRegion shorter = said.bounds.front().shorter;
        const SchemeRegion other =
            *std::ranges::find_if(said.regions, [&](SchemeRegion region) {
              return region != longer && region != shorter;
            });
        using Description = RegionBinder::Description;
        int failures = 0;
        bool left = true;
        for (const auto &[what, wrong, change] :
             std::initializer_list<std::tuple<
                 std::string_view, bool, std::function<void(Description &)>>>{
                 {"the same", false, [](Description &) {}},
                 {"the same with other numbers", false,
                  [](Description &own) {
                    for (SchemeRegion &region : own.regions)
                      region += 10;
                    for (SchemeOutlives &bound : own.bounds)
                      bound = {std::get<SchemeRegion>(bound.longer) + 10,
                               bound.shorter + 10};
                  }},
                 {"turned round", true,
                  [&](Description &own) { own.bounds = {{shorter, longer}}; }},
                 {"one missing", true,
                  [](Description &own) { own.bounds.clear(); }},
                 {"one too many", true,
                  [&](Description &own) {
                    own.bounds.push_back({other, longer});
                  }},
                 {"two lifetimes swapped", true,
                  [&](Description &own) {
                    std::ranges::iter_swap(
                        std::ranges::find(own.regions, longer),
                        std::ranges::find(own.regions, shorter));
                  }},
                 {"another one is longer", true,
                  [&](Description &own) { own.bounds = {{other, shorter}}; }},
                 {"static instead", true,
                  [&](Description &own) {
                    own.bounds = {{staticSchemeRegion, shorter}};
                  }},
                 {"a lifetime that it does not bind", true,
                  [&](Description &own) { own.bounds = {{99u, shorter}}; }},
                 {"a lifetime more", true,
                  [](Description &own) { own.regions.push_back(99); }},
                 {"a lifetime less", true,
                  [&](Description &own) { std::erase(own.regions, other); }}})
          if (refused(change) != wrong) {
            std::cerr << "a signature in a type parameter: " << what << '\n';
            ++failures;
          }
        // One from outside that the body does not know proves nothing, and two
        // of them are not the same one.
        for (const bool both : {false, true}) {
          RegionType type = right;
          const std::function<void(RegionType &)> lose = [&](RegionType &part) {
            for (regions::Region &region : part.regions)
              if (both || region != regions::boundRegion ||
                  std::exchange(left, false))
                region = regions::lostRegions + 1;
            std::ranges::for_each(part.arguments, lose);
          };
          bool found = false;
          left = true;
          lose(type);
          types.setReport([&](const std::string &) { found = true; });
          types.checkSignatures(type, {}, true);
          types.setReport({});
          if (!found) {
            std::cerr << "a signature in a type parameter: lost lifetimes\n";
            ++failures;
          }
        }
        // The lifetime that no relation names, as one from outside. The
        // signature then binds one less; if it still says three, it does not
        // fit.
        for (const auto &[what, region, less, wrong] : std::initializer_list<
                 std::tuple<std::string_view, regions::Region, bool, bool>>{
                 {"one that the body knows", 7, true, false},
                 {"one that the body does not know", regions::lostRegions + 1,
                  true, true},
                 {"one too many is bound", 7, false, true}}) {
          RegionType type = made.types.front();
          const std::function<void(RegionType &)> name = [&](RegionType &part) {
            for (regions::Region &own : part.regions)
              own = own == other ? region : regions::boundRegion;
            std::ranges::for_each(part.arguments, name);
          };
          name(type);
          if (less)
            std::erase(RegionBinderContents::of(type.binder).regions, other);
          bool found = false;
          types.setReport([&](const std::string &) { found = true; });
          types.checkSignatures(type, {}, true);
          types.setReport({});
          if (found != wrong) {
            std::cerr << "a signature in a type parameter: " << what << '\n';
            ++failures;
          }
        }
        return failures;
      });
}

// The call of a closure is no slot, so a body that has the closure's type as
// its type parameter does not know the lifetimes from outside in there. Each
// stays one of its own, is not `static` and proves nothing, also not as a slot.
GTI_UNIT_TEST(region_check_lifetimes_that_a_body_does_not_know) {
  return askTypes(
      R"(
import std.string_view;
import std.utility;
void run<F>(F f) {}
void go<lifetime a, lifetime b>(std::string_view<a> x, std::string_view<b> y) {
  auto c = [](std::string_view<a> p, std::string_view<b> q, std::string_view<b> r,
              std::string_view s, std::string_view<static> t) -> void {};
  run(std::move(c));
}
int main() { go("x", "y"); return 0; }
)",
      [](regions::TypeTable &types, const Named &named) {
        const MirFunctionInstance &run = named("run");
        const regions::SignatureShape *known = types.signature(
            {SchemeOwner::Kind::Function, run.declaration},
            MirBodyKind::Function, run.id, nullptr, run.typeArguments,
            run.parameterTypes, &run.returnType);
        if (!known || known->substitution.types.size() != 1) {
          std::cerr << "no signature with one type parameter\n";
          return 1;
        }
        const auto &[id, closure] = *known->substitution.types.begin();
        std::vector<regions::Region> calls;
        const std::function<void(const RegionType &)> collect =
            [&](const RegionType &part) {
              calls.insert(calls.end(), part.regions.begin(),
                           part.regions.end());
              std::ranges::for_each(part.arguments, collect);
            };
        collect(closure);
        int failures = 0;
        const auto expect = [&](bool right, std::string_view what) {
          if (!right) {
            std::cerr << "a lifetime that the body does not know: " << what
                      << '\n';
            ++failures;
          }
        };
        expect(calls.size() == 5, "another number of lifetimes");
        if (calls.size() != 5)
          return 1;
        expect(regions::isLost(calls[0]) && regions::isLost(calls[1]),
               "it seems to be known");
        expect(calls[0] != calls[1], "two are the same");
        expect(calls[1] == calls[2], "one is two");
        expect(calls[3] == regions::boundRegion, "a bound one is none");
        expect(calls[4] == regions::staticRegion, "`static` is lost");

        const auto reports = [&](const auto &act) {
          std::vector<std::string> found;
          types.setReport([&](std::string why) { found.push_back(why); });
          act();
          types.setReport({});
          return found;
        };
        // As a slot.
        regions::SignatureShape wrong = *known;
        wrong.substitution.types.at(id) =
            RegionType{.erased = named("go").parameterTypes.front(),
                       .regions = {calls[0]}};
        const auto slot = reports([&] {
          (void)types.written(
              wrong, RegionType{.erased = SemanticType::typeParameter(id)});
        });
        expect(slot ==
                   std::vector<std::string>{"a slot with a lifetime that the "
                                            "body does not know"},
               "it became a slot");
        return failures;
      });
}

// A program can't make these: the front end only converts to a signature of the
// same form. If it ever let another one through, that must not pass for proven.
GTI_UNIT_TEST(region_check_callable_of_another_form) {
  return askTypes(
      "int main() { return 0; }", [](regions::TypeTable &types, const Named &) {
        const auto shape = [](std::vector<SemanticType> parameters,
                              std::optional<SemanticType> result) {
          regions::SignatureShape made;
          for (const SemanticType &type : parameters)
            made.parameters.push_back({.type = type});
          if (result)
            made.result = regions::Typed{.type = *result};
          return made;
        };
        const auto promised = shape({SemanticType::Int32}, SemanticType::Int32);
        const auto reasons = [&](const regions::SignatureShape &target) {
          return regions::compareCallable(types, target, nullptr, promised)
              .unsupported;
        };
        const std::vector<std::string> form{
            "a conversion to a callable whose signature has another form"};
        const std::vector<std::string> own{
            "a conversion to a callable whose types are not its own"};
        int failures = 0;
        failures += !reasons(promised).empty();
        failures += reasons(shape({}, SemanticType::Int32)) != form;
        failures += reasons(shape({SemanticType::Int32}, std::nullopt)) != form;
        failures +=
            reasons(shape({SemanticType::Int64}, SemanticType::Int32)) != own;
        failures +=
            reasons(shape({SemanticType::Int32}, SemanticType::Int64)) != own;
        if (failures != 0)
          std::cerr << failures << " wrong answers about a callable's form\n";
        return failures;
      });
}

namespace {
const std::string recursive =
    "import std.memory;\nimport std.utility;\n" + classes + R"(
class Peek<lifetime a> {
public:
  mut int&<a> value;
  Peek(mut int&<a> value) : value(value) {}
  ~Peek() { int last = this.value; }
};
struct Node<T> {
  mut T value;
  mut std::unique_ptr<Node<T>> next = std::unique_ptr<Node<T>>();
  Node(mut T value) : value(std::move(value)) {}
};
struct Tree<T> {
  mut T value;
  mut std::unique_ptr<Tree<T>> left = std::unique_ptr<Tree<T>>();
  mut std::unique_ptr<Tree<T>> right = std::unique_ptr<Tree<T>>();
  Tree(mut T value) : value(std::move(value)) {}
};
struct Even<T> {
  mut T value;
  mut std::unique_ptr<Odd<T>> next = std::unique_ptr<Odd<T>>();
  Even(mut T value) : value(std::move(value)) {}
};
struct Odd<T> {
  mut std::unique_ptr<Even<T>> next = std::unique_ptr<Even<T>>();
  Odd() = default;
};
struct LoudEven<T> {
  mut T value;
  mut std::unique_ptr<LoudOdd<T>> next = std::unique_ptr<LoudOdd<T>>();
  LoudEven(mut T value) : value(std::move(value)) {}
};
struct LoudOdd<T> {
  mut std::unique_ptr<LoudEven<T>> next = std::unique_ptr<LoudEven<T>>();
  mut int seen = 0;
  LoudOdd() = default;
  ~LoudOdd() { this.seen = 1; }
};
)";
} // namespace

// LC-8: a type that owns further values of itself observes what a destructor
// on the way reads, and nothing because of the recursion alone.
GTI_UNIT_TEST(region_check_recursive_types) {
  const auto uses = [](const std::string &name, const std::string &type,
                       const std::string &value) {
    return "int " + name + "() {\n  mut int x = 1;\n  mut " + type + " kept{" +
           value + "};\n  x = 2;\n  return 0;\n}\n";
  };
  return check("recursive types",
               recursive + uses("list", "Node<View<_>>", "View<_>(x)") +
                   uses("tree", "Tree<View<_>>", "View<_>(x)") +
                   uses("mutual", "Even<View<_>>", "View<_>(x)") +
                   uses("loudList", "Node<Peek<_>>", "Peek<_>(x)") +
                   uses("loudTree", "Tree<Peek<_>>", "Peek<_>(x)") +
                   uses("loudMutual", "Even<Peek<_>>", "Peek<_>(x)") +
                   uses("loudOther", "LoudEven<View<_>>", "View<_>(x)") +
                   "int main() { return list() + tree() + mutual() + "
                   "loudList() + loudTree() + loudMutual() + loudOther(); }\n",
               {{"list", accepted},
                {"tree", accepted},
                {"mutual", accepted},
                {"loudList", rejected, "conflicts with a borrow"},
                {"loudTree", rejected, "conflicts with a borrow"},
                {"loudMutual", rejected, "conflicts with a borrow"},
                {"loudOther", rejected, "conflicts with a borrow"}});
}

// An associated type keeps the lifetimes of the type that it is taken from.
GTI_UNIT_TEST(region_check_associated_types) {
  return check("associated types", R"(
import std.functional;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
concept maker<T> { typename element; int count(T source); };
struct Fn<R> {
  std::function_ptr<R()> f;
  int n = 0;
  Fn(std::function_ptr<R()> f) : f(f) {}
};
for <R> concept maker<Fn<R>> {
  using element = R;
  int count(Fn<R> source) { return source.n; }
};
int read<lifetime a>(maker<Fn<V<a>>>::element v) { return v.n; }
void same<lifetime a>(mut maker<Fn<V<a>>>::element& x,
                      maker<Fn<V<a>>>::element y) { x = y; }
void store<lifetime a, lifetime b>(mut maker<Fn<V<a>>>::element& x,
                                   maker<Fn<V<b>>>::element y) { x = y; }
int main() { return 0; }
)",
               {{"read", accepted},
                {"same", accepted},
                {"store", rejected, "'b' must outlive 'a'"}});
}

// The value that reads lies three classes deep, or in every second element.
GTI_UNIT_TEST(region_check_deep_destruction) {
  return check("deep destruction", R"(
import std.memory;
import std.utility;
import std.vector;
class View<lifetime a> { public: int&<a> value;
  View(int&<a> value) : value(value) {} };
class Peek<lifetime a> { public: int&<a> value;
  Peek(int&<a> value) : value(value) {} ~Peek() { int last = this.value; } };
struct One<lifetime a> { Peek<a> r; One(int&<a> v) : r(Peek<a>(v)) {} };
struct Two<lifetime a> { One<a> r; Two(int&<a> v) : r(One<a>(v)) {} };
struct Three<lifetime a> { Two<a> r; Three(int&<a> v) : r(Two<a>(v)) {} };
struct QuietOne<lifetime a> { View<a> r;
  QuietOne(int&<a> v) : r(View<a>(v)) {} };
struct QuietTwo<lifetime a> { QuietOne<a> r;
  QuietTwo(int&<a> v) : r(QuietOne<a>(v)) {} };
struct Swap<A, B> { mut A first;
  mut std::unique_ptr<Swap<B, A>> next = std::unique_ptr<Swap<B, A>>();
  Swap(mut A first) : first(std::move(first)) {} };
struct Turn<lifetime a, lifetime b> { int&<a> x; int&<b> y;
  mut std::vector<Turn<b, a>> kids{};
  Turn(int&<a> x, int&<b> y) : x(x), y(y) {}
  ~Turn() { int n = this.x; } };
int two() { mut std::vector<Two<_>> list{}; int x = 1; list.push_back(Two<_>(x));
  return 0; }
int three() { mut std::vector<Three<_>> list{}; int x = 1;
  list.push_back(Three<_>(x)); return 0; }
int quiet() { mut std::vector<QuietTwo<_>> list{}; int x = 1;
  list.push_back(QuietTwo<_>(x)); return 0; }
int swapped() { mut int x = 1; mut Swap<Peek<_>, View<_>> kept{Peek<_>(x)};
  x = 2; return 0; }
int swappedBehind() { mut int x = 1;
  mut Swap<View<_>, Peek<_>> kept{View<_>(x)}; x = 2; return 0; }
int turned() { int lng = 1; mut std::vector<Turn<_, _>> list{}; int sh = 2;
  mut Turn<_, _> top{lng, sh}; top.kids.push_back(Turn<_, _>(sh, lng));
  list.push_back(std::move(top)); return 0; }
int main() { return two() + three() + quiet() + swapped() + swappedBehind() +
  turned(); }
)",
               {{"two", rejected},
                {"three", rejected},
                {"quiet", accepted},
                {"swapped", rejected, "conflicts with a borrow"},
                {"swappedBehind", accepted},
                {"turned", rejected}});
}

// The same for what a destructor may write, and the limits of both answers.
GTI_UNIT_TEST(region_check_destruction_of_types) {
  std::string nested = "class Deep0<lifetime a> { public: View<a> item; "
                       "Deep0(View<a> item) : item(item) {} };\n";
  for (int i = 1; i < 26; ++i) {
    const std::string name = "Deep" + std::to_string(i);
    const std::string inner = "Deep" + std::to_string(i - 1) + "<a>";
    nested += "class " + name + "<lifetime a> { public: " + inner + " item; " +
              name + "(" + inner + " item) : item(item) {} };\n";
  }
  // One class in itself, as in a type that keeps growing.
  nested += "class Nest<T> { public: T item; Nest(T item) : item(item) {} };\n";
  nested += "using Nest0 = Nest<View<_>>;\n";
  for (int i = 1; i < 26; ++i)
    nested += "using Nest" + std::to_string(i) + " = Nest<Nest" +
              std::to_string(i - 1) + ">;\n";
  return askTypes(
      recursive + "interface Look<lifetime a> { int look(int&<a> at); };\n" +
          nested +
          "int list(Node<View<_>>& x) { return 0; }\n"
          "int loud(Node<Peek<_>>& x) { return 0; }\n"
          "int other(LoudEven<View<_>>& x) { return 0; }\n"
          "int seen(Look<_>& x) { return 0; }\n"
          "int nested(Deep25<_>& x) { return 0; }\n"
          "int boxed(Nest25& x) { return 0; }\n"
          "int main() { return 0; }\n",
      [](regions::TypeTable &types, const Named &named) {
        int failures = 0;
        const auto expect = [&](std::string_view name, bool writes,
                                std::vector<bool> seen, bool owned = false,
                                std::string_view reason = {}) {
          std::string told;
          types.setReport([&](std::string why) { told += why; });
          SemanticType type = named(name).parameterTypes.front().arguments[0];
          if (owned) {
            SemanticType owner(SemanticType::UniqueOwner);
            owner.arguments.push_back(type);
            type = owner;
          }
          const bool right =
              types.observed(type) == seen && types.destroys(type) == writes &&
              (reason.empty() ? told.empty()
                              : told.find(reason) != std::string::npos);
          types.setReport({});
          if (!right) {
            std::cerr << name << ": another destruction "
                      << types.destroys(type) << types.observed(type).size()
                      << told << '\n';
            ++failures;
          }
        };
        expect("list", false, {false});
        expect("loud", true, {true});
        expect("other", true, {true});
        expect("seen", false, {false});
        // The item of the first node, and all of the nodes behind it.
        if (const auto parts = types.writingParts(
                named("loud").parameterTypes.front().arguments[0]);
            parts.size() != 2) {
          std::cerr << "loud: " << parts.size() << " parts are written\n";
          ++failures;
        }
        // Any class may stand behind the interface.
        expect("seen", true, {true}, true);
        // However many classes there are, each one can be looked at.
        expect("nested", false, {false});
        expect("boxed", true, {true}, false, "nest too deeply");
        return failures;
      });
}

// A destructor that promises not to look at the elements still destroys them.
// Raw pointers to them say nothing, only the type arguments do.
GTI_UNIT_TEST(region_check_destruction_behind_pointers) {
  return askTypes(
      R"(
import std.memory;
import std.mutex;
import std.string;
class View<lifetime a> { public: std::string_view<a> value;
  View(std::string_view<a> value) : value(value) {} };
class Peek<lifetime a> { public: std::string_view<a> value;
  Peek(std::string_view<a> value) : value(value) {} ~Peek() { auto last = this.value.size(); } };
interface Look<lifetime a> { int look(int&<a> at); };
[[unsafe_drop_unobserved]] class Keep<T> { mut T* at = nullptr;
  public: Keep() {} ~Keep() {} };
class Chain<T> { mut Keep<Chain<T>> next; mut Keep<T> item;
  public: Chain() {} };
[[unsafe_drop_unobserved]] class Fixed<lifetime a> { mut Peek<a>* at = nullptr;
  public: Fixed() {} ~Fixed() {} };
[[unsafe_drop_unobserved]] class FixedView<lifetime a> {
  mut View<a>* at = nullptr; public: FixedView() {} ~FixedView() {} };
[[unsafe_drop_unobserved]] class Cursor<lifetime a> {
  mut const Peek<a>* at = nullptr; public: Cursor() {} ~Cursor() {} };
struct Slot<lifetime a> { mut std::uninitialized<Peek<a>> raw{}; Slot() {} };
[[unsafe_drop_unobserved]] class Stored<lifetime a> { mut Slot<a> slot{};
  public: Stored() {} ~Stored() {} };
class Leaks<lifetime a> { mut Peek<a>* at = nullptr; public: Leaks() {} };
class Shape<lifetime a> { public: std::string_view<a> value;
  Shape(std::string_view<a> value) : value(value) {}
  virtual int sides() { return 0; } };
int lockedShape(std::mutex<Shape<_>>& x) { return 0; }
int lockedShapes(std::mutex<Shape<_>[2]>& x) { return 0; }
int sharedShape(std::shared_ptr<Shape<_>>& x) { return 0; }
int fixed(Fixed<_>& x) { return 0; }
int fixedView(FixedView<_>& x) { return 0; }
int cursor(Cursor<_>& x) { return 0; }
int stored(Stored<_>& x) { return 0; }
int leaks(Leaks<_>& x) { return 0; }
int lockedPlain(std::mutex<View<_>>& x) { return 0; }
int locked(std::mutex<Peek<_>>& x) { return 0; }
int quiet(Keep<View<_>>& x) { return 0; }
int loud(Keep<Peek<_>>& x) { return 0; }
int twice(Keep<Keep<Peek<_>>>& x) { return 0; }
int any(Keep<Look<_>>& x) { return 0; }
int shared(std::shared_ptr<Peek<_>>& x) { return 0; }
int plain(std::shared_ptr<View<_>>& x) { return 0; }
int chain(Chain<View<_>>& x) { return 0; }
int loudChain(Chain<Peek<_>>& x) { return 0; }
int main() { return 0; }
)",
      [](regions::TypeTable &types, const Named &named) {
        int failures = 0;
        for (const auto &[name, destroys] :
             {std::pair("quiet", false), std::pair("loud", true),
              std::pair("twice", true), std::pair("any", true),
              std::pair("shared", true), std::pair("plain", false),
              std::pair("chain", false), std::pair("loudChain", true),
              std::pair("lockedShape", false), std::pair("lockedShapes", false),
              std::pair("sharedShape", true), std::pair("fixed", true),
              std::pair("fixedView", false), std::pair("cursor", false),
              std::pair("stored", true), std::pair("leaks", false),
              std::pair("lockedPlain", false), std::pair("locked", true)}) {
          const SemanticType type =
              named(name).parameterTypes.front().arguments[0];
          // Both answers decide whether the end of a variable counts.
          if (types.destroys(type) != destroys ||
              types.observed(type) != std::vector{destroys}) {
            std::cerr << name << ": another destruction "
                      << types.destroys(type) << '\n';
            ++failures;
          }
        }
        return failures;
      });
}

// The object behind the pointer may end before what its destructor reads, and
// without such a destructor nothing is read.
GTI_UNIT_TEST(region_check_shared_owner_ends) {
  return check("shared owner ends", R"(
import std.memory;
import std.string;
import std.utility;
class View<lifetime a> { public: std::string_view<a> value;
  View(std::string_view<a> value) : value(value) {} };
class Peek<lifetime a> { public: std::string_view<a> value;
  Peek(std::string_view<a> value) : value(value) {} ~Peek() { auto last = this.value.size(); } };
[[unsafe_drop_unobserved]] class Keep<T> { mut T* at = nullptr;
  public: Keep() {} ~Keep() {} void hold(T value) mut {} };
void take(std::shared_ptr<Peek<_>> given) {}
int held() { mut Keep<Peek<_>> kept{}; std::string x{"one"}; kept.hold(Peek<_>(x.view()));
  return 0; }
int heldQuietly() { mut Keep<View<_>> kept{}; std::string x{"one"};
  kept.hold(View<_>(x.view())); return 0; }
int late() { mut std::shared_ptr<Peek<_>> kept{}; std::string x{"one"};
  kept = std::make_shared<Peek<_>>(Peek<_>(x.view())); return 0; }
int inOrder() { std::string x{"one"}; mut std::shared_ptr<Peek<_>> kept{};
  kept = std::make_shared<Peek<_>>(Peek<_>(x.view())); return 0; }
int quiet() { mut std::shared_ptr<View<_>> kept{}; std::string x{"one"};
  kept = std::make_shared<View<_>>(View<_>(x.view())); return 0; }
int givenAway() { mut std::shared_ptr<Peek<_>> kept{}; std::string x{"one"};
  kept = std::make_shared<Peek<_>>(Peek<_>(x.view())); take(std::move(kept));
  return 0; }
int changed() { mut std::string x{"one"}; mut std::shared_ptr<Peek<_>> kept{};
  kept = std::make_shared<Peek<_>>(Peek<_>(x.view())); x = std::string("two"); return 0; }
int main() { return held() + heldQuietly() + late() + inOrder() + quiet() +
  givenAway() + changed(); }
)",
               {{"held", rejected},
                {"heldQuietly", accepted},
                {"late", rejected},
                {"inOrder", accepted},
                {"quiet", accepted},
                {"givenAway", accepted},
                {"changed", rejected, "conflicts with a borrow"}});
}

// LC-4: a type that is taken by something that is taken is given.
GTI_UNIT_TEST(region_check_variance_of_callables) {
  return askTypes(
      R"(
import std.functional;
struct TakesText<lifetime a> {
  std::function_ref<void(std::string_view<a>)> f;
  TakesText(std::function_ref<void(std::string_view<a>)> f) : f(f) {}
};
struct Takes<T> {
  std::function_ref<void(T)> f;
  Takes(std::function_ref<void(T)> f) : f(f) {}
};
int once(TakesText<_>& x) { return 0; }
int twice(Takes<TakesText<_>>& x) { return 0; }
int main() { return 0; }
)",
      [](regions::TypeTable &types, const Named &named) {
        using enum RegionVariance;
        int failures = 0;
        // Each callable has a lifetime of its own as well.
        for (const auto &[name, variance] :
             {std::pair("once", std::vector{Contravariant, Covariant}),
              std::pair("twice",
                        std::vector{Covariant, Covariant, Contravariant})})
          if (types.layout(named(name).parameterTypes.front().arguments[0])
                  .variance != variance) {
            std::cerr << name << ": another variance\n";
            ++failures;
          }
        return failures;
      });
}

// A signature that could not be described stays so for every later body.
GTI_UNIT_TEST(region_check_failed_signature_stays) {
  return askTypes(
      classes + "int look(View<_>& x) { return 0; }\n"
                "int main() { return 0; }\n",
      [](regions::TypeTable &types, const Named &named) {
        const MirFunctionInstance &function = named("look");
        const std::vector<SemanticType> other{SemanticType::referenceTo(
            SemanticType(SemanticType::Int32), AccessMode::ReadOnly)};
        int told = 0;
        types.setReport([&](const std::string &) { ++told; });
        int failures = 0;
        for (int round = 0; round < 2; ++round) {
          const int before = told;
          (void)types.signature(
              {SchemeOwner::Kind::Function, function.declaration},
              MirBodyKind::Function, function.id, nullptr, {}, other,
              &function.returnType);
          failures += told == before;
        }
        if (failures != 0)
          std::cerr << "a failed signature was accepted\n";
        return failures;
      });
}

namespace {
// Hands the first object that a value holds on through a block parameter, and
// gives the later uses the parameter's name.
void passThroughParameter(MirBody &body) {
  for (std::size_t b = 0; b < body.blocks.size(); ++b)
    for (std::size_t i = 0; i < body.blocks[b].instructions.size(); ++i) {
      const MirInstruction made = body.blocks[b].instructions[i];
      const auto later = body.blocks[b].instructions.begin() + i + 1;
      if (made.tombstone || !made.result ||
          made.info.type.kind != SemanticType::Class ||
          std::none_of(later, body.blocks[b].instructions.end(),
                       [&](const MirInstruction &one) {
                         return !one.operands.empty() &&
                                one.operands.front().kind ==
                                    MirOperandKind::Value &&
                                one.operands.front().value == *made.result;
                       }))
        continue;
      MirValue passed = *body.findValue(*made.result);
      passed.id = body.values.size() + 1;
      // The rest keeps the block's name, which the ends of scopes go by.
      MirBlock first;
      first.id = body.blocks.size() + 1;
      first.reachable = true;
      MirBlock &rest = body.blocks[b];
      for (MirBlock &block : body.blocks)
        for (MirBlockId *target :
             {&block.terminator.target, &block.terminator.elseTarget})
          if (*target == rest.id)
            *target = first.id;
      if (body.entry == rest.id)
        body.entry = first.id;
      first.parameters = std::exchange(rest.parameters, {});
      passed.definitionBlock = rest.id;
      passed.definition = 0;
      rest.parameters.push_back({.value = passed.id, .type = passed.info.type});
      first.instructions.assign(rest.instructions.begin(),
                                rest.instructions.begin() + i + 1);
      rest.instructions.erase(rest.instructions.begin(),
                              rest.instructions.begin() + i + 1);
      for (MirInstruction &later : rest.instructions)
        for (MirOperand &operand : later.operands)
          if (operand.kind == MirOperandKind::Value &&
              operand.value == *made.result)
            operand.value = passed.id;
      first.terminator.kind = MirTerminatorKind::Goto;
      first.terminator.target = rest.id;
      MirOperand handed;
      handed.kind = MirOperandKind::Value;
      handed.value = *made.result;
      handed.type = passed.info.type;
      first.terminator.targetArguments.push_back(handed);
      body.values.push_back(std::move(passed));
      body.blocks.push_back(std::move(first));
      return;
    }
  throw std::runtime_error("no object");
}
} // namespace

// A block's parameter takes the borrows of what the jump hands on.
GTI_UNIT_TEST(region_check_block_parameters) {
  const std::string source = classes + R"(
int late() {
  mut int x = 1;
  View<_> made{x};
  View<_> view = made;
  x = 2;
  return view.get();
}
int early() {
  mut int x = 1;
  View<_> made{x};
  View<_> view = made;
  int seen = view.get();
  x = 2;
  return seen;
}
int main() { return late() + early(); }
)";
  const std::vector<Expected> expected{
      {"late", rejected, "conflicts with a borrow"}, {"early", accepted}};
  return check("as lowered", source, expected) +
         check("through a parameter", source, expected,
               [](const HirProgram &hir, MirProgram &mir) {
                 passThroughParameter(bodyOf(hir, mir, "late"));
                 passThroughParameter(bodyOf(hir, mir, "early"));
               });
}

// LC-9: an override that takes more for granted than its base, or returns
// another lifetime. Today's compiler refuses both, so the schemes are changed.
GTI_UNIT_TEST(region_check_override_clauses) {
  class Changed : public RegionSchemeProvider {
  public:
    Changed(RegionSchemeProvider &from, const HirProgram &hir) : from(from) {
      for (const HirClassInstance &owner : hir.classInstances())
        for (const HirFunctionInstance &function : hir.functionInstances())
          if (owner.source && owner.source->name().lexeme == "Other" &&
              function.owner == owner.id) {
            RegionScheme scheme = from.regionScheme(
                {SchemeOwner::Kind::Function, function.declaration});
            if (scheme.result && !scheme.result->regions.empty())
              scheme.result->regions[0] = scheme.parameters[1].regions[0];
            else
              scheme.declared.push_back(
                  {scheme.parameters[1].regions[0],
                   scheme.parameters[0].arguments[0].regions[0]});
            changed.emplace(function.declaration, std::move(scheme));
          }
    }
    PersistentInstanceIdentities
    instanceIdentities(const HirProgram &program) const override {
      return from.instanceIdentities(program);
    }
    const RegionScheme &regionScheme(const SchemeOwner &owner) override {
      const auto found = changed.find(owner.id);
      return owner.kind == SchemeOwner::Kind::Function && found != changed.end()
                 ? found->second
                 : from.regionScheme(owner);
    }
    RegionTypes
    substituteRegionTypes(const std::vector<RegionType> &types,
                          const RegionSubstitution &substitution,
                          const std::unordered_set<SchemeRegion> &repeated,
                          const RegionSource &fresh) override {
      return from.substituteRegionTypes(types, substitution, repeated, fresh);
    }
    RegionTypes freshRegionType(const SemanticType &type,
                                const RegionSource &fresh) override {
      return from.freshRegionType(type, fresh);
    }
    RegionTypes instanceRegionType(const SemanticType &type,
                                   const RegionSource &fresh) override {
      return from.instanceRegionType(type, fresh);
    }
    const RegionScheme &lambdaScheme(const SemanticType &type) override {
      return from.lambdaScheme(type);
    }
    WrittenLocal writtenLocalType(const SchemeOwner &body,
                                  const VariableDecl &local,
                                  const RegionSource &fresh) override {
      return from.writtenLocalType(body, local, fresh);
    }
    WrittenRegions writtenRegions(const SchemeOwner &body,
                                  const Expr &expression,
                                  const RegionSource &fresh) override {
      return from.writtenRegions(body, expression, fresh);
    }

    std::vector<SchemeOwner>
    intrinsicDeclarations(IntrinsicKind kind) override {
      return from.intrinsicDeclarations(kind);
    }

    std::vector<const Stmt *> declarations() override {
      return from.declarations();
    }

    std::map<std::size_t, RegionScheme> changed;

  private:
    RegionSchemeProvider &from;
  };
  RegionCheckReport report;
  std::size_t changes = 0;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    Changed changed(schemes, hir);
    changes = changed.changed.size();
    report = checkRegions(hir, mir, changed);
  };
  std::string source = classes + R"(
interface Pick {
  int&<a> pick<lifetime a, lifetime b>(int&<a> left, int&<b> right);
  void put<lifetime a, lifetime b>(mut View<a>& left, int&<b> right) mut;
};
)";
  for (const std::string name : {"Same", "Other"})
    source += "class " + name + R"( : public Pick {
public:
  )" + name + R"(() = default;
  int&<a> pick<lifetime a, lifetime b>(int&<a> left, int&<b> right) override {
    return left;
  }
  void put<lifetime a, lifetime b>(mut View<a>& left, int&<b> right) mut override {}
};
)";
  source += "int main() { return 0; }\n";
  (void)Frontend(options).analyze(
      std::filesystem::current_path() / "regions.gti", source, {}, {}, {});
  int failures = changes != 2;
  for (const auto &[name, wrong] :
       {std::pair("Same::pick", false), std::pair("Same::put", false),
        std::pair("Other::pick", true), std::pair("Other::put", true)}) {
    // An empty override without errors is not listed.
    bool right = !wrong;
    for (const RegionBodyReport &body : report.bodies)
      if (body.name == name)
        right = std::ranges::any_of(body.errors, [](const auto &error) {
                  return error.message.starts_with("the override needs") &&
                         error.borrow && error.borrow->line != 0;
                }) == wrong;
    if (!right) {
      std::cerr << name << ": another comparison\n";
      ++failures;
    }
  }
  return failures;
}

// MIR passes an owner by value to an operation that borrows it. The borrow is
// of the place that the owner was read from.
GTI_UNIT_TEST(region_check_owners_by_value) {
  return check(
      "owners by value", "import std.array;\nint main() { return 0; }\n",
      {{"late", rejected, "conflicts with a borrow"}, {"early", accepted}}, {},
      R"(export module array;
import std.memory;
import "detail/memory_capabilities.gti";
namespace std {
int late(mut gti_internal::unique_owner<int> owner,
         mut gti_internal::unique_owner<int> other) {
  int& seen = gti_internal::unique_owner_borrow(owner);
  gti_internal::unique_owner_swap(owner, other);
  return seen;
}
int early(mut gti_internal::unique_owner<int> owner,
          mut gti_internal::unique_owner<int> other) {
  int seen = gti_internal::unique_owner_borrow(owner);
  gti_internal::unique_owner_swap(owner, other);
  return seen;
}
}
)");
}

// An operation that empties or fills a storage ends the object in it, so no
// borrow of that object may be in use.
// Changed: std/array.gti is a library that uses the storage itself. No program
// gets there: `gti_internal` belongs to the standard library, and there only
// std/polymorphic.gti uses the storage, as a private field. What it lends
// borrows the whole object, and what changes the storage takes that mutably.
// Two rules see it, the access of the operation (regions/body.cpp:5404) and the
// end of the old object (`destroyPart`). The case fails when both are broken.
GTI_UNIT_TEST(region_check_replaced_in_a_storage) {
  return check("replaced in a storage",
               "import std.array;\nint main() { return 0; }\n",
               {{"emptied", rejected, "conflicts with a borrow"},
                {"filled", rejected, "conflicts with a borrow"},
                {"read", accepted}},
               {},
               R"(export module array;
import std.polymorphic;
namespace std {
class Shape {
public:
  Shape() {}
  virtual int area() { return 0; }
};
class Square : public Shape {
  int side;
public:
  Square(int side) : Shape(), side(side) {}
  int area() override { return this.side; }
};
int emptied() {
  mut gti_internal::polymorphic_storage<Shape, 64, 8> slot =
      gti_internal::polymorphic_storage<Shape, 64, 8>();
  gti_internal::polymorphic_storage_construct(slot, Square(2));
  Shape& seen = gti_internal::polymorphic_storage_read(slot);
  gti_internal::polymorphic_storage_reset(slot);
  return seen.area();
}
int filled() {
  mut gti_internal::polymorphic_storage<Shape, 64, 8> slot =
      gti_internal::polymorphic_storage<Shape, 64, 8>();
  gti_internal::polymorphic_storage_construct(slot, Square(2));
  Shape& seen = gti_internal::polymorphic_storage_read(slot);
  gti_internal::polymorphic_storage_construct(slot, Square(3));
  return seen.area();
}
int read() {
  mut gti_internal::polymorphic_storage<Shape, 64, 8> slot =
      gti_internal::polymorphic_storage<Shape, 64, 8>();
  gti_internal::polymorphic_storage_construct(slot, Square(2));
  int seen = gti_internal::polymorphic_storage_read(slot).area();
  gti_internal::polymorphic_storage_reset(slot);
  return seen;
}
}
)");
}

// Whoever ends a value asks what the class of the value says. So every
// operation of MIR is in one of two lists: it ends a value and asks, or it ends
// none, and the list says why. A new operation is in neither, and the case
// fails. One that ends a value needs a place in regions/body.cpp that asks, and
// a program `object_end_*` that this place refuses.
template <typename Kind> struct EndsNothing {
  std::string_view why;
  std::vector<Kind> kinds;
};
template <typename Kind>
int checkEnds(std::string_view what, std::size_t count,
              const std::vector<Kind> &asks,
              const std::vector<EndsNothing<Kind>> &others) {
  int failures = 0;
  const auto fail = [&](Kind kind, std::string_view why) {
    std::cerr << what << ' ' << name(kind) << ": " << why << '\n';
    ++failures;
  };
  std::map<Kind, int> listed;
  for (const Kind kind : asks)
    ++listed[kind];
  for (const EndsNothing<Kind> &group : others)
    for (const Kind kind : group.kinds)
      ++listed[kind];
  for (std::size_t i = 0; i < count; ++i) {
    const auto kind = static_cast<Kind>(i);
    if (listed[kind] != 1)
      fail(kind, listed[kind] == 0
                     ? "does it end a value? It is in neither list"
                     : "it is listed twice");
  }
  return failures;
}

// Each lifetime that the source writes in a callable's result is its own, also
// where the type is an argument in an expression.
GTI_UNIT_TEST(region_check_written_result_with_two_lifetimes) {
  return check("written result", R"(
import std.async;
import std.functional;
import std.optional;
import std.string_view;
class Two<lifetime a, lifetime z> {
public:
  std::string_view<a> first;
  std::string_view<z> second;
  Two(std::string_view<a> first, std::string_view<z> second)
      : first(first), second(second) {}
};
void same<lifetime a, lifetime z>(std::string_view<a> x, std::string_view<z> y) {
  auto made = std::optional<std::function_ptr<Two<a, z>()>>();
}
void task<lifetime a, lifetime z>(std::string_view<a> x, std::string_view<z> y) {
  auto made = std::optional<std::function<std::task<Two<a, z>>()>>();
}
std::optional<std::function_ptr<Two<a, z>()>> swapped<lifetime a, lifetime z>(
    std::string_view<a> x, std::string_view<z> y) {
  return std::optional<std::function_ptr<Two<z, a>()>>();
}
int main() { return 0; }
)",
               {{"same", accepted},
                {"task", accepted},
                {"swapped", rejected, "must outlive the result's lifetime"}},
               {}, {}, true);
}

// The object ends while its variable goes on. Both that and the end of the
// variable ask for its lifetimes, so each is enough alone.
GTI_UNIT_TEST(region_check_object_replaced_before_its_variable_ends) {
  return check("object replaced", R"(
import std.memory;
import std.optional;
import std.ref_cell;
import std.string;
import std.string_view;
import std.utility;
import std.vector;
class Slot<lifetime z> {
public:
  mut std::string_view<z> text;
  Slot(std::string_view<z> text) : text(text) {}
};
class Ref<T, lifetime z> {
  T&<z> target;
public:
  Ref(T&<z> target) : target(target) {}
};
// `seen` can only exist while `a` outlives `z`, so the destructor may count on it.
class Keeper<lifetime a, lifetime z> {
  std::vector<Ref<std::string_view<a>, z>> seen;
  std::shared_ptr<std::ref_cell<Slot<z>>> out;
public:
  mut std::string_view<a> text;
  Keeper(std::shared_ptr<std::ref_cell<Slot<z>>> out, std::string_view<a> text)
      : seen(std::vector<Ref<std::string_view<a>, z>>()), out(std::move(out)), text(text) {}
  ~Keeper() { mut auto slot = this.out->borrow_mut(); (*slot).text = this.text; }
};
int reset() {
  auto out = std::make_shared<std::ref_cell<Slot<_>>>(Slot("first"));
  {
    std::string local{"a text that is long enough to live on the heap"};
    mut Keeper<_, _> keeper{out.clone(), "start"};
    mut std::optional<Keeper<_, _>> maybe{std::move(keeper)};
    (*maybe).text = local.view();
    maybe.reset();
  }
  auto last = out->borrow();
  return (*last).text.size() > 0 ? 0 : 1;
}
int assigned() {
  auto out = std::make_shared<std::ref_cell<Slot<_>>>(Slot("first"));
  {
    std::string local{"a text that is long enough to live on the heap"};
    mut Keeper<_, _> keeper{out.clone(), "start"};
    keeper.text = local.view();
    keeper = Keeper<_, _>(out.clone(), "again");
  }
  auto last = out->borrow();
  return (*last).text.size() > 0 ? 0 : 1;
}
int resetLiteral() {
  auto out = std::make_shared<std::ref_cell<Slot<_>>>(Slot("first"));
  {
    std::string local{"a text that is long enough to live on the heap"};
    mut Keeper<_, _> keeper{out.clone(), "start"};
    mut std::optional<Keeper<_, _>> maybe{std::move(keeper)};
    (*maybe).text = "longer lived";
    maybe.reset();
  }
  auto last = out->borrow();
  return (*last).text.size() > 0 ? 0 : 1;
}
int assignedLiteral() {
  auto out = std::make_shared<std::ref_cell<Slot<_>>>(Slot("first"));
  {
    std::string local{"a text that is long enough to live on the heap"};
    mut Keeper<_, _> keeper{out.clone(), "start"};
    keeper.text = "longer lived";
    keeper = Keeper<_, _>(out.clone(), "again");
  }
  auto last = out->borrow();
  return (*last).text.size() > 0 ? 0 : 1;
}
int main() { return 0; }
)",
               {{"reset", rejected, "the end of its value"},
                {"assigned", rejected, "the end of its value"},
                {"resetLiteral", accepted},
                {"assignedLiteral", accepted}},
               {}, {}, true);
}

GTI_UNIT_TEST(region_check_every_end_of_a_value_asks) {
  using M = MirInstructionKind;
  int failures = checkEnds<M>(
      "instruction", std::size_t(M::Count),
      // `Generator::end` asks for the first two, `Generator::store` for what an
      // assignment replaces.
      {M::Drop, M::CleanupBeforeAssign, M::Assign},
      {{"runs a body, which ends its own values; the call answers for its "
        "signature",
        {M::Call, M::CallBody, M::Construct, M::InitializeBase}},
       {"the place is empty before", {M::Initialize, M::AllocateObject}},
       {"moves the duty to end a value, and does not end it",
        {M::Move, M::Lifecycle}},
       {"reads, computes or borrows",
        {M::Compute, M::Load, M::Borrow, M::ActivateBorrow, M::CallInput,
         M::EndBorrow, M::ParkRangeCursor, M::RestoreRangeCursor}},
       {"changes a number or an address", {M::Modify}},
       {"globals hold only `static`",
        {M::EnsureThreadLocal, M::DrainThreadLocals, M::BeginThreadLocals}},
       {"the state of an async frame. Its body ends its variables",
        {M::AsyncCurrentWaker, M::AsyncLoadState, M::AsyncStoreState,
         M::AsyncComplete}}});
  using O = MirOperation;
  failures += checkEnds<O>(
      "operation", mirOperationCount, {},
      {{"computes a value. What it replaces is the instruction's to end",
        {O::None,
         O::Literal,
         O::EnumConstant,
         O::Aggregate,
         O::Index,
         O::Identity,
         O::Convert,
         O::Closure,
         O::NativeCallback,
         O::FunctionItem,
         O::PayloadConstruct,
         O::PayloadExtract,
         O::AddressOf,
         O::PointerAdd,
         O::PointerSubtract,
         O::PointerDifference,
         O::Comma,
         O::Add,
         O::Subtract,
         O::Multiply,
         O::Divide,
         O::Remainder,
         O::BitwiseAnd,
         O::BitwiseOr,
         O::BitwiseXor,
         O::ShiftLeft,
         O::ShiftRight,
         O::Equal,
         O::NotEqual,
         O::Less,
         O::LessEqual,
         O::Greater,
         O::GreaterEqual,
         O::Positive,
         O::Negate,
         O::LogicalNot,
         O::BitwiseNot,
         O::Assign,
         O::AddAssign,
         O::SubtractAssign,
         O::MultiplyAssign,
         O::DivideAssign,
         O::RemainderAssign,
         O::BitwiseAndAssign,
         O::BitwiseOrAssign,
         O::BitwiseXorAssign,
         O::ShiftLeftAssign,
         O::ShiftRightAssign,
         O::PreIncrement,
         O::PreDecrement,
         O::PostIncrement,
         O::PostDecrement}}});
  using I = IntrinsicKind;
  const std::vector<I> asks{I::ObjectDestroy, I::OptionalStorageReset,
                            I::PolymorphicStorageReset,
                            I::ConstantDestroyChars};
  failures += checkEnds<I>(
      "intrinsic", intrinsicKindCount, asks,
      {{"no library type has this storage any more, and a program cannot name "
        "it",
        {I::OptionalStorageConstruct}},
       {"runs a body, which ends its own values; the call answers for its "
        "signature",
        {I::DefaultTypeParameterConstruction, I::FunctionPointerInvoke,
         I::ExactTypeParameterConstruction, I::MetaConstruct,
         I::ObjectConstruct, I::ObjectConstructOwned}},
       {"the runtime ends the task, and `runTask` asks for it",
        {I::ThreadSpawn, I::ThreadScope}},
       {"the task was asked for when it started; its result moves out",
        {I::ThreadJoin, I::ThreadResultTake, I::ThreadAutoJoin}},
       {"a class with a borrow cannot be stored there (GTI-S2019)",
        {I::PolymorphicStorageConstruct}},
       {"a task runs to its end, where its body ends its variables; a task "
        "that a group owns borrows nothing (GTI-S2140)",
        {I::AsyncTaskTake, I::AsyncTaskRelease, I::AsyncTaskAdopt,
         I::AsyncGroupRelease, I::AsyncWakerResume}},
       {"moves or exchanges values, and each stays somewhere",
        {I::Move, I::UniqueOwnerSwap, I::UniqueOwnerUpcast,
         I::SharedOwnerFromUnique, I::SharedOwnerSwap, I::SharedOwnerUpcast,
         I::RestoringExchange, I::RestoringSwap, I::RestoringIndexedSwap,
         I::ObjectRelocate, I::ObjectRelocateRange, I::ObjectTake,
         I::ObjectInitializeOwned, I::ObjectRelocateOwned}},
       {"only allocates, or frees bytes without an object",
        {I::AllocateUniqueOwner, I::ConstantAllocate, I::ConstantRelease}},
       {"makes a value, a borrow or an address",
        {I::UniqueOwnerBorrow,
         I::UniqueOwnerBorrowMut,
         I::OptionalStorageRead,
         I::OptionalStorageReadMut,
         I::PolymorphicStorageRead,
         I::PolymorphicStorageReadMut,
         I::EraseReference,
         I::EraseReferenceMut,
         I::RestoreReference,
         I::RestoreReferenceMut,
         I::FunctionPointerFromItem,
         I::ThreadHandleEmpty,
         I::MutexGuardRead,
         I::MutexGuardReadMut,
         I::SharedOwnerEmpty,
         I::SharedOwnerClone,
         I::SharedOwnerBorrow,
         I::MetaFieldGet,
         I::MetaFieldGetMut,
         I::RawBorrow,
         I::RawBorrowMut,
         I::RawPointerConversion,
         I::TextViewFromAddress,
         I::CStringFromAddress,
         I::ObjectBorrowOwned,
         I::ObjectBorrowOwnedMut,
         I::TextViewNarrow,
         I::AsyncTaskFrame,
         I::AsyncGroupMake,
         I::AsyncWakerNone,
         I::ConstantConstructText}},
       {"numbers, flags and locks only",
        {I::NumericTypeParameterConversion,
         I::NumericAliasConversion,
         I::UniqueOwnerIsNull,
         I::IntegerWrappingAdd,
         I::IntegerWrappingSubtract,
         I::IntegerWrappingMultiply,
         I::IntegerSaturatingAdd,
         I::IntegerSaturatingSubtract,
         I::IntegerSaturatingMultiply,
         I::IntegerAddOverflows,
         I::IntegerSubtractOverflows,
         I::IntegerMultiplyOverflows,
         I::StorageBoundsCheck,
         I::OptionalStorageHasValue,
         I::PolymorphicStorageHasValue,
         I::StringViewSize,
         I::StringViewEmpty,
         I::ArrayRangeBegin,
         I::ArraySize,
         I::ThreadJoinable,
         I::AtomicLoad,
         I::AtomicStore,
         I::AtomicExchange,
         I::AtomicCompareExchange,
         I::AtomicWait,
         I::AtomicNotifyOne,
         I::AtomicNotifyAll,
         I::MutexLock,
         I::MutexUnlock,
         I::MutexGuardActive,
         I::MutexLockFailure,
         I::SharedOwnerIsNull,
         I::SharedOwnerUseCount,
         I::SimdAdd,
         I::SimdSubtract,
         I::SimdMultiply,
         I::SimdDivide,
         I::SimdEqual,
         I::SimdLess,
         I::EnumUnderlyingValue,
         I::ObjectSize,
         I::ObjectAlignment,
         I::AtomicFetchAddWrapping,
         I::AtomicFetchSubWrapping,
         I::AsyncTaskReady,
         I::AsyncGroupSlot,
         I::AsyncWakerIsNone,
         I::AsyncWakerDone,
         I::AsyncWakerNext,
         I::AsyncWakerSetNext,
         I::AsyncWakerWaiter,
         I::AsyncWakerSetWaiter,
         I::AsyncWakerWait,
         I::AsyncWakerSetWait,
         I::AsyncWakerSibling,
         I::AsyncWakerSetSibling,
         I::AsyncWakerFlags,
         I::AsyncWakerSetFlags,
         I::AsyncWakerPark,
         I::AsyncWakerSetPark,
         I::AsyncWakerWaitToken,
         I::AsyncWakerSetWaitToken,
         I::AsyncWakerGroup,
         I::AsyncWakerSetGroup,
         I::AsyncReportBegin,
         I::AsyncWakerReport,
         I::AsyncFailureCleanupActive}},
       {"checks something, or ends the program",
        {I::RequireKey, I::RequireContainerArgument, I::Panic,
         I::FailEmptyOwner, I::FailInactiveValue, I::FailInactiveError,
         I::RequireVacantStorage, I::RequireLiveStorage,
         I::RequireRelocationCapacity, I::RequireRelocationSource,
         I::RequireRelocationDestination, I::RequireAllocation}},
       {"a fact of the source, known while compiling",
        {I::None,
         I::SyntaxSize,
         I::SyntaxText,
         I::SyntaxKind,
         I::SyntaxAdjacent,
         I::SyntaxRawText,
         I::SyntaxInterpolations,
         I::SyntaxLex,
         I::SyntaxRawSpan,
         I::SyntaxSlice,
         I::SyntaxGroup,
         I::SyntaxSpan,
         I::SyntaxLiteral,
         I::SyntaxStringLiteral,
         I::SyntaxPunctuation,
         I::SyntaxIdentifier,
         I::SyntaxKeyword,
         I::SyntaxFresh,
         I::SyntaxReference,
         I::SyntaxJoin,
         I::SyntaxParse,
         I::SyntaxSplice,
         I::SyntaxFail,
         I::SyntaxFailRelated,
         I::SyntaxReadStringLiteral,
         I::SyntaxStringValue,
         I::SyntaxSourceSpan,
         I::MacroCaller,
         I::MacroDefinition,
         I::MacroPackageName,
         I::MacroHasDependency,
         I::MacroDependency,
         I::MacroRead,
         I::MacroFileFound,
         I::MacroFileContents,
         I::MacroFilePath,
         I::MacroFileSpan,
         I::SourceFileName,
         I::SourceFunctionName,
         I::SourceLine,
         I::SourceColumn,
         I::SourceExpressionText,
         I::MetaFieldCount,
         I::MetaFieldName,
         I::MetaFieldIsPublic,
         I::MetaFieldHasDefault,
         I::MetaTypeName,
         I::MetaTypeIdentity,
         I::MetaTypeKind,
         I::MetaFieldAttributeCount,
         I::MetaFieldHasAttribute,
         I::MetaTypeAttributeCount,
         I::MetaTypeHasAttribute,
         I::MetaTypeTrait,
         I::MetaTypeRelation,
         I::MetaEnumeratorCount,
         I::MetaEnumeratorName,
         I::MetaEnumeratorValue,
         I::MetaPayloadCount,
         I::MetaPayloadName,
         I::MetaBaseCount,
         I::MetaArgumentCount,
         I::MetaMethodCount,
         I::MetaMethodName,
         I::MetaMethodTrait,
         I::MetaMethodParameterCount,
         I::MetaParameterName,
         I::MetaConstructorCount,
         I::MetaConstructorParameterCount,
         I::MetaConstructorParameterName,
         I::MetaDeclarationLine,
         I::MetaDeclarationFile,
         I::MetaTypePrimaryName,
         I::MetaFieldAttribute,
         I::MetaTypeAttribute,
         I::MetaFieldDefault,
         I::ConstantEvaluation}}});
  // `Generator::intrinsic` asks by this effect.
  for (std::size_t i = 0; i < intrinsicKindCount; ++i) {
    const auto kind = static_cast<I>(i);
    if (effects(kind).dropsValue !=
        (std::ranges::find(asks, kind) != asks.end())) {
      std::cerr << name(kind) << ": its effects and the list disagree\n";
      ++failures;
    }
  }
  return failures;
}

// The inline storage of an erased value does not name the class in it, so
// nobody could ask that class what its destructor counts on. No class with a
// borrow gets there. Without this rule the construction would have to prove it.
GTI_UNIT_TEST(region_check_inline_storage_takes_no_borrow) {
  const auto refused = [](const std::string &field, const std::string &value) {
    const auto root = std::filesystem::path(__FILE__)
                          .parent_path()
                          .parent_path()
                          .parent_path() /
                      "stdlib";
    const std::unordered_map<std::string, std::string> overlay{
        {std::filesystem::weakly_canonical(root / "std/array.gti").string(),
         "export module array;\nimport std.polymorphic;\n"
         "import std.string_view;\nnamespace std {\n"
         "class Shape { public: Shape() {} virtual int area() { return 0; } "
         "};\n"
         "class Named<lifetime a> : public Shape {\n  " +
             field + " name;\npublic:\n  Named(" + field +
             " name) : Shape(), name(name) {}\n};\n"
             "void keep() {\n"
             "  mut gti_internal::polymorphic_storage<Shape, 64, 8> slot =\n"
             "      gti_internal::polymorphic_storage<Shape, 64, 8>();\n"
             "  gti_internal::polymorphic_storage_construct(slot, Named<_>(" +
             value + "));\n}\n}\n"}};
    const auto result =
        Frontend({}).analyze(std::filesystem::current_path() / "regions.gti",
                             "import std.array;\nint main() { return 0; }\n",
                             {root / "prelude.gti"}, overlay, {root});
    return std::ranges::any_of(
        result.diagnostics, [](const Diagnostic &diagnostic) {
          return diagnostic.code == "GTI-S2019" &&
                 diagnostic.message.contains("no checked borrowed state");
        });
  };
  return int(!refused("std::string_view<a>", "\"text\"")) +
         int(refused("int", "1"));
}

// The two views exchange what they borrow.
GTI_UNIT_TEST(region_check_swapped_texts) {
  return check("swapped texts", R"(
import std.string;
import std.string_view;
import std.utility;
int leaves() {
  std::string outer = "a text that is long enough";
  mut std::string_view kept = outer.view();
  {
    std::string local = "another text that is long enough";
    mut std::string_view inner = local.view();
    std::swap(kept, inner);
  }
  return int(kept.size());
}
int stays() {
  std::string outer = "a text that is long enough";
  std::string other = "another text that is long enough";
  mut std::string_view kept = outer.view();
  {
    mut std::string_view inner = other.view();
    std::swap(kept, inner);
  }
  return int(kept.size());
}
int main() { return leaves() + stays(); }
)",
               {{"leaves", rejected, "conflicts with a borrow"},
                {"swap", accepted},
                {"stays", accepted}});
}

// Programs of an independent review that looked for borrows this check loses.
GTI_UNIT_TEST(region_check_reviewed_programs) {
  return check("loops", R"(import std.string;
import std.string_view;
import std.utility;
import std.vector;
class View<lifetime a> { public: int&<a> value; View(int&<a> value) : value(value) {} int get() { return this.value; } };
std::string long_text() { return std::string("a text long enough for the heap, yes"); }
std::string other_text() { return std::string("another text, which is longer than the first one was, so new storage"); }
bool yes() { return true; }
int loopLocal() { int outer = 1; mut View<_> v{outer}; for (mut int i = 0; i < 2; ++i) { int local = i; v = View<_>(local); } return v.get(); }
int movedThenViewed() { mut std::string s = long_text(); std::string t = std::move(s); s = other_text(); std::string_view v = s.view(); return int(v.size()) - 68 + int(t.size()) - 36; }
int assignedInLoop() { mut std::string s = long_text(); std::string_view v = s.view(); mut int n = 0; for (mut int i = 0; i < 2; ++i) { n = n + int(v.size()); s = other_text(); } return n; }
int reassignedOnSecond() { mut std::string s = long_text(); mut std::string_view v = s.view(); mut int i = 0; while (i < 2) { if (i == 1) { s = other_text(); } i = i + int(v.size()); } return i; }
int doWhileLocal() { int outer = 1; mut View<_> v{outer}; mut int i = 0; do { int local = i; if (i == 0) { v = View<_>(local); } i = i + 1; } while (i < 2); return v.get(); }
int breakCarries() { int outer = 1; mut View<_> v{outer}; while (yes()) { int local = 5; v = View<_>(local); break; } return v.get(); }
int continueCarries() { int outer = 1; mut View<_> v{outer}; for (mut int i = 0; i < 3; ++i) { int local = i; if (i == 1) { v = View<_>(local); continue; } } return v.get(); }
int grownWhileRead() { mut std::vector<int> items{}; items.push_back(1); mut int n = 0; for (int& e : items) { items.push_back(2); n = n + e; } return n; }
int main() { return 0; }
)",
               {{"loopLocal", rejected},
                {"movedThenViewed", accepted},
                {"assignedInLoop", rejected},
                {"reassignedOnSecond", rejected},
                {"doWhileLocal", rejected},
                {"breakCarries", rejected},
                {"continueCarries", rejected},
                {"grownWhileRead", rejected}}) +
         check("values", R"(import std.string;
import std.string_view;
import std.utility;
import std.vector;
class View<lifetime a> { public: int&<a> value; View(int&<a> value) : value(value) {} int get() { return this.value; } };
class Plain { public: mut int n = 3; Plain() = default; View look() { return View<_>(this.n); } int&<this> at() { return this.n; } };
class Loud { public: mut int n = 3; Loud() = default; ~Loud() { this.n = 0; } View look() { return View<_>(this.n); } int&<this> at() { return this.n; } };
std::string long_text() { return std::string("a text long enough for the heap, yes"); }
std::string other_text() { return std::string("another text, which is longer than the first one was, so new storage"); }
bool yes() { return true; }
bool keep(mut std::string_view& into, std::string_view from) { into = from; return true; }
enum Maybe<lifetime a> { some(int&<a> r), none };
enum Word { text(std::string_view t), none };
int read(Maybe<_> m) { switch (m) { case Maybe::some(auto& r): return r; case Maybe::none: return 0; } return 0; }
int size(Word w) { switch (w) { case Word::text(auto& t): return int(t.size()); case Word::none: return 0; } return 0; }
int readInExpression() { int n = int((yes() ? long_text() : other_text()).view().size()); return n - 36; }
int shortCircuit() { std::string base = long_text(); mut std::string_view v = base.view(); bool b = yes() && keep(v, long_text().view()); return int(v.size()) - 36 + (b ? 0 : 1); }
int switchArm() { std::string keep = long_text(); mut std::string_view v = keep.view(); switch (1) { case 1: v = long_text().view(); break; default: break; } return int(v.size()) - 36; }
int condition() { std::string keep = long_text(); mut std::string_view v = keep.view(); if ((v = long_text().view()).size() > 0u64) { return int(v.size()) - 36; } return 1; }
int comma() { int outer = 1; mut View<_> v{outer}; { int local = 5; int z = (v = View<_>(local), 0); } return v.get(); }
int payloadOfLocal() { mut Word w = Word::none; { std::string local = long_text(); w = Word::text(local.view()); } return size(w) - 36; }
int payloadOwner() { mut std::string s = long_text(); mut Word w = Word::none; w = Word::text(s.view()); s = other_text(); return size(w) - 36; }
int arrayOfViews() { int outer = 1; mut View<_>[2] all = {View<_>(outer), View<_>(outer)}; { int local = 2; all[1] = View<_>(local); } return all[1].get() - 2; }
int main() { return 0; }
)",
               {{"readInExpression", accepted},
                {"shortCircuit", rejected},
                {"switchArm", rejected},
                {"condition", rejected},
                {"comma", rejected},
                {"payloadOfLocal", rejected},
                {"payloadOwner", rejected},
                {"arrayOfViews", rejected}}) +
         check("guards in arms", R"(import std.string;
import std.string_view;
import std.utility;
import std.vector;
bool yes() { return true; }
class View<lifetime a> { int&<a> value; public: View(int&<a> value) : value(value) {} int get() { return this.value; } };
class Guard<lifetime a> { public: mut int&<a> owner; Guard(mut int&<a> v) : owner(v) {} ~Guard() { this.owner = 0; } };
class Reads<lifetime a> { public: int&<a> owner; Reads(int&<a> v) : owner(v) {} ~Reads() { int n = this.owner; } };
std::vector<View<a>> list_of<lifetime a>(int&<a> x) { mut std::vector<View<_>> list{}; list.push_back(View<_>(x)); return list; }
std::vector<View<a>> wrap<lifetime a>(std::vector<View<a>> l) { return l; }
bool keep<lifetime a>(mut std::vector<View<a>>& into, int&<a> x) { into.push_back(View<_>(x)); return true; }
std::vector<View<a>> nestedArms<lifetime a>(mut int&<a> x, int&<a> y) { return yes() ? (yes() ? list_of(Guard<_>(x).owner) : list_of(y)) : list_of(y); }
std::vector<View<a>> throughCall<lifetime a>(mut int&<a> x, int&<a> y) { return wrap(yes() ? list_of(Guard<_>(x).owner) : list_of(y)); }
std::vector<View<a>> readsArms<lifetime a>(mut int&<a> x, int&<a> y) { return yes() ? list_of(Reads<_>(y).owner) : wrap(list_of(Reads<_>(y).owner)); }
std::vector<View<a>> inCondition<lifetime a>(mut int&<a> x, int&<a> y) { return Guard<_>(x).owner == 7 ? list_of(y) : list_of(y); }
std::vector<View<a>> intoList<lifetime a>(mut int&<a> x, int&<a> y) { mut std::vector<View<_>> l = list_of(y); bool b = yes() && keep(l, Guard<_>(x).owner); return l; }
std::vector<View<a>> switchArms<lifetime a>(mut int&<a> x, int&<a> y) { switch (y) { case 2: return list_of(Guard<_>(x).owner); default: return list_of(y); } return list_of(y); }
std::vector<View<a>> inLoop<lifetime a>(mut int&<a> x, int&<a> y) { mut std::vector<View<_>> l = list_of(y); for (mut int i = 0; i < 2; ++i) { l = i == 0 ? list_of(y) : list_of(Guard<_>(x).owner); } return l; }
int main() { return 0; }
)",
               {{"nestedArms", rejected},
                {"throughCall", rejected},
                {"readsArms", accepted},
                {"inCondition", accepted},
                {"intoList", rejected},
                {"switchArms", rejected},
                {"inLoop", rejected}}) +
         check("guards", R"(import std.string;
import std.string_view;
import std.utility;
import std.vector;
class Guard<lifetime a> { public: mut int&<a> owner; Guard(mut int&<a> v) : owner(v) {} ~Guard() { this.owner = 0; } };
class Quiet<lifetime a> { public: mut int&<a> owner; Quiet(mut int&<a> v) : owner(v) {} };
class Empty<lifetime a> { public: mut int&<a> owner; Empty(mut int&<a> v) : owner(v) {} ~Empty() {} };
class Box<lifetime a> { public: mut Guard<a> g; Box(mut int&<a> v) : g(Guard<_>(v)) {} mut int&<a> take() mut { return this.g.owner; } };
class In<lifetime a> { public: mut Guard<a> g; In(mut int&<a> v) : g(Guard<_>(v)) {} };
class Out<lifetime a> { public: mut In<a> i; Out(mut int&<a> v) : i(In<_>(v)) {} };
class Hold2<lifetime a> { public: mut int&<a> first; mut int&<a> other; Hold2(mut int&<a> v, mut int&<a> w) : first(v), other(w) {} ~Hold2() { this.other = 0; } };
mut int&<a> quietFromGuard<lifetime a>(mut int&<a> s, mut int&<a> t) { mut Guard<_> v = Guard<_>(s); mut Quiet<_> q = Quiet<_>(v.owner); return q.owner; }
mut int&<a> loopReturn<lifetime a>(mut int&<a> s, mut int&<a> t) { while (t < 9) { mut Guard<_> v = Guard<_>(s); return v.owner; } return t; }
mut int&<a> memberOfClass<lifetime a>(mut int&<a> s, mut int&<a> t) { mut Box<_> b = Box<_>(s); return b.take(); }
mut int&<a> twoLevels<lifetime a>(mut int&<a> s, mut int&<a> t) { mut Out<_> v = Out<_>(s); return v.i.g.owner; }
mut int&<a> movedGuard<lifetime a>(mut int&<a> s, mut int&<a> t) { mut Guard<_> v = Guard<_>(s); mut Guard<_> w = std::move(v); return w.owner; }
mut int&<a> ownDestructor<lifetime a>(mut int&<a> s, mut int&<a> t) { mut Hold2<_> v = Hold2<_>(s, t); return v.other; }
mut int&<a> quiet<lifetime a>(mut int&<a> s, mut int&<a> t) { mut Quiet<_> v = Quiet<_>(s); return v.owner; }
int main() { return 0; }
)",
               {{"quietFromGuard", rejected},
                {"loopReturn", rejected},
                {"Box::take", rejected},
                {"twoLevels", rejected},
                {"movedGuard", rejected},
                {"ownDestructor", rejected},
                {"quiet", accepted}});
}

// The slots of a closure are those of its captures (LC-1). Its body is judged
// like a method of the closure, and a call of it like a call of that method.
GTI_UNIT_TEST(region_check_closures) {
  return check("closures", R"(
import std.string;
import std.string_view;
import std.vector;
class Meter {
  mut int32_t n;
public:
  Meter(int32_t n) : n(n) {}
  int32_t read() { return this.n; }
  void set(int32_t to) mut { this.n = to; }
  int32_t twice() {
    auto f = [&this]() -> int32_t { return this.n + this.read(); };
    return f();
  }
  void both() mut {
    mut auto f = [mut &this]() -> void { this.n += 1; };
    this.n = 4;
    f();
  }
};
int32_t captures() {
  mut int32_t total = 0;
  Meter meter{1};
  int32_t k = 3;
  mut auto add = [mut &total](int32_t x) -> void { total += x; };
  add(4);
  auto get = [&meter, k, n = meter.read()]() -> int32_t {
    return meter.read() + k + n;
  };
  return get() + total;
}
int32_t writtenWhileCaptured() {
  mut int32_t n = 0;
  mut auto f = [mut &n]() -> void { n += 1; };
  n = 4;
  f();
  return n;
}
int32_t writtenWhileRead() {
  mut int32_t n = 0;
  auto f = [&n]() -> int32_t { return n; };
  n = 4;
  return f();
}
int32_t writtenAfterLastCall() {
  mut int32_t n = 0;
  auto f = [&n]() -> int32_t { return n; };
  int32_t first = f();
  n = 4;
  return first + n;
}
int32_t copiedView() {
  mut std::string text{"abc"};
  std::string_view view = text.view();
  auto f = [view]() -> std::string_view { return view; };
  text.clear();
  return int32_t(f().size());
}
int32_t returnedView() {
  mut std::string text{"abc"};
  std::string_view view = text.view();
  auto f = [view]() -> std::string_view { return view; };
  std::string_view got = f();
  text.clear();
  return int32_t(got.size());
}
int32_t stores() {
  std::string text{"abc"};
  mut std::vector<std::string_view> list{};
  mut auto push = [mut &list](std::string_view s) -> void { list.push_back(s); };
  push(text.view());
  return int32_t(list.size());
}
int32_t storesTooShort() {
  mut std::vector<std::string_view> list{};
  {
    std::string text{"abc"};
    mut auto push = [mut &list](std::string_view s) -> void { list.push_back(s); };
    push(text.view());
  }
  return int32_t(list.size());
}
int32_t swaps() {
  mut std::string_view kept = "";
  {
    std::string text{"abc"};
    auto swap = [](mut std::string_view& to, std::string_view from) -> void { to = from; };
    swap(kept, text.view());
  }
  return int32_t(kept.size());
}
int32_t unsafeBeside() {
  mut std::string_view kept = "";
  {
    std::string text{"abc"};
    unsafe { kept = ""; }
    auto swap = [](mut std::string_view& to, std::string_view from) -> void { to = from; };
    swap(kept, text.view());
  }
  return int32_t(kept.size());
}
int32_t inside() {
  auto f = []() -> int32_t {
    mut int32_t n = 1;
    int32_t& seen = n;
    n = 2;
    return seen;
  };
  return f();
}
// The result of `outer` borrows what `inner` captured, not `inner`.
int32_t chain() {
  std::string text{"abc"};
  mut std::string_view kept = "";
  {
    std::string_view view = text.view();
    auto inner = [view]() -> std::string_view { return view; };
    auto outer = [&inner]() -> std::string_view { return inner(); };
    kept = outer();
  }
  return int32_t(kept.size());
}
int32_t chainTooShort() {
  mut std::string_view kept = "";
  {
    std::string text{"abc"};
    std::string_view view = text.view();
    auto inner = [view]() -> std::string_view { return view; };
    auto outer = [&inner]() -> std::string_view { return inner(); };
    kept = outer();
  }
  return int32_t(kept.size());
}
mut std::string_view last = "";
void literal() {
  std::string_view name = "abc";
  auto keep = [name]() -> void { last = name; };
  keep();
}
void localText() {
  std::string text{"abc"};
  std::string_view name = text.view();
  auto keep = [name]() -> void { last = name; };
  keep();
}
int main() {
  literal();
  localText();
  mut Meter meter{1};
  meter.both();
  return captures() + writtenWhileCaptured() + writtenWhileRead() +
         writtenAfterLastCall() + copiedView() + returnedView() + stores() +
         storesTooShort() + swaps() + unsafeBeside() + inside() + meter.twice() +
         chain() + chainTooShort();
}
)",
               {{"Meter::twice", accepted},
                {"Meter::both", rejected, "conflicts with a borrow"},
                {"captures", accepted},
                {"writtenWhileCaptured", rejected, "an assignment"},
                {"writtenWhileRead", rejected, "an assignment"},
                {"writtenAfterLastCall", accepted},
                {"copiedView", rejected, "mutable borrow"},
                {"returnedView", rejected, "mutable borrow"},
                {"stores", accepted},
                {"storesTooShort", rejected, "the end of its value"},
                {"swaps", rejected, "the end of its value"},
                {"unsafeBeside", rejected, "the end of its value"},
                {"inside", accepted},
                {"chain", accepted},
                {"chainTooShort", rejected, "the end of its value"},
                {"literal", accepted},
                {"localText", rejected, "the end of its value"}});
}

// A closure's text is a part of the function around it. A lifetime written in
// either one leaves both unjudged.
GTI_UNIT_TEST(region_check_written_in_closures) {
  return check("lifetimes written in closures", R"(
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int take<T>(T x) { return 1; }
int around<lifetime b>(V<b> y) {
  auto f = [](V<_> x) -> int { return take<V<static>>(x); };
  return f(y);
}
// What is written about a capture binds the calls of the closure.
void made<lifetime b>(V<b> y) {
  auto g = [y]() -> void { [[discard]] take<V<static>>(y); };
}
void called<lifetime b>(V<b> y) {
  auto g = [y]() -> void { [[discard]] take<V<static>>(y); };
  g();
}
void run<F>(F f) { f(); }
void passed<lifetime b>(V<b> y) {
  auto g = [y]() -> void { [[discard]] take<V<static>>(y); };
  run(g);
}
// The same for the parameter of a constructor.
class K { public: int v; K(V<_> y) : v(take<V<static>>(y)) {} };
int constructed() { int k = 1; K z{V(k)}; return z.v; }
int main() { return 0; }
)",
               {{"around", rejected, "must outlive static"},
                {"closure 1", accepted},
                {"made", accepted},
                {"called", rejected, "must outlive static"},
                {"passed", rejected, "must outlive static"},
                {"K::constructor", accepted},
                {"constructed", rejected, "the end of its storage"}});
}

// What a closure's signature writes is in its scheme, so it binds its calls. A
// lifetime of the function or class around it says more than the scheme does:
// it is the same one in every call.
GTI_UNIT_TEST(region_check_written_closure_signatures) {
  return check("lifetimes in the signatures of closures", R"(
import std.string;
using Text = std::string_view<static>;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
class Keep<lifetime a> { mut std::string_view<a> v; public: Keep(std::string_view<a> v) : v(v) {} void put(std::string_view<a> n) mut { this.v = n; } std::string_view<a> get() { return this.v; } };
void run<F>(F f, mut std::string_view<static>& kept) { std::string s{"abc"}; kept = f(s.view()); }
int resultWrong() { std::string s{"abc"}; auto f = [](std::string_view v) -> std::string_view<static> { return v; }; std::string_view<static> w = f(s.view()); return int(w.size()); }
int resultRight() { std::string s{"abc"}; auto f = [](std::string_view v) -> std::string_view<static> { return "x"; }; std::string_view<static> w = f(s.view()); return int(w.size()); }
int aliasWrong() { std::string s{"abc"}; auto f = [](std::string_view v) -> Text { return v; }; Text w = f(s.view()); return int(w.size()); }
int parameterWrong() { int k = 1; auto f = [](V<static> v) -> int { return v.n; }; return f(V<_>(k)); }
int parameterRight() { auto f = [](std::string_view<static> v) -> int { return int(v.size()); }; return f("abc"); }
int genericWrong() { mut std::string_view<static> kept = "none"; run([](std::string_view v) -> std::string_view<static> { mut Keep<static> own{"none"}; own.put(v); return own.get(); }, kept); return int(kept.size()); }
int genericRight() { mut std::string_view<static> kept = "none"; run([](std::string_view v) -> std::string_view<static> { mut Keep<static> own{"none"}; return own.get(); }, kept); return int(kept.size()); }
int insideWrong() { int k = 1; auto f = [](V<_> v) -> int { auto g = [](V<static> w) -> int { return w.n; }; return g(v); }; return f(V<_>(k)); }
int named<lifetime a>(V<a> p) { int k = 1; auto f = [](V<a> v) -> int { return v.n; }; return f(p) + f(V<_>(k)); }
class Inside<lifetime a> {
public:
  int&<a> kept;
  Inside(int&<a> kept) : kept(kept) {}
  int asks() { int k = 1; auto f = [](V<a> v) -> int { return v.n; }; return f(V<_>(k)); }
};
std::string_view<a> namedResult<lifetime a>(std::string_view<a> p) { auto f = [](std::string_view<a> q) -> std::string_view<a> { return q; }; std::string_view<a> w = f(p); return w; }
int&<a> namedShort<lifetime a>(int&<a> p) { int k = 1; auto f = [](int&<a> q) -> int&<a> { return q; }; return f(k); }
int main() { return resultWrong() + resultRight() + aliasWrong() + parameterWrong() + parameterRight() + genericWrong() + genericRight() + insideWrong(); }
)",
               {{"resultWrong", rejected, "the end of its value"},
                {"resultRight", accepted},
                {"aliasWrong", rejected, "the end of its value"},
                {"parameterWrong", rejected, "the end of its storage"},
                {"parameterRight", accepted},
                {"genericWrong", accepted},
                {"genericRight", accepted},
                {"insideWrong", rejected, "the end of its storage"},
                // `a` stands for any lifetime in the closure, so its calls can
                // mean different ones. Rust would take the function's own.
                {"named", accepted},
                {"Inside::asks", accepted},
                {"namedResult", accepted},
                {"namedShort", rejected, "the end of its storage"}},
               {}, {}, true) != 0;
}

// A callee that takes a closure as `F` sees only its captures' slots. What the
// closure stores is a relation between the callee's argument and one of them,
// and each call inside is judged by itself.
GTI_UNIT_TEST(region_check_closure_argument) {
  constexpr std::string_view head = R"(
import std.string;
import std.string_view;
)";
  constexpr std::string_view keeps = R"(
int32_t user() {
  mut std::string_view last = "";
  std::string text{"abc"};
  int32_t done = run([mut &last](std::string_view s) -> void { last = s; },
                     text.view());
  return done + int32_t(last.size());
}
int main() { return user(); }
)";
  constexpr std::string_view reads = R"(
int32_t user() {
  mut int32_t n = 0;
  std::string text{"abc"};
  int32_t done = run([mut &n](std::string_view s) -> void { n += int32_t(s.size()); },
                     text.view());
  return done + n;
}
int main() { return user(); }
)";
  constexpr std::string_view one = R"(
int32_t run<F>(mut F f, std::string_view a) { f(a); f("static"); return 1; }
)";
  constexpr std::string_view two = R"(
int32_t run<F>(mut F f, std::string_view a) {
  f(a);
  {
    std::string own{"own"};
    f(own.view());
  }
  f("static");
  return 1;
}
)";
  constexpr std::string_view dies = R"(
int32_t user() {
  mut std::string_view last = "";
  {
    std::string text{"abc"};
    [[discard]] run([mut &last](std::string_view s) -> void { last = s; },
                    text.view());
  }
  return int32_t(last.size());
}
int main() { return user(); }
)";
  const auto program = [&](std::string_view run, std::string_view user) {
    return std::string(head) + std::string(run) + std::string(user);
  };
  return check("keeps one", program(one, keeps),
               {{"run", accepted}, {"user", accepted}}) +
         check("keeps two", program(two, keeps),
               {{"run", rejected, "the end of its value"}}) +
         check("reads two", program(two, reads),
               {{"run", accepted}, {"user", accepted}}) +
         check("keeps too short", program(one, dies),
               {{"run", accepted}, {"user", rejected, "the end of its value"}});
}

// The same where the lifetime reaches the signature through a type parameter,
// by each kind of place that can hold it.
GTI_UNIT_TEST(region_check_signature_type_parameters) {
  return check("signature type parameters", R"(
import std.functional;
import std.utility;
import std.vector;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
struct G<T> {
  std::function_ptr<T()> make;
  G(std::function_ptr<T()> make) : make(make) {}
};
struct P<T> {
  std::function_ptr<int(T)> take;
  P(std::function_ptr<int(T)> take) : take(take) {}
};
struct H<T> { G<T> g; int n = 0; H(G<T> g) : g(g) {} };
struct Both<T> {
  std::function_ptr<T()> make;
  T item;
  Both(std::function_ptr<T()> make, T item) : make(make), item(item) {}
};
struct Owns<T> {
  std::function<T()> make;
  Owns(std::function<T()> make) : make(std::move(make)) {}
};
class K<lifetime a> {
public:
  std::function_ptr<V<a>()> make;
  K(std::function_ptr<V<a>()> make) : make(make) {}
};
enum E<T> { none, some(std::function_ptr<T()> f) };
void result<lifetime a, lifetime b>(mut G<V<a>>& d, G<V<b>> s) {
  d = std::move(s);
}
void parameter<lifetime a, lifetime b>(mut P<V<a>>& d, P<V<b>> s) {
  d = std::move(s);
}
void parameterAllowed<lifetime a, lifetime b>(mut P<V<a>>& d, P<V<b>> s)
    requires outlives<a, b> { d = std::move(s); }
void resultAllowed<lifetime a, lifetime b>(mut G<V<a>>& d, G<V<b>> s)
    requires outlives<b, a> { d = std::move(s); }

void nested<lifetime a, lifetime b>(mut H<V<a>>& d, H<V<b>> s) {
  d = std::move(s);
}
void both<lifetime a, lifetime b>(mut Both<V<a>>& d, Both<V<b>> s) {
  d = std::move(s);
}
void owning<lifetime a, lifetime b>(mut Owns<V<a>>& d, Owns<V<b>> s) {
  d = std::move(s);
}
void written<lifetime a, lifetime b>(mut K<a>& d, K<b> s) {
  d = std::move(s);
}
void payload<lifetime a, lifetime b>(mut E<V<a>>& d, E<V<b>> s) {
  d = std::move(s);
}
void inVector<lifetime a, lifetime b>(mut std::vector<G<V<a>>>& d,
                                      std::vector<G<V<b>>> s) {
  d = std::move(s);
}
void takes<lifetime b>(G<V<b>> f, V<b> x) {}
void passes<lifetime a, lifetime b>(G<V<a>> f, V<b> x) {
  takes(std::move(f), x);
}
void plain<lifetime a>(mut V<a>& d, V<a> s) { d = std::move(s); }
int main() { return 0; }
)",
               {{"result", rejected, "'b' must outlive"},
                {"parameter", rejected, "'a' must outlive"},
                {"parameterAllowed", accepted},
                {"resultAllowed", accepted},
                {"nested", rejected, "'b' must outlive"},
                {"both", rejected, "'b' must outlive"},
                {"owning", rejected, "'b' must outlive"},
                {"written", rejected, "'b' must outlive"},
                {"payload", rejected, "'b' must outlive"},
                {"inVector", rejected, "'b' must outlive"},
                {"passes", accepted},
                {"plain", accepted}});
}

// LC-3: a lifetime written in a body is the lifetime of that name.
GTI_UNIT_TEST(region_check_written_lifetimes) {
  return check("written lifetimes", R"(
import std.functional;
import std.vector;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int count<T>(T& x) { return 1; }
int local<lifetime a>(V<a> x) { V<a> y = x; return y.n; }
int shorter<lifetime a, lifetime b>(V<a> x) requires outlives<a, b> {
  V<b> y = x;
  return y.n;
}
int reference<lifetime a>(int&<a> x) { int&<a> y = x; return y; }
int always(V<static> x) { V<static> y = x; return 1; }
int made<lifetime a>(int&<a> x) { return V<a>(x).n; }
int madeStatic(int&<static> x) { return V<static>(x).n; }
int madeFresh<lifetime a>(int&<a> x) { return V<_>(x).n; }
int typeArgument<lifetime a>(V<a> x) {
  mut std::vector<V<a>> list{};
  list.push_back(x);
  return 1;
}
int callArgument<lifetime a>(V<a> x) { return count<V<a>>(x); }
int inClosure<lifetime a>(V<a> x) {
  auto f = [](V<_> y) -> int { V<a> z = y; return 1; };
  return 1;
}
class Box<lifetime a> {
public:
  int&<a> n;
  Box(int&<a> n) : n(n) { V<a> x{n}; }
  int read(V<a> y) { V<a> x = y; return x.n; }
};
class Alias<lifetime a> {
  int&<a> k;
public:
  using Mine = V<a>;
  Alias(int&<a> k) : k(k) {}
  int called(int&<a> x) { return Mine(x).n; }
  int inside(int&<a> x) {
    auto f = [](int& y) -> int { return Mine(y).n; };
    return f(x);
  }
};
int unwritten<lifetime a>(V<a> x) {
  int a = 1;
  V<_> y = x;
  mut std::vector<V<_>> list{};
  list.push_back(y);
  auto z = x;
  return z.n + a;
}
int main() { return 0; }
)",
               {{"local", accepted},
                {"shorter", accepted},
                {"reference", accepted},
                {"always", accepted},
                {"typeArgument", accepted},
                {"callArgument", accepted},
                {"made", accepted},
                {"madeStatic", accepted},
                {"madeFresh", accepted},
                {"inClosure", accepted},
                {"Alias::called", accepted},
                {"Alias::inside", accepted},
                {"Box::constructor", accepted},
                {"Box::read", accepted},
                {"unwritten", accepted}}) +
         // The forms of a lifetime that is wrong for the value. A list whose
         // variable is `auto` can take a shorter element than its constructor
         // names, as in Rust.
         check("wrong written lifetimes", R"(
import std.vector;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
using Always = V<static>;
using Again = Always;
using Named<lifetime q> = V<q>;
class Defaulted<T = V<static>> { public: T v; Defaulted(T v) : v(v) {} };
int count<T>(T x) { return 1; }
int three = 3;
class Fields {
public:
  mut int k = count<V<static>>(V<_>(three));
  static int s = count<V<static>>(V<_>(three));
  Fields() {}
};
class Inside<lifetime a> {
public:
  using Mine = V<a>;
  int own(V<_> x) { Mine y = x; return 1; }
};
int argumentUnrelated<lifetime a, lifetime b>(V<a> x, V<b> z) {
  return count<V<b>>(x);
}
int argumentShort<lifetime a>(V<a> x) {
  int k = 1;
  return count<V<a>>(V<_>(k));
}
int argumentStatic<lifetime a>(V<a> x) { return count<V<static>>(x); }
int elementUnrelated<lifetime a, lifetime b>(V<a> x, V<b> z) {
  mut auto list = std::vector<V<b>>();
  list.push_back(x);
  return 1;
}
int elementShort<lifetime a>(V<a> x) {
  int k = 1;
  mut auto list = std::vector<V<a>>();
  list.push_back(V<_>(k));
  return 1;
}
int elementStatic<lifetime a>(V<a> x) {
  mut auto list = std::vector<V<static>>();
  list.push_back(x);
  return 1;
}
int containerReference<lifetime a, lifetime b>(mut std::vector<V<a>>& list)
    requires outlives<a, b> {
  mut std::vector<V<b>>& shorter = list;
  return 1;
}
int throughAlias<lifetime a>(V<a> x) { Always y = x; return 1; }
int throughAliases<lifetime a>(V<a> x) { Again y = x; return 1; }
int genericAlias<lifetime a, lifetime b>(V<a> x, V<b> z) {
  Named<b> y = x;
  return 1;
}
int throughDefault<lifetime a>(V<a> x) {
  Defaulted<> y = Defaulted<>(x);
  return 1;
}
int plainAlias<lifetime a>(V<a> x) { Named<_> y = x; return 1; }
int main() { return Fields().k; }
)",
               {{"argumentUnrelated", rejected, "'a' must outlive 'b'"},
                {"argumentShort", rejected, "the end of its storage"},
                {"argumentStatic", rejected, "must outlive static"},
                {"elementUnrelated", accepted},
                {"elementShort", accepted},
                {"elementStatic", accepted},
                {"containerReference", rejected, "'b' must outlive 'a'"},
                {"throughAlias", rejected, "must outlive static"},
                {"throughAliases", rejected, "must outlive static"},
                {"genericAlias", rejected, "'a' must outlive 'b'"},
                {"throughDefault", rejected, "must outlive static"},
                {"Inside::own", rejected, "must outlive 'a'"},
                {"Fields::fields", accepted},
                {"module", accepted},
                {"plainAlias", accepted}}) +
         // A name that goes through a class (gti#1475). `V<static>::read`
         // needs `static`; without a lifetime each call chooses its own.
         check(
             "members of classes with lifetimes", R"(class V<lifetime a> {
public:
  static constexpr int count = 1;
  int&<a> n;
  V(int&<a> n) : n(n) {}
  static int read(int&<a> x) { return x; }
  int through<lifetime b>(int&<b> x) { return read(x); }
  int own() { return this.n; }
};
class Outer {
public:
  class In<lifetime a> {
  public:
    int&<a> n;
    In(int&<a> n) : n(n) {}
    static int read(int&<a> x) { return x; }
  };
  Outer() {}
};
class Derived : public V<static> {
public:
  Derived(int&<static> n) : V(n) {}
};
class Plain {
public:
  static int twice(int x) { return x; }
  Plain() = default;
};
class Again : public Derived {
public:
  Again(int&<static> n) : Derived(n) {}
  int bare<lifetime b>(int&<b> y) { return read(y); }
  int base() { return this.own(); }
};
class Middle<lifetime m> : public V<m> {
public:
  Middle(int&<m> n) : V(n) {}
};
int again<lifetime b>(int&<b> y) { return Again::read(y); }
int derivedOk(int&<static> y) { return Again::read(y); }
int middle<lifetime b, lifetime c>(int&<b> y) { return Middle<c>::read(y); }
int middleOk<lifetime b>(int&<b> y) { return Middle<b>::read(y) + Middle<_>::read(y); }
int written<lifetime b>(int&<b> y) { return V<static>::read(y); }
int inferred<lifetime b>(int&<b> y) { return V<_>::read(y); }
int nested<lifetime b>(int&<b> y) { return Outer::In<static>::read(y); }
int derived<lifetime b>(int&<b> y) { return Derived::read(y); }
int field<lifetime b>(int&<b> y) { return V<static>::count; }
int plain(int x) { return Plain::twice(x); }
int main() { return plain(1); }
)",
             {{"written", rejected, "must outlive static"},
              {"inferred", accepted},
              {"nested", rejected, "must outlive static"},
              {"field", accepted},
              // A class sets its base's lifetimes for the members it inherits.
              {"derived", rejected, "must outlive static"},
              {"again", rejected, "must outlive static"},
              {"derivedOk", accepted},
              {"middle", rejected, "'b' must outlive 'c'"},
              {"middleOk", accepted},
              {"Again::bare", unsupported, "does not show its class"},
              {"Again::base", accepted},
              {"V::through", accepted},
              {"plain", accepted}}) +
         // An associated type, and what the program does not say by name.
         check("written lifetimes of other declarations", R"(
import std.meta;
import std.utility;
import std.vector;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
concept observed<T> { typename element; int id(T source); };
concept counted<T> { typename amount; int id(T source); };
class H { public: H() {} };
for concept observed<H> {
  using element = V<static>;
  int id(H source) { return 1; }
};
for concept counted<H> {
  using amount = int;
  int id(H source) { return 1; }
};
using Behind = observed<H>::element;
// Every class names its own iterator. One that writes a lifetime spoils only
// the name behind a class, and its own class.
class List<T> {
public:
  using iterator = T;
  List() = default;
  int own(T x) { iterator y = x; return 1; }
};
class Fixed {
public:
  using iterator = V<static>;
  Fixed() {}
  int own<lifetime b>(V<b> x) { iterator y = x; return 1; }
};
class Owner<lifetime a> {
public:
  using iterator = V<a>;
  int&<a> n;
  Owner(int&<a> n) : n(n) {}
  int own<lifetime b>(V<b> x) { iterator y = x; return 1; }
};
class Choice {
public:
#if target.os == "windows"
  using Chosen = V<static>;
#else
  using Chosen = V<static>;
#endif
  Choice() {}
};
class ChoiceOf<T> {
public:
#if target.os == "windows"
  using Picked = T;
#else
  using Picked = T;
#endif
  ChoiceOf() = default;
  int own(T x) { Picked y = x; return 1; }
};
class Own<lifetime a> {
public:
  using Same = V<a>;
  using Twice = Same;
  int&<a> n;
  Own(int&<a> n) : n(n) {}
  int filled<T, U = V<a>>(T x, U y) { return 1; }
  void called<lifetime b>(V<b> y) { int n = Same(y.n).n; }
  void calledTwice<lifetime b>(V<b> y) { int n = Twice(y.n).n; }
  void typed<lifetime b>(V<b> y) { Same z = y; }
  void asArgument<lifetime b>(V<b> y) { take<Same>(y); }
  int left<T, U = V<a>>(T x) { return 1; }
  void byOperand<lifetime b>(V<b> y) { int n = this.filled<int>(1, y); }
  void byDefault<lifetime b>(V<b> y) { int n = this.left<int>(1); }
  void throughClass<lifetime b>(V<b> y) { int n = Own::Same(y.n).n; }
  void plain<lifetime b>(V<b> y) { int n = V<_>(y.n).n; }
};
int placeholder() {
  mut int count = 0;
  constexpr for (auto field : std::meta::fields_of<H>()) { count += 1; }
  return count;
}
class Generic<T> {
public:
  using Held = V<static>;
  Generic() = default;
};
class Around {
public:
  class Within {
  public:
    using Deep = V<static>;
    Within() {}
  };
  Around() {}
};
void ofGeneric<lifetime b>(V<b> y) { Generic<int>::Held z = y; }
void ofNested<lifetime b>(V<b> y) { Around::Within::Deep z = y; }
void ofClass<lifetime b>(V<b> y) { Fixed::iterator z = y; }
void chosen<lifetime b>(V<b> y) { Choice::Chosen z = y; }
int elsewhere() {
#if target.os == "none"
  return count_nothing<V<static>>();
#else
  return 1;
#endif
}
int put<T, U = observed<H>::element>(T x, U y) { return 1; }
int defaulted<lifetime b>(V<b> y) { return put(1, y); }
void take<T>(T x) {}
#macro made(V<_> x) { take<V<static>>(x); }
void argument<lifetime b>(V<b> y) { take<observed<H>::element>(y); }
void local<lifetime b>(V<b> y) { observed<H>::element z = y; }
void element<lifetime b>(V<b> y) {
  mut auto list = std::vector<observed<H>::element>();
  list.push_back(y);
}
void behind<lifetime b>(V<b> y) { Behind z = y; }
void expanded<lifetime b>(V<b> y) { made!(y); }
int harmless<T>(T x) requires std::vector_element<T> {
  counted<H>::amount n = 1;
  std::pair<T, uint64_t> both{x, 1u64};
  mut auto other = std::vector<T>();
  other.push_back(x);
  return n;
}
int main() { mut List<int> l{}; mut ChoiceOf<int> c{};
  return harmless(1) + l.own(1) + c.own(1); }
)",
               {{"argument", rejected, "must outlive static"},
                {"local", rejected, "must outlive static"},
                {"element", accepted},
                {"behind", rejected, "must outlive static"},
                {"expanded", rejected, "must outlive static"},
                {"defaulted", accepted},
                {"ofClass", rejected, "must outlive static"},
                {"ofGeneric", rejected, "must outlive static"},
                {"ofNested", rejected, "must outlive static"},
                {"Fixed::own", rejected, "must outlive static"},
                {"Owner::own", rejected, "'b' must outlive 'a'"},
                {"chosen", rejected, "must outlive static"},
                {"List::own", accepted},
                {"ChoiceOf::own", accepted},
                {"Own::called", rejected, "'b' must outlive 'a'"},
                {"Own::calledTwice", rejected, "'b' must outlive 'a'"},
                {"Own::typed", rejected, "'b' must outlive 'a'"},
                {"Own::asArgument", rejected, "'b' must outlive 'a'"},
                // The operand decides it.
                {"Own::byOperand", accepted},
                {"Own::byDefault", unsupported, "can bring a lifetime: left"},
                {"Own::throughClass", accepted},
                {"Own::plain", accepted},
                {"placeholder", accepted},
                {"elsewhere", accepted},
                {"harmless", accepted}});
}

// A case of an enum with lifetimes needs only what its payload's type says. A
// lifetime written before the `::` is one like any other (LC-3, gti#1476).
// What a written lifetime reaches: the type of a variable for as long as it
// lives, every type argument, and the lifetimes of a class before a `::`.
GTI_UNIT_TEST(region_check_written_reach) {
  return check("reach of written lifetimes", R"(
import std.vector;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {}
  static void need(int&<a> kept) {}
  int me(int&<_> other) { V<this>::need(other); return 1; }
  int mine() { V<this>::need(this.n); return 1; }
  T same<T>(T x) { return x; }
};
class Home<T> { public: using iterator = T; Home() = default; };
class Both<lifetime a, lifetime b> {
public:
  int&<a> x;
  int&<b> y;
  Both(int&<a> x, int&<b> y) : x(x), y(y) {}
};
using Same<lifetime s> = Both<s, s>;
void need<lifetime b>(int&<b> k) { V<static>::need(k); }
void needCaller(int& k) { V<static>::need(k); }
void needDead() { int k = 1; needCaller(k); }
void needNamed<lifetime b, lifetime c>(int&<c> k) { V<b>::need(k); }
void needOk<lifetime b>(int&<b> k) { V<b>::need(k); V<_>::need(k); }
void later<lifetime b>(V<b> y) {
  mut std::vector<V<static>> list{};
  list.push_back(y);
}
void late<lifetime b>(V<static> x, V<b> y) { mut V<static> z = x; z = y; }
void alias<lifetime b>(V<b> y) { Home<V<static>>::iterator z = y; }
void aliasOk(V<static> y) { Home<V<static>>::iterator z = y; }
V<a> pass<T, lifetime a>(V<a> view) { return view; }
void lifetimeOk<lifetime b, lifetime c>(V<b> y, V<c> z) {
  [[discard]] pass<int, b>(y);
}
void method<lifetime b>(V<b> y) { [[discard]] y.same<V<static>>(y); }
void methodOk<lifetime b>(V<b> y) { [[discard]] y.same<V<b>>(y); }
void loop<lifetime b>(std::vector<V<b>>& y) {
  for (V<static>& z : y) { int n = z.n; }
}
void loopOk<lifetime b>(std::vector<V<b>>& y) { for (V<b>& z : y) { int n = z.n; } }
int linked(int& x, mut int& y) {
  Same<_> z = Same<_>(x, y); int& r = z.x; y = 2; return r;
}
int linkedValue(int& x, mut int& y) {
  auto z = Same<_>(x, y); int& r = z.x; y = 2; return r;
}
int linkedLocal(int& x, mut int& y) {
  Same<_> z = Both<_, _>(x, y); int& r = z.x; y = 2; return r;
}
int apart(int& x, mut int& y) {
  Both<_, _> z = Both<_, _>(x, y); int& r = z.x; y = 2; return r;
}
int main() { int k = 1; V v{k}; return v.me(k) + v.mine(); }
)",
               {{"need", rejected, "must outlive static"},
                {"needNamed", rejected, "'c' must outlive 'b'"},
                {"needOk", accepted},
                // An input that is not written makes the callers provide it.
                {"V::me", accepted},
                {"needCaller", accepted},
                {"needDead", rejected, "the end of its storage"},
                {"V::mine", accepted},
                {"later", rejected, "must outlive static"},
                {"late", rejected, "must outlive static"},
                {"alias", rejected, "must outlive static"},
                {"aliasOk", accepted},
                {"lifetimeOk", accepted},
                {"method", rejected, "must outlive static"},
                {"methodOk", accepted},
                {"loop", rejected, "must outlive static"},
                {"loopOk", accepted},
                {"linked", rejected, "conflicts"},
                {"linkedValue", rejected, "conflicts"},
                {"linkedLocal", rejected, "conflicts"},
                {"apart", accepted}}) +
         check("a written lifetime argument", R"(
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
V<a> pass<T, lifetime a>(V<a> view) { return view; }
void wrong<lifetime b, lifetime c>(V<b> y, V<c> z) { V<_> x = pass<int, c>(y); }
void fixed<lifetime b>(V<b> y) { V<_> x = pass<int, static>(y); }
int main() { return 0; }
)",
               {{"wrong", rejected, "'b' must outlive 'c'"},
                {"fixed", rejected, "must outlive static"}},
               {}, {}, true);
}

// What a field's initializer writes is not described, and neither is a lifetime
// of the function around a closure. These stay without a verdict, like what no
// operation of the MIR shows.
GTI_UNIT_TEST(region_check_written_beyond_reach) {
  return check("written lifetimes beyond reach", R"(
class V<lifetime a> {
public:
  int&<a> n;
  V(int&<a> n) : n(n) {}
  static int read(int&<a> x) { return x; }
};
int three = 3;
int none<T>() { return 1; }
int take<T>(T x) { return 1; }
class Own<lifetime a> {
public:
  using Same = V<a>;
  int&<a> n;
  mut int k = take<Same>(V<_>(three));
  Own(int&<a> n) : n(n) {}
};
class List<T> {
public:
  using iterator = T;
  mut int k = none<iterator>();
  List() {}
};
class Fixed { public: using iterator = V<static>; Fixed() {} };
class Choice<T> {
public:
#if target.os == "windows"
  using Picked = T;
#else
  using Picked = T;
#endif
  mut int k = none<Picked>();
  Choice() {}
};
class Through { public: mut int k = V<static>::read(three); Through() {} };
int inClosure<lifetime a>(V<a> x) {
  auto f = [](V<_> y) -> int { return take<V<a>>(y); };
  return 1;
}
int dead<lifetime b>(V<b> y) { return 1; [[discard]] take<V<static>>(y); }
int main() {
  Own<_> o{three}; List<int> l{}; Choice<int> c{}; Through t{}; Fixed f{};
  return o.k + l.k + c.k + t.k;
}
)",
               {{"Own::fields", accepted},
                {"List::fields", accepted},
                {"Choice::fields", accepted},
                {"Through::fields", accepted},
                {"inClosure", accepted},
                {"closure 1", rejected, "must outlive"},
                {"dead", unsupported, "no operation shows it"}});
}

// What an initializer gives to a field has to live as long as the class says.
// Every constructor runs it, so no caller could provide what it lacks.
GTI_UNIT_TEST(region_check_field_initializers) {
  return check("what the initializers of fields keep", R"(
import std.string;
import std.vector;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int fixed = 3;
mut int changing = 3;
thread_local mut int perThread = 3;
mut std::string name = std::string("name");
std::string constant = std::string("constant");
class Empty<lifetime a> { public: mut std::vector<V<a>> list = std::vector<V<a>>(); Empty() {} };
class Lasting<lifetime a> { public: V<a> v = V<a>(fixed); Lasting() {} };
class Changing<lifetime a> { public: V<a> v = V<_>(changing); Changing() {} };
class Threaded<lifetime a> { public: V<a> v = V<_>(perThread); Threaded() {} };
class Text { public: std::string_view s = constant.view(); Text() {} };
class ChangingText { public: std::string_view s = name.view(); ChangingText() {} };
class Ended { public: std::string_view s = std::string("ended").view(); Ended() {} };
class Read { public: int n = int(std::string("read").view().size()); Read() {} };
int main() { return 0; }
)",
               {{"Empty::fields", accepted},
                {"Lasting::fields", accepted},
                {"Changing::fields", rejected, "a mutable global can lend"},
                {"Threaded::fields", rejected},
                {"Text::fields", accepted},
                {"ChangingText::fields", rejected, "a mutable global can lend"},
                {"Ended::fields", rejected, "the end of its"},
                {"Read::fields", accepted}},
               {}, {}, true) != 0;
}

// A field can hold what each call of a callable gives another lifetime. Its
// first value then has to serve any lifetime, too.
GTI_UNIT_TEST(region_check_field_initializer_for_any_lifetime) {
  const std::string source = R"(
import std.functional;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int fixed(V<static> v) { return v.n; }
int any(V<_> v) { return v.n; }
class Model<R, T> { public: std::function_ptr<R(T)> use; Model(std::function_ptr<R(T)> use) : use(use) {} R call(T value) { return this.use(value); } };
class Held<R(T)> { public: mut Model<R, T> model = Model<R, T>(std::function_ptr<R(T)>(any)); Held() {} };
int main() { Held<int(V<_>)> h{}; int k = 1; return h.model.call(V<_>(k)) - 1; }
)";
  std::string wrong = source;
  wrong.replace(wrong.find("(any)"), 5, "(fixed)");
  return check("a first value for any lifetime", source,
               {{"Held::fields", accepted}, {"main", accepted}}) +
         check("a first value for one lifetime", wrong,
               {{"Held::fields", rejected,
                 "a callable for one lifetime where each call chooses"}});
}

// Each captured variable is a part of the closure with its own lifetimes.
GTI_UNIT_TEST(region_check_second_capture) {
  return check("the second capture", R"(
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int first(mut int& a, int& b) {
  V<_> x{a}; V<_> y{b}; mut V<_> z{b};
  mut auto f = [x, y, mut &z]() -> void { z = y; };
  f(); a = 5; return z.n;
}
int second(int& a, mut int& b) {
  V<_> x{a}; V<_> y{b}; mut V<_> z{a};
  mut auto f = [x, y, mut &z]() -> void { z = y; };
  f(); b = 5; return z.n;
}
int main() { return 0; }
)",
               {{"first", accepted}, {"second", rejected, "an assignment"}});
}

// The analysis for the check evaluates constants as the ordinary one does. One
// that it refused would leave the whole program without a verdict.
GTI_UNIT_TEST(region_check_constant_address) {
  return check("a constant that holds an address", R"(
constexpr int one = 3;
constexpr const int* where = &one;
consteval int now() { unsafe { return *where; } }
int main() { return now() - 3; }
)",
               {{"main", accepted}});
}

// Each constant below stays within the limit for generic instances, and the
// program has none. The check needs what all of them ran, which is more.
GTI_UNIT_TEST(region_check_many_constant_instances) {
  FrontendOptions options;
  options.limits.genericInstances = 50;
  RegionCheckReport report;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    report = checkRegions(hir, mir, schemes);
  };
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "regions.gti", R"(
constexpr uint64_t one<uint64_t N>() {
  if constexpr (N == 0) { return 0; } else { return 1 + one<N - 1>(); }
}
constexpr uint64_t two<uint64_t N>() {
  if constexpr (N == 0) { return 0; } else { return 2 + two<N - 1>(); }
}
int main() {
  static_assert(one<35>() == 35);
  static_assert(two<35>() == 70);
  return 0;
}
)");
  int failures = !result.inspectionGap.empty() + !result.diagnostics.empty();
  std::size_t constants = 0;
  for (const auto &body : report.bodies) {
    failures += body.verdict != RegionVerdict::Accepted;
    constants += body.name == "one" || body.name == "two";
  }
  if (failures != 0 || constants != 72)
    std::cerr << "constant instances: " << failures << " failures, "
              << constants << " bodies " << result.inspectionGap << '\n';
  return failures + (constants != 72);
}

// A default type argument of a function can write a lifetime that the call does
// not show. The check judges the call as if it wrote the default, unless the
// default names a type parameter.
GTI_UNIT_TEST(region_check_default_type_arguments) {
  constexpr std::string_view reason = "can bring a lifetime";
  return check("default type arguments", R"(
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
void filled<T, U = V<static>>(T x, U y) {}
int only<T, U = V<static>>(T x) { return 1; }
int zero<U = V<static>>() { return 1; }
class P<T, lifetime a> { public: T t; int&<a> n; P(T t, int&<a> n) : t(t), n(n) {} };
int beside<T, U = P<T, static>>(T x) { return 1; }
void given<lifetime b>(V<b> y) { filled(1, y); }
void wrong<lifetime b>(V<b> y) { filled<int, V<static>>(1, y); }
int relies<lifetime b>(V<b> y) { return only(1); }
int inClosure(int x) {
  auto f = [](int y) -> int { return only(y); };
  return f(x);
}
int reliesAll<lifetime b>(V<b> y) { return zero(); }
int allWritten<lifetime b>(V<b> y) { return only<int, V<b>>(1); }
int reliesBeside(int x) { return beside(x); }
int main() { return 0; }
)",
               {{"given", accepted},
                {"wrong", rejected, "must outlive static"},
                {"inClosure", accepted},
                {"relies", accepted},
                {"reliesAll", accepted},
                {"allWritten", accepted},
                {"reliesBeside", unsupported, reason}});
}

// Two names that the compiler gives a meaning bring no lifetime into a body:
// what a `constexpr for` makes for each element, and the bytes of a file. An
// element is a new value of its type, so it borrows nothing from the sequence.
GTI_UNIT_TEST(region_check_built_in_names) {
  const int elements =
      check("elements of a sequence of types", R"(
import std.string;
class Pack<Ts...> { public: mut std::string own{}; Pack() {} };
class Held { public: mut std::string_view text = ""; Held() {} };
class Fixed { public: std::string_view text; Fixed() : text("fixed") {} };
std::string whole = "a text in the program's own storage";
class Global { public: std::string_view text; Global() : text(whole.view()) {} };
mut int count = 1;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
class Counts { public: V<static> seen; Counts() : seen(V<static>(count)) {} };
std::string_view kept() {
  mut std::string_view last = "";
  constexpr for (mut auto one : Pack<Held, Held>()) {
    std::string owner = "a local text";
    one.text = owner.view(); last = one.text;
  }
  return last;
}
std::string_view replaced() {
  mut std::string_view last = "";
  constexpr for (mut auto one : Pack<Held, Held>()) {
    std::string owner = "a local text";
    one.text = owner.view(); last = one.text; last = "";
  }
  return last;
}
std::string_view afterSequence() {
  mut std::string_view last = "";
  { Pack<Fixed> pack{}; constexpr for (auto one : pack) { last = one.text; } }
  return last;
}
int sequenceChanged(mut Pack<Fixed>& pack) {
  mut std::string_view last = "";
  constexpr for (auto one : pack) { last = one.text; }
  pack.own = std::string("other");
  return int(last.size());
}
std::string_view<static> fixed() {
  mut std::string_view<static> last = "";
  constexpr for (auto one : Pack<Fixed, Global>()) { last = one.text; }
  return last;
}
int main() { return 0; }
)",
            {{"kept", rejected, "the end of its value"},
             {"replaced", accepted},
             {"afterSequence", accepted},
             {"sequenceChanged", accepted},
             {"fixed", accepted},
             {"Global::constructor", accepted},
             {"Counts::constructor", rejected, "a mutable global"}},
            {}, {}, true);
  const int bytes = check("the bytes of a file", R"(
import std.chrono;
int main() { auto zones = std::chrono::tzdb::try_load_default(); return 0; }
)",
                          {{"try_default_tzdb_bytes", accepted}});
  return elements + bytes;
}

// Reflection can name a method's type parameter without constructing it.
// Material occurrences and unknown identities still need a concrete type.
GTI_UNIT_TEST(region_check_reflected_method_identity) {
  const std::string source = R"(
import std.meta;
class Queries {
public:
  T echo<T>(T value) { return value; }
};
int material<T>(T value) { return 1; }
int main() {
  static_assert(std::meta::is_same<std::meta::return_type<Queries, 0>,
                                    std::meta::parameter_type<Queries, 0, 0>>());
  return material<int>(0);
}
)";
  int failures = check(
      "reflected method identity", source,
      {{"is_same", accepted}, {"material", accepted}, {"main", accepted}});
  const auto substitute = [](std::string_view name, SemanticType type,
                             bool material) -> Edit {
    return [=](const HirProgram &hir, MirProgram &mir) {
      for (const auto &fn : hir.functionInstances())
        if (fn.source && fn.source->name().lexeme == name) {
          auto *instance = const_cast<MirFunctionInstance *>(
              mir.findFunctionInstance(fn.id));
          instance->typeArguments.at(0) = type;
          if (material)
            instance->parameterTypes.at(0) = type;
          return;
        }
      throw std::runtime_error("missing reflected identity control");
    };
  };
  auto projection = SemanticType::typeParameter(1);
  projection.projectionConcept = 1;
  for (const auto &type : {SemanticType::typeParameter(0), projection,
                           SemanticType(SemanticType::Unknown)})
    failures += check("missing identity", source, {{"is_same", unsupported}},
                      substitute("is_same", type, false));
  failures +=
      check("material parameter", source, {{"material", unsupported}},
            substitute("material", SemanticType::typeParameter(1), true));
  return failures;
}

// `field.get(object)` is the field itself, also in a `constexpr for`.
GTI_UNIT_TEST(region_check_reflected_fields) {
  return check("reflected fields", R"(
import std.meta;
import std.string;
class One { public: mut std::string text{}; One() {} };
class Child : public One { public: mut int extra = 0; Child() {} };
class Duo { public: mut int first = 0; mut int second = 0; Duo() {} };
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
class Both<lifetime a, lifetime b> {
public:
  V<a> x; V<b> y;
  Both(V<a> x, V<b> y) : x(x), y(y) {}
};
void swap(mut int& a, mut int& b) { int old = a; a = b; b = old; }
int objectGone() {
  mut std::string_view last = "";
  { One one{};
    constexpr for (auto field : std::meta::fields_of<One>()) {
      last = field.get(one).view();
    } }
  return int(last.size());
}
int objectStays() {
  mut std::string_view last = ""; One one{};
  { constexpr for (auto field : std::meta::fields_of<One>()) {
      last = field.get(one).view();
    } }
  return int(last.size());
}
int objectChanged() {
  mut std::string_view last = ""; mut One one{};
  constexpr for (auto field : std::meta::fields_of<One>()) {
    last = field.get(one).view();
  }
  one.text = std::string("other");
  return int(last.size());
}
int changedAfterwards() {
  mut std::string_view last = ""; mut One one{};
  constexpr for (auto field : std::meta::fields_of<One>()) {
    last = field.get(one).view();
  }
  int size = int(last.size());
  one.text = std::string("other");
  return size;
}
int changedThrough() {
  mut One one{}; std::string_view last = one.text.view();
  constexpr for (auto field : std::meta::fields_of<One>()) {
    field.get_mut(one) = std::string("other");
  }
  return int(last.size());
}
int changedThroughAfterwards() {
  mut One one{}; int size = int(one.text.size());
  constexpr for (auto field : std::meta::fields_of<One>()) {
    field.get_mut(one) = std::string("other");
  }
  return size;
}
void sameTwice(mut Duo& duo) {
  constexpr for (auto field : std::meta::fields_of<Duo>()) {
    mut int& a = field.get_mut(duo); mut int& b = field.get_mut(duo);
    swap(a, b);
  }
}
void twoFields(mut Duo& duo) {
  swap(std::meta::field<Duo, 0>().get_mut(duo),
       std::meta::field<Duo, 1>().get_mut(duo));
}
int baseChanged() {
  mut Child child{};
  std::string_view last = std::meta::field<One, 0>().get(child).view();
  child.text = std::string("other");
  return int(last.size());
}
int childChanged() {
  mut Child child{};
  std::string_view last = std::meta::field<One, 0>().get(child).view();
  child.extra = 4;
  return int(last.size());
}
V<a> mixes<lifetime a, lifetime b>(Both<a, b>& both) {
  mut V<a> last = both.x;
  constexpr for (auto field : std::meta::fields_of<Both<_, _>>()) {
    last = field.get(both);
  }
  return last;
}
V<a> same<lifetime a>(Both<a, a>& both) {
  mut V<a> last = both.x;
  constexpr for (auto field : std::meta::fields_of<Both<_, _>>()) {
    last = field.get(both);
  }
  return last;
}
int main() { return 0; }
)",
               {{"objectGone", rejected, "the end of its value"},
                {"objectStays", accepted},
                {"objectChanged", rejected, "conflicts with a borrow"},
                {"changedAfterwards", accepted},
                {"changedThrough", rejected, "conflicts with a borrow"},
                {"changedThroughAfterwards", accepted},
                {"sameTwice", rejected, "a mutable borrow"},
                {"twoFields", accepted},
                {"baseChanged", rejected, "conflicts with a borrow"},
                {"childChanged", accepted},
                {"mixes", rejected, "'b' must outlive 'a'"},
                {"same", accepted}},
               {}, {}, true);
}

GTI_UNIT_TEST(region_check_enum_cases) {
  return check("enum cases", R"(
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
enum class Slot<lifetime a> { none, some(V<a> value) };
enum class Of<T> { none, some(T value) };
using Always = Slot<static>;
class Own<lifetime a> {
public:
  using Same = Slot<a>;
  int&<a> n;
  Own(int&<a> n) : n(n) {}
  void aliased<lifetime b>(V<b> y) { auto z = Same::some(y); }
  void written<lifetime b>(V<b> y) { auto z = Slot<a>::some(y); }
  Slot<a> plain() { return Slot<_>::some(V(this.n)); }
  int empty() { auto z = Slot<_>::none; return 1; }
};
Slot<b> passes<lifetime b>(V<b> y) { return Slot<_>::some(y); }
int reads<lifetime b>(Slot<b>& slot) {
  switch (slot) { case Slot::none: return 0; case Slot::some(auto& v): return v.n; }
}
void always<lifetime b>(V<b> y) { auto z = Slot<static>::some(y); }
void named<lifetime b, lifetime c>(V<b> y, V<c> x) { auto z = Slot<c>::some(y); }
void aliased<lifetime b>(V<b> y) { auto z = Always::some(y); }
void argument<lifetime b>(V<b> y) { auto z = Of<V<static>>::some(y); }
Of<V<b>> generic<lifetime b>(V<b> y) { return Of<V<_>>::some(y); }
int good() { int k = 1; auto held = Slot<_>::some(V(k)); return reads(held); }
int bad() {
  mut auto held = Slot<_>::none;
  { int k = 1; held = Slot<_>::some(V(k)); }
  return reads(held);
}
int main() { return good(); }
)",
               {{"passes", accepted},
                {"reads", accepted},
                {"generic", accepted},
                {"good", accepted},
                {"Own::plain", accepted},
                {"Own::empty", accepted},
                {"bad", rejected, "the end of its storage"},
                {"Own::written", rejected, "'b' must outlive 'a'"},
                {"Own::aliased", rejected, "'b' must outlive 'a'"},
                {"always", rejected, "must outlive static"},
                {"named", rejected, "'b' must outlive 'c'"},
                {"argument", rejected, "must outlive static"},
                {"aliased", rejected, "must outlive static"}});
}

// A callable's slots leave out what its signature names. That is right for a
// lifetime that the signature binds, and would lose any other one (LC-10).
GTI_UNIT_TEST(region_check_signature_lifetimes) {
  constexpr std::string_view outside = "names a lifetime from outside";
  return check("signature lifetimes", R"(
import std.functional;
import std.meta;
import std.string_view;
import std.vector;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
std::function_ref<V<a>()>&<c> result<lifetime a, lifetime b, lifetime c>(
    std::function_ref<V<b>()>&<c> x) { return x; }
void takes<lifetime b>(std::function_ref<void(V<b>)> f, V<b> x) {
  int n = x.n;
}
void passes<lifetime a, lifetime b>(std::function_ref<void(V<a>)> f, V<b> x) {
  takes(f, x);
}
int owning<lifetime a>(std::function<void(V<a>)>& f) { return 1; }
int moveOnly<lifetime a>(std::move_only_function<V<a>()>& f) { return 1; }
int typeArgument<lifetime a>(std::vector<std::function<void(V<a>)>>& f) {
  return 1;
}
int nested<lifetime a>(std::function<void(std::function<void(V<a>)>&)>& f) {
  return 1;
}
using Alias<lifetime a> = std::function<void(V<a>)>;
int alias<lifetime a>(Alias<a>& f) { return 1; }
int always(std::function<void(V<static>)>& f) { return 1; }
int related(std::function<for<lifetime a> void(V<a>, V<a>)>& f) { return 1; }
int relatedStore(
    std::function<for<lifetime a> void(mut std::vector<V<a>>&, V<a>)>& f) {
  return 1;
}
int generic<T>(std::function<void(T)>& f, T x) { return 1; }
int usesGeneric<lifetime a>(std::function<void(V<_>)>& f, V<a> x) {
  return generic(f, x);
}
class Box<lifetime a> {
  std::function_ref<void(V<a>)> f;
public:
  int n = 1;
  Box(std::function_ref<void(V<a>)> f) : f(f) {}
  int count() { return this.n; }
};
enum class Choice<lifetime a> { call(std::function_ref<void(V<a>)> f), none };
int payload<lifetime a>(Choice<a>& choice) {
  switch (choice) {
  case Choice::call(auto& f): return 1;
  case Choice::none: return 0;
  }
}
int functionPointer<lifetime a>(std::function_ptr<V<a>()> f) { return 1; }
int pointerParameter<lifetime a>(std::function_ptr<void(V<a>)> f) { return 1; }
int functionResult<lifetime a>(std::function<V<a>()>& f) { return 1; }
int pointers<lifetime a>(std::vector<std::function_ptr<V<a>()>>& f) {
  return 1;
}
struct G<T> { T item; G(T item) : item(std::move(item)) {} };
int inGeneric<lifetime a>(G<std::function_ptr<V<a>()>>& f) { return 1; }
int pointerOfPointer<lifetime a>(
    std::function_ptr<std::function_ptr<V<a>()>()> f) { return 1; }
class Result<F> {
public:
  std::meta::callable_return_type<F> item;
  Result(std::meta::callable_return_type<F> item) : item(std::move(item)) {}
};
int computedMember<lifetime a>(Result<V<a>()>& r) { return r.item.n; }
int computed<lifetime a>(std::meta::callable_return_type<V<a>()> r) {
  return r.n;
}
int computedPlain(std::meta::callable_return_type<V<_>()> r) { return r.n; }
int plain(std::function<void(V<_>)>& f) { return 1; }
int quantified(std::function<for<lifetime a> void(V<a>)>& f) { return 1; }
int several(std::function<V<_>(V<_>, V<_>)>& f) { return 1; }
int text(std::function<std::string_view()>& f) { return 1; }
int scalars(std::function<int(int)>& f) { return 1; }
class Unnamed {
  std::function_ref<void(V<_>)> f;
public:
  int n = 1;
  Unnamed(std::function_ref<void(V<_>)> f) : f(f) {}
  int count() { return this.n; }
};
class Store<R(A)> {
public:
  mut A* kept = nullptr;
  int n = 0;
  Store() = default;
  int count() { return this.n; }
};
int stored(Store<void(V<_>)>& s) { return s.count(); }
int main() {
  return 0;
}
)",
               {{"result", rejected, "must outlive 'b'"},
                {"takes", accepted},
                {"passes", rejected, "'b' must outlive 'a'"},
                {"owning", accepted},
                {"moveOnly", accepted},
                {"typeArgument", accepted},
                {"nested", accepted},
                {"alias", accepted},
                {"always", accepted},
                {"related", accepted},
                {"relatedStore", unsupported, outside},
                {"generic", accepted},
                {"usesGeneric", accepted},
                {"Box::constructor", accepted},
                {"Box::count", accepted},
                {"payload", accepted},
                {"functionPointer", accepted},
                {"pointerParameter", accepted},
                {"functionResult", accepted},
                {"pointers", accepted},
                {"inGeneric", accepted},
                {"pointerOfPointer", accepted},
                {"computedMember", accepted},
                {"computed", unsupported, "input names a lifetime"},
                {"computedPlain", accepted},
                {"plain", accepted},
                {"quantified", accepted},
                {"several", accepted},
                {"text", accepted},
                {"scalars", accepted},
                // What the signature binds is new at each call.
                {"Unnamed::count", accepted},
                // The class holds what its pattern takes from a signature.
                {"Store::count", accepted},
                {"stored", accepted}});
}

// A field that keeps an unwritten lifetime takes what `add` gives it, so the
// caller has to keep that alive. Today's checker refuses `add` itself.
GTI_UNIT_TEST(region_check_stored_argument) {
  return check("stored argument", R"(
class Reading {
  int& value;
public:
  Reading(int& value) : value(value) {}
  int read() { return this.value; }
};
class Shelf {
  mut Reading item;
public:
  Shelf(int& first) : item(Reading(first)) {}
  void add(int& value) mut { this.item = Reading(value); }
  int first() { return this.item.read(); }
};
int good() {
  int one = 1;
  int local = 1;
  mut Shelf shelf{one};
  shelf.add(local);
  return shelf.first();
}
int bad() {
  int one = 1;
  mut Shelf shelf{one};
  {
    int local = 1;
    shelf.add(local);
  }
  return shelf.first();
}
class Keep<lifetime a> {
public:
  int&<a> kept;
  Keep(int&<a> first) : kept(first) {}
};
class Store<lifetime a> {
public:
  mut Keep<a> keep;
  Store(int&<a> first) : keep(Keep<a>(first)) {}
  void written(int& item) mut { this.keep = Keep<_>(item); }
  void given(int&<a> item) mut { this.keep = Keep<_>(item); }
};
int main() {
  int one = 1;
  mut Store<_> store{one};
  store.written(one);
  store.given(one);
  return good() + bad();
}
)",
               {{"Shelf::add", accepted},
                {"good", accepted},
                {"bad", rejected, "conflicts with a borrow"},
                {"Store::written", rejected},
                {"Store::given", accepted}});
}

// The library's views that change their elements: their parts and entries
// borrow the view, and today's rules for the callers stay.
GTI_UNIT_TEST(region_check_library_mutable_views) {
  return check(
      "mutable views", R"(
import std.map;
import std.span;
import std.unordered_map;
import std.utility;
import std.vector;
std::vector<int> three() {
  mut std::vector<int> values{};
  values.push_back(1);
  values.push_back(2);
  values.push_back(3);
  return std::move(values);
}

int twoChildren() {
  mut std::vector<int> values = three();
  mut std::mutable_span<int> all = values.as_mutable_span();
  mut auto left = all.first(2u64);
  mut auto right = all.last(2u64);
  left[1u64] = 5;
  return right[0u64];
}
int parentUsed() {
  mut std::vector<int> values = three();
  mut std::mutable_span<int> all = values.as_mutable_span();
  mut auto part = all.subspan(0u64, 2u64);
  all[0u64] = 7;
  part[0u64] = 5;
  return 0;
}
int elementKept() {
  mut std::vector<int> values = three();
  mut std::mutable_span<int> all = values.as_mutable_span();
  mut auto part = all.first(1u64);
  mut int& first = part[0u64];
  all[0u64] = 7;
  first = 5;
  return 0;
}
int ownerGrown() {
  mut std::vector<int> values = three();
  mut std::mutable_span<int> all = values.as_mutable_span();
  mut auto part = all.first(1u64);
  values.push_back(4);
  return part[0u64];
}
int parentMoved() {
  mut std::vector<int> values = three();
  mut std::mutable_span<int> all = values.as_mutable_span();
  mut auto part = all.first(1u64);
  mut auto other = std::move(all);
  other[0u64] = 3;
  return part[0u64];
}
int grandchild() {
  mut std::vector<int> values = three();
  mut std::mutable_span<int> all = values.as_mutable_span();
  mut auto part = all.first(2u64);
  mut auto deep = part.first(1u64);
  part[0u64] = 1;
  return deep[0u64];
}
int oneAfterTheOther() {
  mut std::vector<int> values = three();
  mut std::mutable_span<int> all = values.as_mutable_span();
  { mut auto left = all.first(2u64); left[1u64] = 5; }
  mut auto right = all.last(2u64);
  return right[0u64];
}
int parts() {
  mut std::vector<int> values = three();
  mut std::mutable_span<int> all = values.as_mutable_span();
  mut auto middle = all.subspan(1u64, 1u64);
  return middle[0u64];
}
int twoEntries() {
  mut std::map<int, int> values{};
  values.insert_or_assign(1, 10);
  mut auto at = values.begin_mut();
  mut auto& one = *at;
  mut auto& two = *at;
  two.second() = 2;
  one.second() = 1;
  return 0;
}
int entryPastStep() {
  mut std::map<int, int> values{};
  values.insert_or_assign(1, 10);
  values.insert_or_assign(2, 20);
  mut auto at = values.begin_mut();
  mut auto& one = *at;
  ++at;
  one.second() = 1;
  return 0;
}
int changedMap() {
  mut std::map<int, int> values{};
  values.insert_or_assign(1, 10);
  mut auto at = values.begin_mut();
  mut auto& one = *at;
  values.insert_or_assign(3, 30);
  one.second() = 1;
  return 0;
}
int unorderedTwo() {
  mut std::unordered_map<int, int> values{};
  values.insert_or_assign(1, 10);
  mut auto at = values.begin_mut();
  mut auto& one = *at;
  mut auto& two = *at;
  two.second() = 2;
  one.second() = 1;
  return 0;
}
int unorderedStep() {
  mut std::unordered_map<int, int> values{};
  values.insert_or_assign(1, 10);
  mut auto at = values.begin_mut();
  mut auto& one = *at;
  ++at;
  one.second() = 1;
  return 0;
}
int unorderedChanged() {
  mut std::unordered_map<int, int> values{};
  values.insert_or_assign(1, 10);
  mut auto at = values.begin_mut();
  mut auto& one = *at;
  values.insert_or_assign(3, 30);
  one.second() = 1;
  return 0;
}
int oneEntryAfterTheOther() {
  mut std::map<int, int> values{};
  values.insert_or_assign(1, 10);
  mut std::unordered_map<int, int> others{};
  others.insert_or_assign(1, 10);
  mut auto at = values.begin_mut();
  { mut auto& one = *at; one.second() = 1; }
  { mut auto& two = *at; two.second() = 2; }
  mut auto there = others.begin_mut();
  { mut auto& one = *there; one.second() = 1; }
  { mut auto& two = *there; two.second() = 2; }
  return 0;
}
int main() { return oneAfterTheOther() + parts() + oneEntryAfterTheOther(); }
)",
      {{"mutable_span::first", accepted},
       {"mutable_span::last", accepted},
       {"mutable_span::subspan", accepted},
       {"map_mut_iterator::__gti_operator_dereference", accepted},
       {"unordered_map_mut_iterator::__gti_operator_dereference", accepted},
       {"oneAfterTheOther", accepted},
       {"parts", accepted},
       {"oneEntryAfterTheOther", accepted},
       {"twoChildren", rejected},
       {"parentUsed", rejected},
       {"elementKept", rejected},
       {"ownerGrown", rejected},
       {"parentMoved", rejected},
       {"grandchild", rejected},
       {"twoEntries", rejected},
       {"entryPastStep", rejected},
       {"changedMap", rejected},
       {"unorderedTwo", rejected},
       {"unorderedStep", rejected},
       {"unorderedChanged", rejected}});
}

// An error that is overlooked fails no instance of a generic function, either.
GTI_UNIT_TEST(region_check_past_refusal_in_an_instance) {
  return check("a generic body that is refused today", R"(
T& local<T>(T value) { return value; }
int main() { return local<int>(2); }
)",
               {{"local", rejected, "conflicts"}}, {}, {}, true);
}

// A function of the library that returns a borrow of its own local. Only the
// library can use the operations below its owners, so each owner gets `peek`.
GTI_UNIT_TEST(region_check_library_returns_a_local) {
  struct Case {
    const char *name;
    const char *file;
    const char *line;
    std::string peek;
    std::string main;
  };
  const std::string copy = " peek(T extra) mut requires std::copyable<T> ";
  const std::vector<Case> cases{
      {"unique_ptr", "std/detail/memory_core.gti",
       "export class unique_ptr<T> {",
       "T&" + copy + "{ mut unique_ptr<T> own{}; return *own; }",
       "import std.memory;\nint main() { mut std::unique_ptr<int> o = "
       "std::make_unique<int>(1); [[discard]] o.peek(3); return 0; }"},
      {"shared_ptr", "std/memory.gti", "class shared_ptr<T> {",
       "T&" + copy + "{ mut shared_ptr<T> own{}; return *own; }",
       "import std.memory;\nint main() { mut std::shared_ptr<int> o = "
       "std::make_shared<int>(1); [[discard]] o.peek(3); return 0; }"},
      {"vector", "std/vector.gti",
       "export class vector<std::vector_element T> {",
       "T&" + copy + "{ mut vector<T> own{}; return own.front(); }",
       "import std.vector;\nint main() { mut std::vector<int> o{}; "
       "o.push_back(1); [[discard]] o.peek(3); return 0; }"},
      {"list", "std/list.gti", "export class list<T> {",
       "T&" + copy + "{ mut list<T> own{}; return own.front(); }",
       "import std.list;\nint main() { mut std::list<int> o{}; "
       "o.push_back(1); [[discard]] o.peek(3); return 0; }"},
      {"deque", "std/deque.gti", "export class deque<T> {",
       "T&" + copy + "{ mut deque<T> own{}; return own.front(); }",
       "import std.deque;\nint main() { mut std::deque<int> o{}; "
       "o.push_back(1); [[discard]] o.peek(3); return 0; }"},
      {"map", "std/map.gti", "export class map<K, V, Compare = std::less<K>> {",
       "V& peek(V extra) mut requires std::copyable<V> "
       "{ mut unique_ptr<V> own{}; return *own; }",
       "import std.map;\nint main() { mut std::map<int, int> o{}; o[1] = 1; "
       "[[discard]] o.peek(3); return 0; }"},
      {"optional", "std/optional.gti",
       "export class optional<std::move_constructible T> {",
       "T&" + copy + "{ mut optional<T> own{}; return own.value(); }",
       "import std.optional;\nint main() { mut std::optional<int> o = 1; "
       "[[discard]] o.peek(3); return 0; }"},
      {"string", "std/string.gti", "export class string {",
       "char& peek(char extra) mut { mut string own = \"cd\"; return "
       "own.at(0u64); }",
       "import std.string;\nint main() { mut std::string o = \"ab\"; "
       "[[discard]] o.peek('c'); return 0; }"},
      {"mutex", "std/mutex.gti", "class mutex<std::movable T> {",
       "T&" + copy + "{ mut auto guard = this.lock(); return guard.get(); }",
       "import std.mutex;\nint main() { mut std::mutex<int> o{1}; "
       "[[discard]] o.peek(3); return 0; }"},
  };
  int failures = 0;
  for (const Case &one : cases) {
    std::ifstream file(std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib" / one.file);
    std::string library((std::istreambuf_iterator<char>(file)), {});
    const std::string_view access = "public:\n";
    const std::size_t at =
        library.find(access, library.find(std::string(one.line) + "\n"));
    if (at == std::string::npos) {
      std::cerr << one.name << ": the library has no such class\n";
      ++failures;
      continue;
    }
    library.insert(at + access.size(), one.peek + "\n");
    failures += check(one.name, one.main,
                      {{std::string(one.name) + "::peek", rejected,
                        "conflicts with a borrow"}},
                      {}, library, true, one.file);
  }
  return failures;
}

// Programs that are accepted although a model of the rules rejected them. Each
// was translated to Rust, for rustc 1.99.
GTI_UNIT_TEST(region_check_accepted_beside_the_model) {
  const std::string view = R"(
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
)";
  // rustc accepts these. The operand decides `U`, so the default type argument
  // that writes `static` is never used:
  //   fn put<T, U>(x: T, y: U) {}
  //   fn inferred<'b>(y: V<'b>) { put(1, y); put::<i32, _>(1, y); }
  // It rejects `put::<i32, V<'static>>(1, y)`, and so does this check.
  const std::string associated = R"(
concept observed<T> { typename element; int id(T source); };
class H { public: H() {} };
for concept observed<H> { using element = V<static>; int id(H source) { return 1; } };
)";
  const std::string defaults = R"(
void put<T, U = V<static>>(T x, U y) {}
void putAssociated<T, U = observed<H>::element>(T x, U y) {}
)";
  const std::string calls = R"(
void inferred<lifetime b>(V<b> y) { put(1, y); }
void partly<lifetime b>(V<b> y) { put<int>(1, y); }
void byAssociated<lifetime b>(V<b> y) { putAssociated(1, y); }
void written<lifetime b>(V<b> y) { put<int, V<static>>(1, y); }
int main() { return 0; }
)";
  const std::vector<Expected> verdicts{
      {"inferred", accepted},
      {"partly", accepted},
      {"byAssociated", accepted},
      {"written", rejected, "must outlive static"}};
  // The same with the declarations in another module.
  const std::string module = std::regex_replace(
      view + associated + defaults, std::regex("(^|\n)(class|concept|void)"),
      "$1export $2");
  return check("a default type argument that is not used",
               view + associated + defaults + calls, verdicts) +
         check("a default type argument of another module",
               "import std.array;" + calls, verdicts, {},
               "export module array;" + module) +
         // rustc accepts `let q: E<V<'static>> = E::<V<'static>>::None;` with
         // a `y: V<'b>` in scope. Nothing of `y` goes into the value.
         check(
             "a payload type without a value", view + R"(
enum class E<T> { none, some(T x) };
void none<lifetime b>(V<b> y) { E<V<static>> q = E<V<static>>::none; }
void some<lifetime b>(V<b> y) { E<V<static>> q = E<V<static>>::some(y); }
int main() { return 0; }
)",
             {{"none", accepted}, {"some", rejected, "must outlive static"}}) +
         // rustc rejects this constructor, `is::<V<'static>>(y)` for a
         // `y: V<'_>`. GTI infers that an unwritten input has to be `static`
         // and requires it from every caller, so no short value gets in.
         check("a field initializer that needs `static`", view + R"(
int is<T>(T x) { return 0; }
class K { public: int v; K(V<_> y) : v(is<V<static>>(y)) {} };
int always(V<static> y) { return K(y).v; }
int dead() { int k = 1; V v{k}; return K(v).v; }
int passes<lifetime b>(V<b> y) { return K(y).v; }
int main() { return dead(); }
)",
               {{"K::constructor", accepted},
                {"always", accepted},
                {"dead", rejected, "the end of its storage"},
                {"passes", rejected, "must outlive static"}}) +
         // rustc rejects a closure `|| take::<V<'static>>(y)` even when nothing
         // calls it. Here the relation belongs to running the body, so a call
         // is rejected, and so is giving the closure to a function that could
         // call it. A closure that never runs reads nothing.
         check("a closure that needs `static`", view + R"(
void take<T>(T x) {}
void run<F>(F f) { f(); }
void never<lifetime b>(V<b> y) { auto g = [y]() { take<V<static>>(y); }; }
void calls<lifetime b>(V<b> y) { auto g = [y]() { take<V<static>>(y); }; g(); }
void copied<lifetime b>(V<b> y) { auto g = [y]() { take<V<static>>(y); }; auto h = g; h(); }
void given<lifetime b>(V<b> y) { auto g = [y]() { take<V<static>>(y); }; run(g); }
void moved<lifetime b>(V<b> y) { auto g = [y]() { take<V<static>>(y); }; run(std::move(g)); }
int main() { return 0; }
)",
               {{"never", accepted},
                {"calls", rejected, "must outlive static"},
                {"copied", rejected, "must outlive static"},
                {"given", rejected, "must outlive static"},
                {"moved", rejected, "must outlive static"}});
}

// A step of a loop makes its variables anew, and the same place is another
// object then: a borrow made through the old reference is not one of what the
// new reference names (gti#1337). GTI cannot assign an object that keeps a
// `mut` reference, so only a loop overwrites one. The comments give rustc
// 1.99's verdict on a translation.
GTI_UNIT_TEST(region_check_overwritten_reference) {
  return check("borrows through a reference that is overwritten", R"(
import std.memory;
class Box {
public:
  mut int number = 0;
  Box() = default;
  void add() mut { this.number += 1; }
};
class Kept<lifetime o> { public: int&<o> number; Kept(int&<o> number) : number(number) {} };
void keep<lifetime o>(mut Kept<o>& kept, int&<o> number) { kept = Kept<o>(number); }
struct Pool<lifetime o> {
  mut Box* boxes = nullptr;
  mut Box&<o> owner;
  Pool(mut Box&<o> owner) : owner(owner) { this.boxes = &this.owner; }
};
struct Found<lifetime o> {
  mut Box&<o> box;
  mut int tag = 0;
  Found(mut Box&<o> box) : box(box) {}
};
Found<o> found<lifetime o>(Pool<o>& pool) { unsafe { return Found<o>(*pool.boxes); } }
int loop() {
  mut Box a{}; int zero = 0; mut Kept kept{zero}; mut Pool pool{a};
  for (mut int i = 0; i < 2; i++) {
    mut Found one = found(pool);
    one.box.add(); keep(kept, one.box.number);
  }
  return kept.number;
}
int sameStep() {
  mut Box a{}; int zero = 0; mut Kept kept{zero}; mut Pool pool{a};
  for (mut int i = 0; i < 2; i++) {
    mut Found one = found(pool);
    keep(kept, one.box.number); one.box.add();
  }
  return kept.number;
}
int oldOwner() {
  mut Box a{}; int zero = 0; mut Kept kept{zero}; mut Pool pool{a};
  for (mut int i = 0; i < 2; i++) {
    mut Found one = found(pool);
    keep(kept, one.box.number);
  }
  a.add();
  return kept.number;
}
int another() {
  mut Box a{}; int zero = 0; mut Kept kept{zero}; mut Pool pool{a};
  mut Found stays = found(pool);
  for (mut int i = 0; i < 2; i++) {
    mut Found one = found(pool);
    one.box.add(); keep(kept, stays.box.number); stays.box.add();
  }
  return kept.number;
}
int copied() {
  mut Box a{}; int zero = 0; mut Kept kept{zero}; mut Pool pool{a};
  for (mut int i = 0; i < 2; i++) {
    mut Found one = found(pool);
    mut Box& copy = one.box;
    keep(kept, copy.number); one.box.add();
  }
  return kept.number;
}
int variable() {
  mut Box a{}; int zero = 0; mut Kept kept{zero}; mut Pool pool{a};
  for (mut int i = 0; i < 2; i++) {
    mut Found one = found(pool);
    keep(kept, one.tag);
  }
  return kept.number;
}
int pointer() {
  mut Box a{}; mut Box b{}; mut Box* p = &a;
  unsafe { int& k = p->number; p = &b; p->add(); return k; }
}
int owner() {
  mut std::unique_ptr<Box> p = std::make_unique<Box>();
  int& k = p->number;
  p = std::make_unique<Box>();
  return k;
}
int main() { return 0; }
)",
               {{"loop", accepted},                       // accepts
                {"sameStep", rejected, "conflicts"},      // rejects
                {"oldOwner", rejected, "conflicts"},      // rejects
                {"another", rejected, "conflicts"},       // rejects
                {"copied", rejected, "conflicts"},        // rejects
                {"variable", rejected, "the end of its"}, // rejects
                {"pointer", accepted},                    // accepts
                {"owner", rejected, "the end of its value"}},
               {}, {}, true); // rejects
}

// LC-5: an element of a mutable `for` loop borrows what an
// `[[unsafe_disjoint]]` cursor holds, unless the cursor lends a part of itself.
// tests/unit/region_loop_elements.cpp has the plain cases.
GTI_UNIT_TEST(region_check_loop_element_sources) {
  return check("what an element of a range loop borrows", R"(
class Box {
public:
  mut int number = 0;
  Box() = default;
  void add() mut { this.number += 1; }
};
class End { public: End() {} };
class Pair {
public:
  mut Box first; mut Box second;
  Pair() : first(Box()), second(Box()) {}
  // Lends its own part and what it refers to, on two paths.
  Mixed<_> mixed() mut { return Mixed<_>(this); }
};
[[unsafe_disjoint]] class Mixed<lifetime a> {
  mut Pair&<a> pair; mut Box own; mut int position = 0;
public:
  Mixed(mut Pair&<a> pair) : pair(pair), own(Box()) {}
  mut Box& operator*() mut {
    if (this.position == 0) { return this.pair.first; }
    return this.own;
  }
  void operator++() mut { this.position += 1; }
  bool operator!=(End end) { return this.position != 2; }
};
class MixedRange<lifetime a> {
  mut Pair&<a> pair;
public:
  MixedRange(mut Pair&<a> pair) : pair(pair) {}
  Mixed<_> begin_mut() mut { return Mixed<_>(this.pair); }
  End end() { return End(); }
};
mut Box& second_of(mut Pair& pair) { return pair.second; }
[[unsafe_disjoint]] class Relay<lifetime a, lifetime b> {
  mut Pair&<a> left; mut Pair&<b> right; mut int position = 0;
public:
  Relay(mut Pair&<a> left, mut Pair&<b> right) : left(left), right(right) {}
  mut Box& operator*() mut {
    if (this.position == 0) { return second_of(this.left); }
    return second_of(this.right);
  }
  void operator++() mut { this.position += 1; }
  bool operator!=(End end) { return this.position != 2; }
};
class Two<lifetime a, lifetime b> {
  mut Pair&<a> left; mut Pair&<b> right;
public:
  Two(mut Pair&<a> left, mut Pair&<b> right) : left(left), right(right) {}
  Relay<_, _> begin_mut() mut { return Relay<_, _>(this.left, this.right); }
  End end() { return End(); }
};
void keep<lifetime o>(mut Kept<o>& kept, int&<o> number) { kept = Kept<o>(number); }
class Kept<lifetime o> { public: int&<o> number; Kept(int&<o> number) : number(number) {} };
// It holds the range only by address.
[[unsafe_disjoint]] class Address {
  mut Box* at = nullptr; mut int position = 0;
public:
  Address(mut Box& first) { this.at = &first; }
  mut Box& operator*() mut { unsafe { return *this.at; } }
  void operator++() mut { this.position += 1; }
  bool operator!=(End end) { return this.position != 1; }
};
class AddressRange {
  mut Box box;
public:
  AddressRange() : box(Box()) {}
  Address begin_mut() mut { return Address(this.box); }
  End end() { return End(); }
};
// It has not the attribute.
class Plain<lifetime a> {
  mut Pair&<a> pair; mut int position = 0;
public:
  Plain(mut Pair&<a> pair) : pair(pair) {}
  mut Box& operator*() mut { return this.pair.first; }
  void operator++() mut { this.position += 1; }
  bool operator!=(End end) { return this.position != 2; }
};
class PlainRange<lifetime a> {
  mut Pair&<a> pair;
public:
  PlainRange(mut Pair&<a> pair) : pair(pair) {}
  Plain<_> begin_mut() mut { return Plain<_>(this.pair); }
  End end() { return End(); }
};
int onlyAnAddress() {
  mut AddressRange range{}; int zero = 0; mut Kept kept{zero};
  for (mut Box& box : range) { box.add(); keep(kept, box.number); }
  return kept.number;
}
int withoutTheAttribute() {
  mut Pair pair{}; int zero = 0; mut Kept kept{zero};
  mut PlainRange range{pair};
  for (mut Box& box : range) { box.add(); keep(kept, box.number); }
  return kept.number;
}
int partOfTheCursor() {
  mut Pair pair{}; int zero = 0; mut Kept kept{zero};
  mut MixedRange range{pair};
  for (mut Box& box : range) { box.add(); keep(kept, box.number); }
  return kept.number;
}
int throughACall() {
  mut Pair left{}; mut Pair right{}; int zero = 0; mut Kept kept{zero};
  mut Two range{left, right};
  for (mut Box& box : range) { box.add(); keep(kept, box.number); }
  return kept.number;
}
int changesTheFirst() {
  mut Pair left{}; mut Pair right{}; int zero = 0; mut Kept kept{zero};
  mut Two range{left, right};
  for (mut Box& box : range) { box.add(); keep(kept, box.number); }
  left.first.add();
  return kept.number;
}
int changesTheSecond() {
  mut Pair left{}; mut Pair right{}; int zero = 0; mut Kept kept{zero};
  mut Two range{left, right};
  for (mut Box& box : range) { box.add(); keep(kept, box.number); }
  right.first.add();
  return kept.number;
}
int byHandInALoop() {
  mut Pair left{}; mut Pair right{}; mut Pair other{};
  mut Two range{left, right}; mut Two hand{left, right};
  mut int sum = 0;
  for (mut Box& box : range) { box.add(); }
  for (mut int i = 0; i < 2; i++) {
    mut auto step = hand.begin_mut();
    mut Box& one = *step;
    mut Box& two = *step;
    two.add(); one.add();
    sum += one.number;
  }
  return sum;
}
int main() { return 0; }
)",
               {{"partOfTheCursor", rejected, "conflicts"},
                {"onlyAnAddress", rejected, "conflicts"},
                {"withoutTheAttribute", rejected, "conflicts"},
                {"throughACall", accepted},
                {"changesTheFirst", rejected, "conflicts"},
                {"changesTheSecond", rejected, "conflicts"},
                {"byHandInALoop", rejected, "conflicts"}},
               {}, {}, true);
}

// MIR borrows the operands of an operator in the one instruction that calls it.
// Each of them is needed until the call, so they are compared with each other
// as the arguments of a function are. rustc 1.99 gives the same verdicts for
// `Item: AddAssign<&Item>` and so on.
GTI_UNIT_TEST(region_check_operands_of_one_instruction) {
  return check("operators that borrow a place twice", R"(
class Item {
public:
  mut int n = 1;
  Item() = default;
  void operator+=(Item& other) mut { this.n += other.n; }
  void operator-=(int other) mut { this.n -= other; }
  void operator*=(Item other) mut { this.n *= other.n; }
  Item operator+(mut Item& other) { other.n = 2; return Item(); }
  bool operator==(Item& other) { return this.n == other.n; }
  int operator[](Item& other) mut { this.n = 3; return other.n; }
  int operator()(mut Item& left, Item& right) { left.n = 4; return right.n; }
  int operator()(mut Item& left, mut Item& right, int by) { left.n = by; return right.n; }
  void operator++() mut { this.n += 1; }
  mut int& operator*() mut { return this.n; }
  mut Item& operator<<(mut Item& other) mut { other.n = 4; return this; }
};
Item& same(Item& of) { return of; }
class Outer { public: mut Item left; mut Item right; Outer() : left(Item()), right(Item()) {} };
class Refs<lifetime a, lifetime b> { public: mut Item&<a> x; mut Item&<b> y; Refs(mut Item&<a> x, mut Item&<b> y) : x(x), y(y) {} };
void local() { mut Item x{}; x += x; }
void reference(mut Item& x) { x += x; }
void field(mut Outer& o) { o.left += o.left; }
void element() { mut Item v[2] = {Item(), Item()}; v[0] += v[0]; }
void stored(mut Refs& r) { r.x += r.x; }
void earlier(mut Item& x) { Item& r = x; x += r; }
void returned(mut Item& x) { x += same(x); }
void index(mut Item& x) { int a = x[x]; }
void indexOther(mut Item& x, Item& y) { int a = x[y]; }
void callBoth(Item& f, mut Item& x) { int a = f(x, x); }
void callMut(Item& f, mut Item& x) { int a = f(x, x, 1); }
void callTwoMut(Item& f, mut Item& x, mut Item& y) { int a = f(x, y, 1); }
void callTwo(Item& f, mut Item& x, Item& y) { int a = f(x, y); }
void plus(mut Item& x) { Item a = x + x; }
void plusOther(mut Item& x, mut Item& y) { Item a = x + y; }
void shift(mut Item& x) { x << x; }
void shiftField(mut Outer& x) { x.left << x.right; }
void compare(Item& x) { bool a = x == x; }
void byValue(mut Item& x) { x -= x.n; }
void fields(mut Outer& o) { o.left += o.right; }
void storedFields(mut Refs& r) { r.x += r.y; }
void elements() { mut Item v[2] = {Item(), Item()}; Item w[2] = {Item(), Item()}; v[0] += w[0]; }
void step(mut Item& x) { ++x; int a = *x; }
void both(mut Item& a, Item& b) { a.n = b.n; }
void whole(mut Item& a, Outer& b) { a.n = b.left.n; }
void fieldAndWhole(mut Outer& o) { whole(o.left, o); }
void kept(mut Item& x) { mut Refs r{x, x}; r.x += r.x; }
void keptApart(mut Outer& o) { mut Refs r{o.left, o.right}; r.x += r.y; }
class Sum { public: mut int n = 0; Sum() = default; void operator+=(Outer& all) mut { this.n += all.left.n; } };
class Holder { public: mut Sum sum; mut Outer all; Holder() : sum(Sum()), all(Outer()) {} void add() mut { this.sum += this.all; } };
int main() { return 0; }
)",
               {
                   {"local", rejected, "conflicts"},
                   {"reference", rejected, "conflicts"},
                   {"field", rejected, "conflicts"},
                   {"element", rejected, "conflicts"},
                   {"stored", rejected, "conflicts"},
                   {"earlier", rejected, "conflicts"},
                   {"returned", rejected, "conflicts"},
                   {"index", rejected, "conflicts"},
                   {"callBoth", rejected, "conflicts"},
                   {"callMut", rejected, "conflicts"},
                   {"callTwoMut", accepted},
                   {"plus", rejected, "conflicts"},
                   {"shift", rejected, "conflicts"},
                   {"fieldAndWhole", rejected, "conflicts"},
                   {"kept", rejected, "conflicts"},
                   {"indexOther", accepted},
                   {"callTwo", accepted},
                   {"plusOther", accepted},
                   {"shiftField", accepted},
                   {"compare", accepted},
                   {"byValue", accepted},
                   {"fields", accepted},
                   {"storedFields", accepted},
                   {"elements", accepted},
                   {"step", accepted},
                   {"keptApart", accepted},
                   {"Holder::add", accepted},
               },
               {}, {}, true);
}

// An operator's receiver is borrowed after the arguments, but what its path
// goes through is borrowed before them: a call that finds an element or an
// owner's object, a payload. An argument that changes which place that is, or
// frees it, is rejected, by rustc 1.99 too. A stored reference can't be set
// again, and the value of an index is read before, so an argument cannot change
// those paths. GTI accepts `through`, `whole` and `element`, which rustc
// rejects (E0499): the argument has ended when the receiver is borrowed.
GTI_UNIT_TEST(region_check_operator_receiver_paths) {
  return check("arguments that change the receiver's path", R"(
import std.vector;
import std.memory;
class Item {
public:
  mut int n = 1;
  Item() = default;
  Item(int n) { this.n = n; }
  void operator+=(int other) mut { this.n += other; }
  void add(int other) mut { this.n += other; }
  int operator+(int other) { return this.n + other; }
};
int grow(mut std::vector<Item>& v) { v.push_back(Item(5)); return 1; }
int touch(mut Item& x) { x.n = 3; return 1; }
int replace(mut std::unique_ptr<Item>& p) { p = std::make_unique<Item>(7); return 1; }
int bump(mut int& x) { x = 2; return 1; }
class RefInt<lifetime a> { public: mut Item&<a> x; int by; RefInt(mut Item&<a> x, int by) : x(x), by(by) {} };
enum class Box { Empty, Full(Item item) };
int empty(mut Box& b) { b = Box::Empty; return 1; }

void vectorElement(mut std::vector<Item>& v) { v[0u64] += grow(v); }
void vectorElementPlus(mut std::vector<Item>& v) { int a = v[0u64] + grow(v); }
void vectorElementField(mut std::vector<Item>& v) { v[0u64].n += grow(v); }
void vectorConstructor(mut std::vector<Item>& v) { mut RefInt r{v[0u64], grow(v)}; r.x += 1; }
void arrayOfVectors() { mut std::vector<Item> v[2] = {std::vector<Item>(), std::vector<Item>()}; v[0][0u64] += grow(v[0]); }
void owned(mut std::unique_ptr<Item>& p) { *p += replace(p); }
void ownedPlus(mut std::unique_ptr<Item>& p) { int a = *p + replace(p); }
void ownedConstructor(mut std::unique_ptr<Item>& p) { mut RefInt r{*p, replace(p)}; r.x += 1; }
void payload(mut Box& b) { switch (b) { case Box::Full(mut auto& i): i += empty(b); break; case Box::Empty: break; } }

void vectorOther(mut std::vector<Item>& v, mut std::vector<Item>& w) { v[0u64] += grow(w); }
void vectorOtherPlus(mut std::vector<Item>& v, mut std::vector<Item>& w) { int a = v[0u64] + grow(w); }
void vectorOtherConstructor(mut std::vector<Item>& v, mut std::vector<Item>& w) { mut RefInt r{v[0u64], grow(w)}; r.x += 1; }
void ownedOther(mut std::unique_ptr<Item>& p, mut std::unique_ptr<Item>& q) { *p += replace(q); }
void payloadOther(mut Box& b, mut Box& c) { switch (b) { case Box::Full(mut auto& i): i += empty(c); break; case Box::Empty: break; } }
class Hold<lifetime a> { public: mut Item&<a> ref; mut int other = 0; Hold(mut Item&<a> ref) : ref(ref) {} };
int write(mut Hold& h) { h.ref.n = 4; return 1; }
int next(mut int& i) { i = 1; return 1; }
void through(mut Hold& h) { h.ref += write(h); }
void refFieldOther(mut Hold& h) { h.ref += bump(h.other); }
void whole(mut Item& x) { x += touch(x); }
void element() { mut Item v[2] = {Item(), Item()}; v[0] += touch(v[0]); }
void indexChanged(mut int i) { mut Item v[2] = {Item(), Item()}; v[i] += next(i); }
void indexChangedMethod(mut int i) { mut Item v[2] = {Item(), Item()}; v[i].add(next(i)); }
int main() { return 0; }
)",
               {
                   {"vectorElement", rejected, "conflicts"},
                   {"vectorElementPlus", rejected, "conflicts"},
                   {"vectorElementField", rejected, "conflicts"},
                   {"vectorConstructor", rejected, "conflicts"},
                   {"arrayOfVectors", rejected, "conflicts"},
                   {"owned", rejected, "conflicts"},
                   {"ownedPlus", rejected, "conflicts"},
                   {"ownedConstructor", rejected, "conflicts"},
                   {"payload", rejected, "conflicts"},
                   {"vectorOther", accepted},
                   {"vectorOtherPlus", accepted},
                   {"vectorOtherConstructor", accepted},
                   {"ownedOther", accepted},
                   {"payloadOther", accepted},
                   {"refFieldOther", accepted},
                   {"indexChangedMethod", accepted},
                   {"indexChanged", accepted},
                   {"through", rejected, "conflicts"},
                   {"whole", accepted},
                   {"element", accepted},
               },
               {}, {}, true);
}

// What a receiver's path goes through decides when it counts as borrowed. A
// variable, a part of it and an element of an array that it holds by value stay
// where they are, so they are borrowed after the operand (LC-5). A stored
// reference counts as borrowed before, as rustc 1.99 has it for every receiver:
// it rejects `rowField`, `rowLocal`, `rows` and `whole` too.
GTI_UNIT_TEST(region_check_operator_receiver_order) {
  return check("operands that use the receiver", R"(
import std.vector;
import std.memory;
class Item { public: mut int n = 1; Item() = default; void operator+=(int other) mut { this.n += other; } int operator+(int o) { return this.n + o; } int operator[](int o) mut { return o; } };
class Hold<lifetime a> { public: mut Item&<a> ref; mut int other = 0; Hold(mut Item&<a> ref) : ref(ref) {} };
class Row { public: mut Item cells[2]; mut int other = 0; Row() : cells({Item(), Item()}) {} };
class RowRef<lifetime a> { public: mut Row&<a> row; mut int other = 0; RowRef(mut Row&<a> row) : row(row) {} };
int write(mut Hold& h) { h.ref.n = 4; return 1; }
int touch(mut Item& x) { x.n = 3; return 1; }
int turn(mut RowRef& r) { r.row.cells[0].n = 2; return 1; }
int bump(mut int& x) { x = 2; return 1; }
bool yes() { return true; }
void ref(mut Hold& h) { h.ref += write(h); }
void refPlus(mut Hold& h) { int a = h.ref + write(h); }
void refIndex(mut Hold& h) { int a = h.ref[write(h)]; }
void refNested(mut Hold& h) { h.ref += 1 + (2 * write(h)); }
void refChoice(mut Hold& h) { h.ref += yes() ? 1 : write(h); }
void refChoiceFirst(mut Hold& h, bool b) { h.ref += b ? write(h) : 1; }
void refAnd(mut Hold& h, bool b) { h.ref += (b && write(h) == 1) ? 2 : 1; }
void refRow(mut RowRef& r) { r.row.cells[0] += turn(r); }
void refRowElement(mut RowRef& r) { r.row.cells[0] += touch(r.row.cells[0]); }
void vectorRow(mut std::vector<Row>& v) { v[0u64].cells[0] += touch(v[0u64].cells[0]); }
void ownedRow(mut std::unique_ptr<Row>& p) { (*p).cells[0] += touch((*p).cells[0]); }
void refOther(mut Hold& h) { h.ref += bump(h.other); }
void refRead(mut Hold& h) { h.ref += h.ref.n; }
void refReadCall(mut Hold& h) { h.ref += h.ref + 1; }
void refTwice(mut Hold& h) { h.ref += bump(h.other); h.ref += bump(h.other); h.ref.n = 1; int a = write(h); }
void refLoop(mut Hold& h) { for (mut int i = 0; i < 3; i += 1) { h.ref += bump(h.other); int a = write(h); } }
void refRowOther(mut RowRef& r) { r.row.cells[0] += bump(r.other); }
void rowField(mut Row& r) { r.cells[0] += touch(r.cells[0]); }
void rowLocal() { mut Row r{}; r.cells[0] += touch(r.cells[0]); }
void rows() { mut Row r[2] = {Row(), Row()}; r[1].cells[0] += touch(r[1].cells[0]); }
void whole(mut Item& x) { x += touch(x); }
int main() { return 0; }
)",
               {
                   {"ref", rejected, "conflicts"},
                   {"refPlus", rejected, "conflicts"},
                   {"refIndex", rejected, "conflicts"},
                   {"refNested", rejected, "conflicts"},
                   {"refChoice", rejected, "conflicts"},
                   {"refChoiceFirst", rejected, "conflicts"},
                   {"refAnd", rejected, "conflicts"},
                   {"refRow", rejected, "conflicts"},
                   {"refRowElement", rejected, "conflicts"},
                   {"vectorRow", rejected, "conflicts"},
                   {"ownedRow", rejected, "conflicts"},
                   {"refOther", accepted},
                   {"refRead", accepted},
                   {"refReadCall", accepted},
                   {"refTwice", accepted},
                   {"refLoop", accepted},
                   {"refRowOther", accepted},
                   {"rowField", accepted},
                   {"rowLocal", accepted},
                   {"rows", accepted},
                   {"whole", accepted},
               },
               {}, {}, true);
}

// An implicit constructor makes the argument of a function or a method, never
// that of an operator or a constructor. What it keeps is borrowed until the
// call.
GTI_UNIT_TEST(region_check_implicit_constructor_operands) {
  return check("arguments made by implicit constructors", R"(
class Data { public: mut int n = 1; Data() = default; };
class Wrap<lifetime a> { public: Data&<a> of; implicit Wrap(Data&<a> of) : of(of) {} };
class Item {
public:
  mut Data data; mut Data rest;
  Item() : data(Data()), rest(Data()) {}
  void operator+=(Wrap other) mut { this.data.n += other.of.n; }
  void add(Wrap other) mut { this.data.n += other.of.n; }
};
void change(mut Data& x, Wrap by) { x.n = by.of.n; }
void implicitArgument(mut Data& x) { change(x, x); }
void implicitMethod(mut Item& x) { x.add(x.data); }
void implicitOther(mut Data& x, Data& y) { change(x, y); }
void implicitField(mut Item& x) { change(x.data, x.rest); }
void implicitMethodOther(mut Item& x, Data& y) { x.add(y); }
int main() { return 0; }
)",
               {{"implicitArgument", rejected, "conflicts"},
                {"implicitMethod", rejected, "conflicts"},
                {"implicitOther", accepted},
                {"implicitField", accepted},
                {"implicitMethodOther", accepted}},
               {}, {}, true);
}

// No operand may be made at the point of another that it conflicts with: the
// solver would not compare them. Lowering makes no such join.
GTI_UNIT_TEST(region_check_operands_of_one_step) {
  const std::string source = R"(
class Item { public: mut int n = 1; Item() = default; };
void joined(bool first, mut Item& x) { int n = first ? 1 : 2; x.n = n; }
int main() { return 0; }
)";
  return check("as lowered", source, {{"joined", accepted}}) +
         check(
             "with a join of two borrows", source, {{"joined", unsupported}},
             [](const HirProgram &hir, MirProgram &program) {
               MirBody &body = bodyOf(hir, program, "joined");
               const auto item =
                   std::ranges::find_if(body.places, [](const MirPlace &place) {
                     return place.type.kind == SemanticType::Kind::Class &&
                            place.projections.size() == 1;
                   });
               const auto jump =
                   std::ranges::find_if(body.blocks, [](const MirBlock &block) {
                     return block.terminator.kind == MirTerminatorKind::Goto;
                   });
               const MirBlockId target = jump->terminator.target;
               for (const auto kind :
                    {MirOperandKind::BorrowWrite, MirOperandKind::BorrowRead}) {
                 MirValue value = body.values.front();
                 value.id = body.values.size() + 1;
                 value.info.type = SemanticType::referenceTo(
                     item->type, kind == MirOperandKind::BorrowWrite
                                     ? AccessMode::Mutable
                                     : AccessMode::ReadOnly);
                 body.values.push_back(value);
                 MirOperand operand;
                 operand.kind = kind;
                 operand.place = item->id;
                 operand.type = item->type;
                 for (MirBlock &block : body.blocks) {
                   if (block.id == target)
                     block.parameters.push_back(
                         {.value = value.id, .type = value.info.type});
                   if (block.terminator.target == target)
                     block.terminator.targetArguments.push_back(operand);
                   if (block.terminator.elseTarget == target)
                     block.terminator.elseArguments.push_back(operand);
                 }
               }
             });
}

// Programs with cursors over a pair of boxes, which keep the elements' numbers.
std::string cursorProgram(std::string_view rest) {
  return std::string(R"(
class Box {
public:
  mut int number = 0;
  Box() = default;
  void add() mut { this.number += 1; }
};
class End { public: End() {} };
class Pair {
public:
  mut Box first; mut Box second;
  Pair() : first(Box()), second(Box()) {}
};
class Kept<lifetime o> { public: int&<o> number; Kept(int&<o> number) : number(number) {} };
void keep<lifetime o>(mut Kept<o>& kept, int&<o> number) { kept = Kept<o>(number); }
)") + std::string(rest) +
         "int main() { return 0; }\n";
}

// A lifetime written in the result decides what an element borrows. The body is
// held to it, except that the attribute lets it return a stored `mut`
// reference's lifetime out of a shorter `mut this`. By hand such an element
// borrows the cursor, or two of them could be the same.
GTI_UNIT_TEST(region_check_written_loop_elements) {
  return check("elements with a written lifetime", cursorProgram(R"(
int zero = 0;
[[unsafe_disjoint]] class Written<lifetime a> {
  mut Pair&<a> pair; mut int position = 0;
public:
  Written(mut Pair&<a> pair) : pair(pair) {}
  mut Box&<a> operator*() mut { if (this.position == 0) { return this.pair.first; } return this.pair.second; }
  void operator++() mut { this.position += 1; }
  bool operator!=(End end) { return this.position != 2; }
};
class WrittenRange<lifetime a> {
  mut Pair&<a> pair;
public:
  WrittenRange(mut Pair&<a> pair) : pair(pair) {}
  Written<_> begin_mut() mut { return Written<_>(this.pair); }
  End end() { return End(); }
};
class Bare<lifetime a> {
  mut Pair&<a> pair; mut int position = 0;
public:
  Bare(mut Pair&<a> pair) : pair(pair) {}
  mut Box&<a> operator*() mut { if (this.position == 0) { return this.pair.first; } return this.pair.second; }
  void operator++() mut { this.position += 1; }
  bool operator!=(End end) { return this.position != 2; }
};
[[unsafe_disjoint]] class Hoard<lifetime a> {
  mut Pair&<a> pair; mut int position = 0;
  mut Kept<a> held;
public:
  Hoard(mut Pair&<a> pair, Kept<a> held) : pair(pair), held(held) {}
  mut Box&<a> operator*() mut { this.held = Kept<a>(this.pair.first.number); return this.pair.second; }
  void operator++() mut { this.position += 1; }
  bool operator!=(End end) { return this.position != 2; }
};
[[unsafe_disjoint]] class Part<lifetime a> {
  mut Pair&<a> pair; mut int position = 0;
  mut Box own;
public:
  Part(mut Pair&<a> pair) : pair(pair), own(Box()) {}
  mut Box&<a> operator*() mut { return this.own; }
  void operator++() mut { this.position += 1; }
  bool operator!=(End end) { return this.position != 2; }
};
[[unsafe_disjoint]] class Other<lifetime a, lifetime b> {
  mut Pair&<a> pair; mut Pair&<b> other;
public:
  Other(mut Pair&<a> pair, mut Pair&<b> other) : pair(pair), other(other) {}
  mut Box&<b> operator*() mut { return this.pair.first; }
};
[[unsafe_disjoint]] class Vouched<lifetime a> {
  mut Pair&<a> pair; mut Box* at = nullptr;
public:
  Vouched(mut Pair&<a> pair, mut Box* at) : pair(pair) { this.at = at; }
  mut Box&<a> operator*() mut { unsafe { return *this.at; } }
};
int loop() {
  mut Pair pair{}; int zero = 0; mut Kept kept{zero}; mut WrittenRange range{pair};
  for (mut Box& box : range) { box.add(); keep(kept, box.number); }
  return kept.number;
}
int changedAfter() {
  mut Pair pair{}; int zero = 0; mut Kept kept{zero}; mut WrittenRange range{pair};
  for (mut Box& box : range) { box.add(); keep(kept, box.number); }
  pair.first.add();
  return kept.number;
}
int twiceByHand() {
  mut Pair pair{}; mut Written step{pair};
  mut Box& one = *step; mut Box& two = *step;
  two.add(); one.add();
  return 0;
}
int byHandInALoop() {
  mut Pair pair{}; mut Pair other{}; mut Written step{pair}; mut WrittenRange range{other};
  int zero = 0; mut Kept kept{zero};
  for (mut Box& box : range) { box.add(); mut Box& hand = *step; hand.add(); keep(kept, hand.number); }
  return kept.number;
}
int onceByHand() {
  mut Pair pair{}; mut Written step{pair};
  mut Box& one = *step; one.add();
  ++step;
  mut Box& two = *step; two.add();
  return 0;
}
int vouchedByHand(mut Box* at) {
  mut Pair pair{}; mut Vouched step{pair, at};
  mut Box& one = *step; mut Box& two = *step;
  two.add(); one.add();
  return 0;
}
)"),
               {{"Written::__gti_operator_dereference", accepted},
                {"Bare::__gti_operator_dereference", rejected, "must outlive"},
                {"Hoard::__gti_operator_dereference", rejected, "must outlive"},
                {"Part::__gti_operator_dereference", rejected, "must outlive"},
                {"Other::__gti_operator_dereference", rejected, "must outlive"},
                {"Vouched::__gti_operator_dereference", accepted},
                {"loop", accepted},
                {"changedAfter", rejected, "conflicts"},
                {"twiceByHand", rejected, "conflicts"},
                {"byHandInALoop", rejected, "conflicts"},
                {"onceByHand", accepted},
                {"vouchedByHand", accepted}},
               {}, {}, true);
}

// Without a written lifetime an element borrows the cursor until the body is
// proved to lend what the cursor refers to.
GTI_UNIT_TEST(region_check_unproved_loop_elements) {
  return check("elements that borrow the cursor", cursorProgram(R"(
mut int steps = 0;
mut Box& again_of(mut Again<_>& step) { return *step; }
[[unsafe_disjoint]] class Again<lifetime a> {
  mut Pair&<a> pair; mut int position = 0;
public:
  Again(mut Pair&<a> pair) : pair(pair) {}
  mut Box& operator*() mut { if (this.position == 0) { return this.pair.first; } this.position = 0; return again_of(this); }
  void operator++() mut { this.position += 1; }
  bool operator!=(End end) { return this.position != 2; }
};
class AgainRange<lifetime a> {
  mut Pair&<a> pair;
public:
  AgainRange(mut Pair&<a> pair) : pair(pair) {}
  Again<_> begin_mut() mut { return Again<_>(this.pair); }
  End end() { return End(); }
};
[[unsafe_disjoint]] class Global<lifetime a> {
  mut Pair&<a> pair; mut int position = 0;
public:
  Global(mut Pair&<a> pair) : pair(pair) {}
  mut Box& operator*() mut { mut int& count = steps; count += 1; return this.pair.first; }
  void operator++() mut { this.position += 1; }
  bool operator!=(End end) { return this.position != 2; }
};
class GlobalRange<lifetime a> {
  mut Pair&<a> pair;
public:
  GlobalRange(mut Pair&<a> pair) : pair(pair) {}
  Global<_> begin_mut() mut { return Global<_>(this.pair); }
  End end() { return End(); }
};
mut Box& counted(mut Pair& pair) { mut int& count = steps; count += 1; return pair.first; }
[[unsafe_disjoint]] class Called<lifetime a> {
  mut Pair&<a> pair; mut int position = 0;
public:
  Called(mut Pair&<a> pair) : pair(pair) {}
  mut Box& operator*() mut { return counted(this.pair); }
  void operator++() mut { this.position += 1; }
  bool operator!=(End end) { return this.position != 2; }
};
class CalledRange<lifetime a> {
  mut Pair&<a> pair;
public:
  CalledRange(mut Pair&<a> pair) : pair(pair) {}
  Called<_> begin_mut() mut { return Called<_>(this.pair); }
  End end() { return End(); }
};
[[unsafe_disjoint]] class Open<lifetime a> {
  mut Pair&<a> pair; mut int position = 0;
public:
  Open(mut Pair&<a> pair) : pair(pair) {}
  virtual mut Box& operator*() mut { return this.pair.first; }
  void operator++() mut { this.position += 1; }
  bool operator!=(End end) { return this.position != 2; }
};
class OpenRange<lifetime a> {
  mut Pair&<a> pair;
public:
  OpenRange(mut Pair&<a> pair) : pair(pair) {}
  Open<_> begin_mut() mut { return Open<_>(this.pair); }
  End end() { return End(); }
};
[[unsafe_disjoint]] class Both<lifetime a> {
  mut Pair&<a> pair; mut int position = 0;
public:
  Both(mut Pair&<a> pair) : pair(pair) {}
  mut Box& operator*() mut { return this.pair.first; }
  Box& operator*() { return this.pair.first; }
  void operator++() mut { this.position += 1; }
  bool operator!=(End end) { return this.position != 2; }
};
class BothRange<lifetime a> {
  mut Pair&<a> pair;
public:
  BothRange(mut Pair&<a> pair) : pair(pair) {}
  Both<_> begin_mut() mut { return Both<_>(this.pair); }
  End end() { return End(); }
};
class BothReadRange<lifetime a> {
  mut Pair&<a> pair; mut Pair* at = nullptr;
public:
  BothReadRange(mut Pair&<a> pair, mut Pair* at) : pair(pair) { this.at = at; }
  Both<_> begin() { unsafe { return Both<_>(*this.at); } }
  End end() { return End(); }
};
int again() {
  mut Pair pair{}; int zero = 0; mut Kept kept{zero}; mut AgainRange range{pair};
  for (mut Box& box : range) { box.add(); keep(kept, box.number); }
  return kept.number;
}
int unjudged() {
  mut Pair pair{}; int zero = 0; mut Kept kept{zero}; mut GlobalRange range{pair};
  for (mut Box& box : range) { box.add(); keep(kept, box.number); }
  return kept.number;
}
int unjudgedCallee() {
  mut Pair pair{}; int zero = 0; mut Kept kept{zero}; mut CalledRange range{pair};
  for (mut Box& box : range) { box.add(); keep(kept, box.number); }
  return kept.number;
}
int overridable() {
  mut Pair pair{}; int zero = 0; mut Kept kept{zero}; mut OpenRange range{pair};
  for (mut Box& box : range) { box.add(); keep(kept, box.number); }
  return kept.number;
}
int both() {
  mut Pair pair{}; int zero = 0; mut Kept kept{zero}; mut BothRange range{pair};
  for (mut Box& box : range) { box.add(); keep(kept, box.number); }
  return kept.number;
}
int readOnly(mut Pair* at) {
  mut Pair pair{}; int zero = 0; mut Kept kept{zero}; mut BothReadRange range{pair, at};
  for (Box& box : range) { keep(kept, box.number); }
  return kept.number;
}
)"),
               {{"again", rejected, "conflicts"},
                {"unjudged", rejected, "conflicts"},
                {"unjudgedCallee", unsupported},
                {"overridable", rejected, "conflicts"},
                {"both", accepted},
                {"readOnly", rejected, "conflicts"}},
               incompleteFunctions({"Global::operator*", "counted"}), {}, true);
}

// The compiler walks a fixed array itself, and each step has another element.
// rustc 1.99 gives the same verdicts for `for box in boxes.iter_mut()`.
GTI_UNIT_TEST(region_check_array_loop_elements) {
  return check("elements of an array in a range loop", R"(
class Box {
public:
  mut int number = 0;
  Box() = default;
  void add() mut { this.number += 1; }
};
class Kept<lifetime o> { public: int&<o> number; Kept(int&<o> number) : number(number) {} };
void keep<lifetime o>(mut Kept<o>& kept, int&<o> number) { kept = Kept<o>(number); }
int kept() {
  mut Box boxes[2] = {Box(), Box()}; int zero = 0; mut Kept kept{zero};
  for (mut Box& box : boxes) { box.add(); keep(kept, box.number); }
  return kept.number;
}
int sameStep() {
  mut Box boxes[2] = {Box(), Box()}; int zero = 0; mut Kept kept{zero};
  for (mut Box& box : boxes) { keep(kept, box.number); box.add(); }
  return kept.number;
}
int afterTheLoop() {
  mut Box boxes[2] = {Box(), Box()}; int zero = 0; mut Kept kept{zero};
  for (mut Box& box : boxes) { keep(kept, box.number); }
  boxes[0].add();
  return kept.number;
}
int throughTheArray() {
  mut Box boxes[2] = {Box(), Box()};
  mut int sum = 0;
  for (mut Box& box : boxes) { boxes[0].add(); sum += box.number; }
  return sum;
}
int pastTheArray() {
  int zero = 0; mut Kept kept{zero};
  { mut Box boxes[2] = {Box(), Box()}; for (mut Box& box : boxes) { keep(kept, box.number); } }
  return kept.number;
}
int twoLoops() {
  mut Box boxes[2] = {Box(), Box()};
  for (mut Box& outer : boxes) { for (mut Box& inner : boxes) { inner.add(); } outer.add(); }
  return 0;
}
int overwritten() {
  mut Box boxes[2] = {Box(), Box()}; int zero = 0; mut Kept kept{zero};
  for (mut Box& box : boxes) { keep(kept, box.number); boxes = {Box(), Box()}; }
  return kept.number;
}
int moved() {
  mut Box boxes[2] = {Box(), Box()}; int zero = 0; mut Kept kept{zero};
  for (mut Box& box : boxes) { keep(kept, box.number); }
  auto gone = std::move(boxes);
  return kept.number;
}
int indexed() {
  mut Box boxes[2] = {Box(), Box()}; int zero = 0; mut Kept kept{zero};
  for (mut int i = 0; i < 2; i++) { boxes[i].add(); keep(kept, boxes[i].number); }
  return kept.number;
}
class Boxes { public: mut Box all[2] = {Box(), Box()}; Boxes() = default; };
int part() {
  mut Boxes boxes{}; int zero = 0; mut Kept kept{zero};
  for (mut Box& box : boxes.all) { box.add(); keep(kept, box.number); }
  return kept.number;
}
int partAndWhole() {
  mut Boxes boxes{}; int zero = 0; mut Kept kept{zero};
  for (mut Box& box : boxes.all) { keep(kept, box.number); boxes = Boxes(); }
  return kept.number;
}
void behind(mut Boxes& boxes) {
  int zero = 0; mut Kept kept{zero};
  for (mut Box& box : boxes.all) { box.add(); keep(kept, box.number); }
  boxes.all[0].add();
}
int behindAndUsed(mut Boxes& boxes) {
  int zero = 0; mut Kept kept{zero};
  for (mut Box& box : boxes.all) { keep(kept, box.number); }
  boxes.all[0].add();
  return kept.number;
}
int main() { return 0; }
)",
               {{"overwritten", rejected, "conflicts"},
                {"moved", rejected, "conflicts"},
                {"indexed", rejected, "conflicts"},
                {"part", accepted},
                {"partAndWhole", rejected, "conflicts"},
                {"behind", accepted},
                {"behindAndUsed", rejected, "conflicts"},
                {"kept", accepted},
                {"sameStep", rejected, "conflicts"},
                {"afterTheLoop", rejected, "conflicts"},
                {"throughTheArray", rejected, "conflicts"},
                {"pastTheArray", rejected, "the end of its"},
                {"twoLoops", rejected, "conflicts"}},
               {}, {}, true);
}

// A written lifetime binds the type of the expression it is in or the variable
// it declares. A variable with an inferred type takes the value, and
// `V<static>` is a value that can also live shorter. rustc 1.99 says the same
// of `let mut v = Vec::<V<'static>>::new()` and `let mut v: Vec<V<'static>>`.
GTI_UNIT_TEST(region_check_written_lifetime_of_a_value) {
  return check("a lifetime written in the value of an `auto` variable", R"(
import std.vector;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int inferred<lifetime b>(V<b> y) {
  mut auto v = std::vector<V<static>>(); v.push_back(y); return int(v.size());
}
int annotated<lifetime b>(V<b> y) {
  mut std::vector<V<static>> v{}; v.push_back(y); return int(v.size());
}
int both<lifetime b>(V<b> y) {
  mut std::vector<V<static>> v = std::vector<V<static>>(); v.push_back(y);
  return int(v.size());
}
int main() { return 0; }
)",
               {{"inferred", accepted},
                {"annotated", rejected, "must outlive static"},
                {"both", rejected, "must outlive static"}},
               {}, {}, true);
}

// The definitions of tests/ui/borrow/declared_stores/referent_escape_through
// keep one unwritten input in another. rustc 1.99 rejects them, because a
// signature must say that the one outlives the other. Here nothing is written,
// so the signature leaves the relation to its callers (LC-7), and each of them
// has to provide it: what the object keeps ends no sooner than the object is
// last used. A signature that names both lifetimes is held to its text.
GTI_UNIT_TEST(region_check_unwritten_inputs_kept_in_inputs) {
  return check("an unwritten input kept in another one", R"(
class Pt { public: mut int x; Pt(int x) : x(x) {} };
class PV { public: Pt& p; PV(Pt& p) : p(p) {} };
class Holder {
  PV lease;
public:
  Holder(Pt& p) : lease(PV(p)) {}
  void lend(mut PV& h) { h = PV(this.lease.p); }
};
class Ctx {
  Pt& r;
public:
  Ctx(Pt& r) : r(r) {}
  void lend(mut PV& h) { h = PV(this.r); }
};
void rebuild(mut PV& h, PV src) { h = PV(src.p); }
void throughLambda(mut PV& h, Pt& s) {
  auto f = [](mut PV& o, Pt& q) -> void { o = PV(q); };
  f(h, s);
}
void named<lifetime a, lifetime b, lifetime c>(mut PV<a>&<c> h, PV<b> src) { h = PV(src.p); }
int lives() {
  Pt first{1}; Pt second{2}; mut PV view{first};
  Holder(second).lend(view); Ctx(second).lend(view);
  rebuild(view, PV(second)); throughLambda(view, second);
  return view.p.x;
}
int deadHolder() { Pt a{1}; mut PV view{a}; { Pt b{2}; Holder(b).lend(view); } return view.p.x; }
int deadCtx() { Pt a{1}; mut PV view{a}; { Pt b{2}; Ctx(b).lend(view); } return view.p.x; }
int deadRebuild() { Pt a{1}; mut PV view{a}; { Pt b{2}; rebuild(view, PV(b)); } return view.p.x; }
int deadLambda() { Pt a{1}; mut PV view{a}; { Pt b{2}; throughLambda(view, b); } return view.p.x; }
int main() { return 0; }
)",
               {{"Holder::lend", accepted},
                {"Ctx::lend", accepted},
                {"rebuild", accepted},
                {"throughLambda", accepted},
                {"named", rejected, "must outlive"},
                {"lives", accepted},
                {"deadHolder", rejected, "the end of its value"},
                {"deadCtx", rejected, "the end of its value"},
                {"deadRebuild", rejected, "the end of its value"},
                {"deadLambda", rejected, "the end of its value"}},
               {}, {}, true);
}

// A body that uses a name which is an alias for a type with a lifetime
// somewhere is not judged. A variable of that name is no such use.
GTI_UNIT_TEST(region_check_variables_named_like_types) {
  return check(
      "a variable with the name of an alias", R"(
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int one = 1;
class Keeps { public: using mark = V<static>; Keeps() {} mark make() { return mark(one); } };
class Reader { public: mut int n = 1; Reader() = default; int position() { return this.n; } };
int parameter(Reader mark) { return mark.position(); }
int local() { mut Reader mark{}; mark.n = 2; return mark.position(); }
int loop() { mut int sum = 0; for (mut int mark = 0; mark < 2; mark++) { sum += mark; } return sum; }
int main() { return 0; }
)",
      {{"parameter", accepted}, {"local", accepted}, {"loop", accepted}});
}

// A constructor can choose what its one reference refers to among several
// parameters. Bodies are lowered for the check whether or not a construction
// reaches them, with the suppliers that a construction would name.
GTI_UNIT_TEST(region_check_constructor_with_two_suppliers) {
  return check("one stored reference from two parameters", R"(
int&<s> choose<lifetime s>(int&<s> left, int&<s> right, bool first) {
  if (first) { return left; }
  return right;
}
struct Called<lifetime d> {
  int&<d> value;
  Called(int&<d> l, int&<d> r, bool f) : value(choose(l, r, f)) {}
};
struct Uncalled<lifetime d> {
  int&<d> value;
  Uncalled(int&<d> i) : value(i) {}
  Uncalled(int&<d> l, int&<d> r, bool f) : value(choose(l, r, f)) {}
};
int right() {
  int a = 1; int b = 2;
  Called one{a, b, true}; Uncalled other{b};
  return one.value + other.value;
}
int main() { return 0; }
)",
               {{"right", accepted}});
}

// Stable method receiver paths borrow after argument effects, while an
// argument kept through the call or an invalidated owner still conflicts.
GTI_UNIT_TEST(region_check_method_receiver_order) {
  return check("method receiver order", R"(
import std.vector;
class Item {
public:
  mut int n = 1;
  Item() = default;
  void add(int v) mut { this.n += v; }
  void addRef(int& v) mut { this.n += v; }
};
int touch(mut Item& x) { x.n = 3; return 1; }
int& observe(Item& x) { return x.n; }
int grow(mut std::vector<Item>& x) { x.push_back(Item()); return 1; }
int bump(mut int& i) { i = 1; return 1; }
void stable() { mut Item x{}; x.add(touch(x)); }
void reference(mut Item& x) { x.add(touch(x)); }
void array() { mut Item x[2] = {Item(), Item()}; x[0].add(touch(x[0])); }
void indexed(mut int i) { mut Item x[2] = {Item(), Item()}; x[i].add(bump(i)); }
void retained() { mut Item x{}; x.addRef(observe(x)); }
void moving(mut std::vector<Item>& x) { x[0u64].add(grow(x)); }
int main() { return 0; }
)",
               {{"stable", accepted},
                {"reference", accepted},
                {"array", accepted},
                {"indexed", accepted},
                {"retained", rejected},
                {"moving", rejected}},
               {}, {}, true);
}

// Index expressions are saved before argument effects; replacing a stable
// object changes what its later borrow sees. Indirect paths stay protected.
GTI_UNIT_TEST(region_check_method_receiver_identity) {
  return check("method receiver identity", R"(
import std.memory;
import std.utility;
class Item {
public:
  mut int n = 1;
  Item() = default;
  Item(int n) : n(n) {}
  void add(int v) mut { this.n += v; }
  void addRef(int& v) mut { this.n += v; }
  int read(int v) { return this.n + v; }
};
int select(mut int& i) { int old = i; i += 1; return old; }
int touch(mut Item& x) { x.n = 3; return 1; }
int replace(mut std::unique_ptr<Item>& x) { x = std::make_unique<Item>(7); return 1; }
int reset(mut Item& x) { x = Item(7); return 1; }
int eat(Item x) { return x.n; }
struct Wrap {
  mut Item cells[2];
  Wrap() : cells({Item(), Item()}) {}
  mut Item& operator[](int i) mut { return this.cells[i]; }
};
int impureIndex() {
  mut Item cells[2] = {Item(), Item()};
  mut int i = 0;
  cells[select(i)].add(touch(cells[1]));
  return cells[0].n == 2 && cells[1].n == 3 && i == 1 ? 0 : 1;
}
int replacedStable() { mut Item x{}; x.add(reset(x)); return x.n == 8 ? 0 : 1; }
int readStable() { mut Item x{}; return x.read(touch(x)) == 4 ? 0 : 1; }
void owner(mut std::unique_ptr<Item>& x) { x->add(replace(x)); }
void ownerNested(mut std::unique_ptr<Wrap>& x) { (*x)[0].add((x = std::make_unique<Wrap>(), 1)); }
void overloaded(mut Wrap& x) { x[0].add(touch(x[1])); }
class Hold<lifetime a> { public: mut Item&<a> ref; Hold(mut Item&<a> ref) : ref(ref) {} };
int change(mut Hold& h) { h.ref.n = 4; return 1; }
void storedReference(mut Hold& h) { h.ref.add(change(h)); }
int main() { return impureIndex() + replacedStable() + readStable(); }
)",
               {{"impureIndex", accepted},
                {"replacedStable", accepted},
                {"readStable", accepted},
                {"owner", rejected},
                {"ownerNested", rejected},
                {"overloaded", rejected},
                {"storedReference", rejected}},
               {}, {}, true);
}

// A signature-only outer parameter composes with each inner lifetime slot:
// mutable storage stays invariant, and two negative layers are covariant.
GTI_UNIT_TEST(region_check_signature_composed_variance) {
  return check("composed signature variance", R"(
import std.functional;
import std.utility;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
class M<lifetime a> { public: mut V<a>* p = nullptr; M() = default; };
struct P<T> { std::function_ptr<int(T)> f; P(std::function_ptr<int(T)> f) : f(f) {} };
void mutableInner<lifetime a, lifetime b>(mut P<M<a>>& d, P<M<b>> s)
  requires outlives<a,b> { d = std::move(s); }
void mutableInnerOther<lifetime a, lifetime b>(mut P<M<a>>& d, P<M<b>> s)
  requires outlives<b,a> { d = std::move(s); }
void doubleContra<lifetime a, lifetime b>(mut P<P<V<a>>>& d, P<P<V<b>>> s)
  requires outlives<b,a> { d = std::move(s); }
void doubleContraWrong<lifetime a, lifetime b>(mut P<P<V<a>>>& d, P<P<V<b>>> s)
  requires outlives<a,b> { d = std::move(s); }
int main() { return 0; }
)",
               {{"mutableInner", rejected},
                {"mutableInnerOther", rejected},
                {"doubleContra", accepted},
                {"doubleContraWrong", rejected}});
}

// Reverse block storage while preserving canonical block IDs and every
// body-local reference to them. Merely reversing the vector is malformed MIR.
void reverseBlocks(MirBody &body) {
  const auto remap = [&](MirBlockId &id) {
    if (id)
      id = body.blocks.size() + 1 - id;
  };
  std::reverse(body.blocks.begin(), body.blocks.end());
  remap(body.entry);
  for (MirBlock &block : body.blocks) {
    remap(block.id);
    remap(block.terminator.target);
    remap(block.terminator.elseTarget);
    for (MirSwitchTarget &target : block.terminator.switchTargets)
      remap(target.target);
  }
  for (MirFailureRecord &record : body.failureRecords) {
    remap(record.producerBlock);
    remap(record.parameterBlock);
  }
  for (MirValue &value : body.values)
    remap(value.definitionBlock);
  for (auto &uses : body.valueUses)
    for (MirValueUse &use : uses) {
      remap(use.block);
      remap(use.edgeTarget);
    }
  for (MirRangeIteration &range : body.rangeIterations) {
    remap(range.conditionEntryBlock);
    remap(range.conditionBlock);
    remap(range.bodyBlock);
    remap(range.incrementBlock);
    remap(range.cleanupBlock);
    remap(range.exitBlock);
  }
  for (MirScopeEnd &end : body.scopeEnds.ends)
    remap(end.point.block);
  if (body.sourceDebug.tables) {
    for (auto &end : body.sourceDebug.tables->localEnds)
      remap(end.point.block);
    for (auto &event : body.sourceDebug.tables->valueEvents)
      remap(event.point.block);
  }
  for (const MirBlock &block : body.blocks)
    if (body.findBlock(block.id) != &block)
      throw std::runtime_error("noncanonical reordered block");
}

// Deferred receiver classification follows MIR definitions, including when
// split argument blocks are stored in a different physical order.
GTI_UNIT_TEST(region_check_method_receiver_blocks) {
  const std::string source =
      R"(class View<lifetime a> { public: int&<a> n; View(int&<a> n) : n(n) {} };

class Item {
public:
  mut int n = 1;
  Item() = default;
  void add(int v) mut { this.n += v; }
  void addView(View<_> v) mut { this.n += v.n; }
};
int touch(mut Item& x) { x.n = 3; return 1; }
View<_> observe(Item& x, int choice) { return View(x.n); }
void split(mut Item& x, bool b) { x.add(b ? touch(x) : 1); }
void retained(mut Item& x, bool b) { x.addView(observe(x, b ? 1 : 2)); }
int main() { return 0; }
)";
  const auto reverse = [](const HirProgram &hir, MirProgram &mir) {
    for (const auto *name : {"split", "retained"}) {
      MirBody &body = bodyOf(hir, mir, name);
      reverseBlocks(body);
    }
  };
  return check("split receiver", source,
               {{"split", accepted}, {"retained", rejected}}, {}, {}, true) +
         check("reordered split receiver", source,
               {{"split", accepted}, {"retained", rejected}}, reverse, {},
               true);
}

// A call-result borrow marked reserved must be activated before its retained
// reference is used. The generator must notice a missing activation itself.
GTI_UNIT_TEST(region_check_unstarted_reserved_borrow) {
  const std::string source = R"(
class Grid {
public:
  mut int values[2] = {0, 0};
  Grid() = default;
  mut int& cell(int i) mut { return this.values[i]; }
};
int reserved() { mut Grid g{}; g.cell(0) = 3; return g.cell(0); }
int main() { return reserved(); }
)";
  const auto prepare = [](bool reserved) -> Edit {
    return [reserved](const HirProgram &hir, MirProgram &mir) {
      MirBody &body = bodyOf(hir, mir, "reserved");
      MirInstruction *call = nullptr;
      for (MirBlock &block : body.blocks)
        for (MirInstruction &instruction : block.instructions)
          if (!call && instruction.kind == MirInstructionKind::Call &&
              instruction.loan && instruction.receiver &&
              instruction.receiver->kind == MirOperandKind::Value)
            call = &instruction;
      if (!call)
        throw std::runtime_error("no reference-producing call");
      MirInstruction *input = nullptr;
      for (MirBlock &block : body.blocks)
        for (MirInstruction &instruction : block.instructions)
          if (instruction.result == call->receiver->value)
            input = &instruction;
      if (!input || input->kind != MirInstructionKind::CallInput ||
          input->operands.size() != 1)
        throw std::runtime_error("no prepared receiver");
      call->receiver = input->operands.front();
      input->tombstone = true;
      for (MirLoan &loan : body.loans)
        if (loan.id == *call->loan) {
          loan.twoPhase = reserved;
          if (reserved)
            startsNowhere(body, {.kind = MirInstructionKind::ActivateBorrow,
                                 .loan = loan.id});
          return;
        }
      throw std::runtime_error("no returned loan");
    };
  };
  return check("ordinary result borrow", source, {{"reserved", accepted}},
               prepare(false)) +
         check("missing activation", source,
               {{"reserved", unsupported, "used and never starts"}},
               prepare(true));
}

// The destination slot decides the access of a newly formed reference. A
// weaker operand request can still supply a writable slot from writable data.
GTI_UNIT_TEST(region_check_reference_slot_access) {
  const std::string source = R"(
int slot(mut int& x) { mut int& y = x; y = 2; return x; }
int main() { mut int x = 0; return slot(x); }
)";
  return check("reference slot", source, {{"slot", accepted}}) +
         check("weaker operand request", source, {{"slot", accepted}},
               [](const HirProgram &hir, MirProgram &mir) {
                 MirBody &body = bodyOf(hir, mir, "slot");
                 for (MirBlock &block : body.blocks)
                   for (MirInstruction &instruction : block.instructions)
                     if (instruction.kind == MirInstructionKind::Borrow &&
                         instruction.operands.size() == 1 &&
                         instruction.operands.front().kind ==
                             MirOperandKind::Loan) {
                       MirOperand &operand = instruction.operands.front();
                       const MirLoan *source = body.findLoan(operand.loan);
                       if (!source || !source->entry || !source->source)
                         continue;
                       operand.kind = MirOperandKind::BorrowRead;
                       operand.place = source->source;
                       operand.loan = 0;
                       return;
                     }
                 throw std::runtime_error("no parameter reborrow");
               });
}

// A split argument preserves receiver loans and reservations regardless of
// canonical block numbering. Stored receiver paths retain their early loan.
GTI_UNIT_TEST(region_check_split_receiver_reservations) {
  const std::string source = R"(class Item {
public:
 mut int n = 1;
 Item() = default;
 void operator+=(int v) mut { this.n += v; }
 void addFrom(mut int& other, int v) mut { this.n += other + v; other += 1; }
};
class Hold<lifetime a> { public: mut Item&<a> ref; Hold(mut Item&<a> ref) : ref(ref) {} };
int write(mut Hold& h) { h.ref.n = 4; return 1; }
void directSplit(mut Hold& h, bool b) { h.ref += b ? write(h) : 1; }
void directOther(mut Hold& h, mut Hold& other, bool b) { h.ref += b ? write(other) : 1; }
void argumentSplit(mut Item& x, mut int& other, bool b) { x.addFrom(other, b ? 1 : 2); }
void argumentAlias(mut Item& x, bool b) { x.addFrom(x.n, b ? 1 : 2); }
int main() { return 0; }
)";
  const std::vector<Expected> expected{{"directSplit", rejected},
                                       {"directOther", accepted},
                                       {"argumentSplit", accepted},
                                       {"argumentAlias", rejected}};
  return check("split reservations", source, expected, {}, {}, true) +
         check(
             "renumbered split reservations", source, expected,
             [](const HirProgram &hir, MirProgram &mir) {
               for (const auto *name : {"directSplit", "directOther",
                                        "argumentSplit", "argumentAlias"})
                 reverseBlocks(bodyOf(hir, mir, name));
             },
             {}, true);
}

// The index evaluates before operator[] returns, the compound RHS after it.
GTI_UNIT_TEST(region_check_index_reservation_end) {
  const std::string source = R"(class Row {
  mut int cells[2] = {};
public:
  Row() = default;
  mut int& operator[](uint64_t i) mut { return this.cells[i]; }
};
class Table {
  mut Row rows[2] = {};
public:
  Table() {}
  mut Row& operator[](uint64_t i) mut { return this.rows[i]; }
  mut Row& get() mut { return this.rows[0]; }
};
uint64_t change(mut Table& t) { t.get()[0u64] = 1; return 0u64; }
void nested(mut Table& t) { t[uint64_t(0)][uint64_t(1)] += 4; }
void loop(mut Table& t) { for (mut int i = 0; i < 3; i += 1) { t.get()[uint64_t(0)] += 3; } }
void conflict(mut Table& t, bool b) { t.get()[b ? change(t) : 0u64] += 3; }
void otherArm(mut Table& t, bool b) { for (mut int i = 0; i < 2; i += 1) { t.get()[b ? 0u64 : change(t)] += 3; } }
void inner(mut Table& t, mut Table& u) { t.get()[uint64_t(u.get()[0u64] += int(change(t)))] += 3; }
void separate(mut Table& t, mut Table& u) { t.get()[uint64_t(u.get()[0u64] += 1)] += 3; }
int main() { return 0; }
)";
  const std::vector<Expected> expected{{"nested", accepted},
                                       {"loop", accepted},
                                       {"conflict", rejected, "conflicts"},
                                       {"otherArm", rejected, "conflicts"},
                                       {"inner", rejected, "conflicts"},
                                       {"separate", accepted}};
  return check("index reservation", source, expected, {}, {}, true) +
         check(
             "renumbered index reservation", source, expected,
             [](const HirProgram &hir, MirProgram &mir) {
               for (const auto *name : {"nested", "loop", "conflict",
                                        "otherArm", "inner", "separate"})
                 reverseBlocks(bodyOf(hir, mir, name));
             },
             {}, true);
}

// A returned callable binds its own input lifetimes, while a static or
// generic outside slot keeps the declared invocation restriction.
GTI_UNIT_TEST(region_check_returned_callable_signatures) {
  return check("returned callable signatures", R"(import std.functional;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int readInt(int& n) { return n; }
int read(V<_> v) { return v.n; }
int fixed(V<static> v) { return v.n; }
std::function_ptr<int(int&)> pick() { std::function_ptr<int(int&)> f{readInt}; return f; }
std::function_ptr<int(V<_>)> pickView() { std::function_ptr<int(V<_>)> f{read}; return f; }
std::function_ptr<int(V<static>)> pickStatic() { std::function_ptr<int(V<static>)> f{fixed}; return f; }
std::function_ptr<int(X)> specific<X>(std::function_ptr<int(X)> f, X value) { return f; }
int shortCalls() { auto f = pickView(); { int n = 1; int a = f(V(n)); } int m = 2; return f(V(m)); }
int staticReject() { int n = 1; return pickStatic()(V(n)); }
int narrowReject() { std::function_ptr<int(V<_>)> f{read}; int outer = 1; auto next = specific(f,V(outer)); { int inner = 2; int a = next(V(inner)); } return next(V(outer)); }
int main() { return 0; }
)",
               {{"pick", accepted},
                {"pickView", accepted},
                {"pickStatic", accepted},
                {"shortCalls", accepted},
                {"staticReject", rejected},
                {"narrowReject", rejected}});
}

// Binding the callable's invocation slots does not extend an ordinary
// reference to the object that holds the callable.
GTI_UNIT_TEST(region_check_returned_callable_capture) {
  return check("returned callable capture", R"(import std.functional;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int read(V<_> v) { return v.n; }
class Borrowed<lifetime a, X> { public: X&<a> f; Borrowed(X&<a> f) : f(f) {} };
Borrowed<_, std::function_ptr<int(V<_>)>> escapingRef() {
 std::function_ptr<int(V<_>)> local{read};
 return Borrowed<_, std::function_ptr<int(V<_>)>>(local);
}
Borrowed<a, std::function_ptr<int(V<_>)>> kept<lifetime a>(std::function_ptr<int(V<_>)>&<a> f) {
 return Borrowed<a, std::function_ptr<int(V<_>)>>(f);
}
int main() { return 0; }
)",
               {{"escapingRef", rejected}, {"kept", accepted}}, {}, {}, true);
}

// Written bounds on generic callable slots apply after their rank is decided.
GTI_UNIT_TEST(region_check_callable_declared_bound) {
  return check("a generic callable's declared bound", R"(
import std.functional;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int read(V<_> v) { return v.n; }
std::function_ptr<int(X)> specific<X>(std::function_ptr<int(X)> f, X x) { return f; }
void given<F>(F f) requires outlives<F, static> {}
void narrowed() {
 int k = 1;
 std::function_ptr<int(V<_>)> f{read};
 auto narrow = specific(f, V(k));
 given(narrow);
}
void given_in_place<F>(mut F& f) requires outlives<F, static> {}
void bad<lifetime a>(mut std::function_ptr<int(V<a>)>& f) { given_in_place(f); }
void good() { std::function_ptr<int(V<_>)> f{read}; given(f); }
int main() { return 0; }
)",
               // A pointer for a short lifetime serves for `static`, except
               // behind a `mut` reference. Rust agrees on both.
               {{"narrowed", accepted}, {"bad", rejected}, {"good", accepted}});
}

// Erasure retains separate callable places and distinguishes callable-only
// parameters from parameters whose value the object also stores.
GTI_UNIT_TEST(region_check_callable_slot_contracts) {
  return askTypes(
      R"(
import std.functional;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
class Mixed<X> {
public:
 std::function_ptr<int(X)> f; X value;
 Mixed(std::function_ptr<int(X)> f, X value) : f(f), value(value) {}
};
class Sig<R(Args...)> {
public:
 std::function_ptr<R(Args...)> f;
 Sig(std::function_ptr<R(Args...)> f) : f(f) {}
};
void repeated(Sig<int&(int&)> f) {}
void factory(std::function_ptr<int&()> f) {}
void material(Mixed<V<_>> f) {}
int main() { return 0; }
)",
      [](regions::TypeTable &types, const Named &named) {
        int failures = 0;
        const SemanticType &repeated = named("repeated").parameterTypes.front();
        const auto members =
            types.members({.type = repeated, .regions = {11, 17}});
        bool found = false;
        for (const auto &[member, value] : members) {
          if (value.regions.empty())
            continue;
          found = true;
          if (value.regions != std::vector<regions::Region>{11, 17}) {
            ++failures;
            std::cerr << "projected member slots:";
            for (auto r : value.regions)
              std::cerr << " " << r;
            std::cerr << "\n";
          }
        }
        failures += !found;
        const SemanticType &factory = named("factory").parameterTypes.front();
        const auto *shape = types.callable(factory.arguments.front());
        failures +=
            !shape || !shape->result || shape->result->regions.size() != 1;
        if (shape && shape->result && shape->result->regions.size() == 1) {
          const auto region = shape->result->regions.front();
          failures +=
              region == regions::staticRegion || region == regions::boundRegion;
          failures += shape->unwritten.size() != 1 ||
                      shape->input != std::vector<bool>{false};
        }
        const auto &layout =
            types.layout(named("material").parameterTypes.front());
        failures += layout.kinds !=
                    std::vector<regions::SlotKind>{regions::SlotKind::Value};
        if (failures)
          std::cerr << "callable member places, unsupplied result or material "
                       "slot lost its contract\n";
        return failures;
      });
}

// A row for a generic callable slot must not be reused for an otherwise
// identical signature whose slot requires a fixed outside lifetime.
GTI_UNIT_TEST(region_check_callable_row_rank_identity) {
  regions::SignatureShape outside;
  outside.parameters.push_back({.type = SemanticType::Int32, .regions = {1}});
  outside.unwritten = {true};
  outside.input = {true};
  auto generic = outside;
  generic.generic = {1};
  if (regions::numbering(outside) == regions::numbering(generic)) {
    std::cerr
        << "callable rank requirements collide in persisted row identity\n";
    return 1;
  }
  return 0;
}

// A doubted erased model supplies no body proof;
// uncertainty must neither invent a rejection nor hide an unrelated conflict.
GTI_UNIT_TEST(region_check_erasure_doubt_preserves_independent_errors) {
  const std::string prefix = R"(
import std.functional;
import std.string;
import std.vector;
extern "C" { void free(void* p); }
using List = std::vector<std::string_view>;
int main() {
  mut std::move_only_function<void(mut List&, mut List&) mut> exchange{
    [](mut List& a, mut List& b) {
      a.swap(b); unsafe { free(nullptr); }
    }};
)";
  const auto source = [&](bool shortOwner, bool independent) {
    std::string text = prefix;
    if (!shortOwner)
      text += "  std::string owner{\"text\"};\n";
    text += "  mut List out{};\n  {\n";
    if (shortOwner)
      text += "    std::string owner{\"text\"};\n";
    text += R"(
    mut List in{};
    in.push_back(owner.view());
    exchange(out,in);
  }
)";
    if (independent)
      text += R"(
  mut int unrelated = 1;
  int& held = unrelated;
  unrelated = 2;
  int observed = held;
)";
    text += "  return out[0u64] == \"text\" ? 0 : 1;\n}\n";
    return text;
  };
  // pastRefusals=true uses the existing narrowly scoped old-checker overlook
  // list so invalid source still reaches inspection. No program is executed.
  int failures =
      check("valid erased swap", source(false, false),
            {{"main", accepted}, {"mut_move_function_model::invoke", accepted}},
            {}, {}, true);
  failures += check("invalid erased swap", source(true, false),
                    {{"main", rejected, "the end of its value"},
                     {"mut_move_function_model::invoke", accepted}},
                    {}, {}, true);
  failures +=
      check("independent conflict beside an erased swap", source(false, true),
            {{"main", rejected, "an assignment"},
             {"mut_move_function_model::invoke", accepted}},
            {}, {}, true);
  return failures;
}

// Omitted callees must seed doubt propagation
// again when removing their provisional receiver tie withdraws a rejection.
GTI_UNIT_TEST(region_check_omitted_receiver_tie_reaches_grandcaller) {
  const std::string source = R"(
import std.functional;
import std.string;
import std.vector;
extern "C" { void free(void* p); }
using List=std::vector<std::string_view>;
int forward(int& marker) {
  mut std::move_only_function<void(mut List&,mut List&) mut> exchange{
    [](mut List& a,mut List& b) { a.swap(b); unsafe { free(nullptr); } }};
  std::string owner{"text"};
  mut List out{};
  { mut List in{}; in.push_back(owner.view()); exchange(out,in); }
  return out[0u64]=="text" ? 0 : 1;
}
int grandcaller(int& marker) { return forward(marker); }
int recursive(int& marker, bool repeat) {
  if (repeat) { return recursive(marker, false); }
  return forward(marker);
}
int main() { int n = 1; return grandcaller(n)+recursive(n, true); }
)";
  int failures = 0;
  // Test both absent evidence and an explicitly undetermined stored row.
  for (const bool stored : {false, true}) {
    unsigned omitted = 0;
    const Edit omit = [&](const HirProgram &hir, MirProgram &mir) {
      std::set<HirFunctionInstanceId> targets;
      for (const auto &function : hir.functionInstances()) {
        if (!function.source || function.source->name().lexeme != "forward")
          continue;
        const auto *body = mir.findFunctionInstance(function.id);
        if (!body)
          continue;
        for (const auto &block : body->body.blocks)
          for (const auto &instruction : block.instructions) {
            if (instruction.kind != MirInstructionKind::Call ||
                !instruction.functionTarget)
              continue;
            const auto *callee =
                mir.findFunctionInstance(*instruction.functionTarget);
            if (!callee || !callee->owner)
              continue;
            for (const auto &owner : hir.classInstances())
              if (owner.id == *callee->owner && owner.source &&
                  owner.source->name().lexeme == "move_only_function")
                targets.insert(callee->id);
          }
      }
      for (const auto id : targets) {
        auto *callee =
            const_cast<MirFunctionInstance *>(mir.findFunctionInstance(id));
        callee->body.blocks.clear();
        callee->definitionKind = MirDefinitionKind::Declaration;
        // Do not fabricate an accepted empty contract. Undetermined means
        // the body is unproved even when a row object exists.
        if (stored)
          mir.recordRegionRelations({MirBodyKind::Function, id},
                                    RegionRelations{});
        ++omitted;
      }
    };
    failures += check(stored ? "undetermined callee row reaches grandcaller"
                             : "omitted callee reaches grandcaller",
                      source,
                      {{"forward", unsupported},
                       {"grandcaller", unsupported},
                       {"recursive", unsupported},
                       {"main", unsupported}},
                      omit, {}, true);
    if (omitted != 1) {
      ++failures;
      std::cerr << "expected one actual erased invocation target, got "
                << omitted << '\n';
    }
  }
  return failures;
}

// `link` ties the object's callable to what the call is given, and nobody knows
// what it needs without its body. So the error in `forward` is not certain, and
// a caller of `forward` cannot be accepted, either.
GTI_UNIT_TEST(region_check_omitted_callee_withdraws_its_error) {
  const std::string source = R"(
import std.functional;
import std.string;
using Show = std::function<void(std::string_view)>;
void show(std::string_view text) {}
class Chain<R(Args...)> {
  mut std::function<R(Args...)> first;
public:
  Chain(std::function<R(Args...)> first) : first(std::move(first)) {}
  void link(std::function<R(Args...)>& next, Args... args) mut {}
};
int forward(int& marker) {
  mut Chain<void(std::string_view)> chain{Show(show)};
  {
    std::string text{"text"};
    Show next{show};
    chain.link(next, text.view());
  }
  Show last{show};
  chain.link(last, "b");
  return marker;
}
int grandcaller(int& marker) { return forward(marker); }
int main() { int k = 0; return grandcaller(k); }
)";
  unsigned omitted = 0;
  const Edit omit = [&](const HirProgram &hir, MirProgram &mir) {
    for (const auto &function : hir.functionInstances()) {
      if (!function.source || function.source->name().lexeme != "link")
        continue;
      auto *callee = const_cast<MirFunctionInstance *>(
          mir.findFunctionInstance(function.id));
      callee->body.blocks.clear();
      callee->definitionKind = MirDefinitionKind::Declaration;
      ++omitted;
    }
  };
  const int failures = check("with the callee", source,
                             {{"forward", rejected, "the end of its value"},
                              {"grandcaller", accepted}},
                             {}, {}, true) +
                       check("without the callee", source,
                             {{"forward", unsupported},
                              {"grandcaller", unsupported},
                              {"main", unsupported}},
                             omit, {}, true);
  return failures + (omitted == 1 ? 0 : 1);
}

// Uncertain callable ties cannot erase written caller bounds or material
// retention.
GTI_UNIT_TEST(
    region_check_erasure_doubt_preserves_written_and_material_errors) {
  const std::string declarations = R"(
import std.functional;
import std.string;
import std.vector;
extern "C" { void free(void* p); }
class View<lifetime a> {
public:
  int&<a> value;
  View(int&<a> value) : value(value) {}
};
int count<T>(T value) { return 1; }
int both<T>(T first, T second) { return 1; }
using List = std::vector<std::string_view>;
int global = 1;
)";
  const std::string uncertain = R"(
  std::function<void(mut List&, mut List&)> inner{
    [](mut List& a, mut List& b) {
      a.swap(b); unsafe { free(nullptr); }
    }};
  mut std::move_only_function<void(mut List&, mut List&) mut> exchange{
    [inner=std::move(inner)](mut List& a, mut List& b) { inner(a, b); }};
  std::string owner{"text"};
  mut List out{};
  {
    mut List in{};
    in.push_back(owner.view());
    exchange(out,in);
  }
  int observed = out[0u64] == "text" ? 0 : 1;
)";
  const auto source =
      [&](bool doubt) {
        const std::string before = doubt ? uncertain : "  int observed = 0;\n";
        return declarations + R"(
int named<lifetime a, lifetime b>(View<a> first, View<b> second) {
)" + before + R"(
  return observed + count<View<b>>(first);
}
int fixed<lifetime a>(View<a> first) {
)" + before + R"(
  return observed + count<View<static>>(first);
}
int repeated<lifetime a, lifetime b>(View<a> first, View<b> second) {
)" + before + R"(
  // Both arguments must meet the same written caller lifetime. Matching the
  // first one cannot make the independently named second argument valid.
  return observed + both<View<a>>(first,second);
}
int retained() {
)" + before + R"(
  mut List kept{};
  {
    std::string shortOwner{"short"};
    kept.push_back(shortOwner.view());
  }
  return observed + (kept[0u64] == "short" ? 0 : 1);
}
int main() {
  return named(View(global),View(global)) + fixed(View(global)) +
         repeated(View(global),View(global)) + retained();
}
)";
      };
  const std::vector<Expected> independent{
      {"named", rejected, "'a' must outlive 'b'"},
      {"fixed", rejected, "must outlive static"},
      {"repeated", rejected, "'b' must outlive 'a'"},
      {"retained", rejected, "the end of its value"}};
  auto alongside = independent;
  alongside.push_back({"mut_move_function_model::invoke", accepted});
  // Preserve the existing narrow old-checker overlook list. These cases are
  // inspection-only and must still reach the new checker with source anchors.
  return check("written and material errors without callable doubt",
               source(false), independent, {}, {}, true) +
         check("written and material errors beside uncertain callable ties",
               source(true), alongside, {}, {}, true);
}

// A shared payload has a callback signature with lifetimes chosen at each
// invocation. Both borrowing the payload and destroying it preserve that type.
GTI_UNIT_TEST(region_check_shared_callback_storage) {
  const std::string source = R"fixture(
import std.memory;
import std.functional;
struct Ctx {
  int& value;
  Ctx(int& x) : value(x) {}
};
using Callback = std::move_only_function<void(mut Ctx&)>;
void paint(std::shared_ptr<Callback>& cb, mut Ctx& ctx) {
  (*cb)(ctx);
}
int main() {
  int x = 1;
  mut Ctx ctx{x};
  auto cb = std::make_shared<Callback>([](mut Ctx& c) -> void {});
  paint(cb, ctx);
  return 0;
}
)fixture";
  return check("shared callback storage", source,
               {{"destroy_shared", accepted},
                {"shared_control::constructor", accepted},
                {"shared_ptr::__gti_operator_dereference", accepted}}) +
         check("no written type evidence", source,
               {{"destroy_shared", unsupported, "a pointer that hides"}},
               [](const HirProgram &hir, MirProgram &mir) {
                 for (auto &block : bodyOf(hir, mir, "destroy_shared").blocks)
                   for (auto &instruction : block.instructions)
                     if (instruction.functionTarget)
                       instruction.hirValue = 0;
               });
}

// Equal erasures do not equate T and U. A swapped pointer needs the caller
// to prove both directions; an unused type argument must add no requirement.
GTI_UNIT_TEST(region_check_forwarded_pointee_positions) {
  using Edges = std::set<std::pair<std::size_t, std::size_t>>;
  return check("explicit pointer type arguments", R"fixture(
import std.memory;
class V<lifetime a> {
public:
  int&<a> value;
  V(int&<a> value) : value(value) {}
};
unsafe B* recover<A,B>(void* raw) { return std::typed_address<B>(raw); }
unsafe T* same<T,U>(void* raw) { unsafe { return recover<U,T>(raw); } }
unsafe U* swapped<T,U>(void* raw) { unsafe { return recover<U,T>(raw); } }
int main() {
  unsafe {
    auto a = same<V<_>,V<_>>(nullptr);
    auto b = swapped<V<_>,V<_>>(nullptr);
  }
  return 0;
}
)fixture",
               {{"recover", accepted, {}, Edges{}},
                {"same", accepted, {}, Edges{}},
                {"swapped", accepted, {}, Edges{{0, 1}, {1, 0}}},
                {"main", unsupported, "a pointer that hides"}});
}

// The callback's bound slots stay with the same storage. The owner still
// determines the lifetime of the outer reference, including for mutation.
GTI_UNIT_TEST(region_check_raw_callback_owner) {
  return check("raw callback owner", R"fixture(
import std.memory;
import std.functional;
class V<lifetime a> {
public:
  int&<a> value;
  V(int&<a> value) : value(value) {}
};
using Callback = std::function_ptr<void(V<_>, V<_>)>;
Callback&<o> read_bound<lifetime o>(const Callback* address, Callback&<o> owner) {
  unsafe { return std::assume_ref(address, owner); }
}
mut Callback&<o> write_bound<lifetime o>(Callback* address, mut Callback&<o> owner) {
  unsafe { return std::assume_mut(address, owner); }
}
mut Callback&<a> wrong_owner<lifetime a, lifetime b>(Callback* address, mut Callback&<b> owner, int&<a> other) {
  unsafe { return std::assume_mut(address, owner); }
}
int main() { return 0; }
)fixture",
               {{"read_bound", accepted},
                {"write_bound", accepted},
                {"assume_ref", accepted},
                {"assume_mut", accepted},
                {"wrong_owner", rejected, "must outlive"}},
               {}, {}, true);
}

GTI_UNIT_TEST(region_check_structural_reflected_identity) {
  return check("structural reflected identity requires_8", R"(
// General requires: symbolic type identities preserve equality and outer distinctions.
//@ check-pass
import std.meta;
struct Cell<T> { public: Cell() = default; };
struct End { public: End() = default; };
constexpr bool identities<T>() {
  return std::meta::is_same<Cell<T>&, Cell<T>&>() &&
         !std::meta::is_same<Cell<T>&, End&>() &&
         !std::meta::is_same<Cell<T>&, Cell<T>>();
}
concept stable<T> = identities<T>();
int accepts<stable T>(T value) { return 1; }
int forward<T>(T value) { return accepts(value); }
constexpr bool equal<T, U>() { return std::meta::is_same<T, U>(); }
int main() {
  static_assert(equal<int, int>());
  static_assert(!equal<int, bool>());
  return forward(1) - 1;
}

)",
               {{"identities", accepted},
                {"is_same", accepted},
                {"accepts", accepted},
                {"forward", accepted},
                {"equal", accepted},
                {"main", accepted}},
               [](const HirProgram &hir, MirProgram &mir) {
                 const auto symbolic = [&](const auto &self,
                                           const SemanticType &type) -> bool {
                   if (type.kind == SemanticType::TypeParameter &&
                       type.genericParameterId)
                     return true;
                   return std::ranges::any_of(type.arguments,
                                              [&](const SemanticType &child) {
                                                return self(self, child);
                                              });
                 };
                 // `forward` also asks for its own `T`, which has no code.
                 std::size_t made = 0;
                 for (const auto &fn : hir.functionInstances()) {
                   if (!fn.source)
                     continue;
                   const auto *instance = mir.findFunctionInstance(fn.id);
                   if (!instance)
                     throw std::runtime_error("missing identity MIR instance");
                   made += fn.source->name().lexeme == "identities";
                   if (std::ranges::any_of(instance->typeArguments,
                                           [&](const SemanticType &type) {
                                             return symbolic(symbolic, type);
                                           }))
                     throw std::runtime_error("an open parameter has code");
                 }
                 if (made != 1)
                   throw std::runtime_error("identities was not judged");
               });
}

// What reflection gives can name `T` itself, which nothing makes concrete. An
// unknown type or a projection there still says that something went wrong.
GTI_UNIT_TEST(region_check_reflected_open_argument) {
  int failures = 0;
  unsigned seen = 0;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &,
                           const MirProgram &mir) {
    regions::TypeTable types(mir, schemes);
    const auto fails = [&](const SemanticType &type) {
      bool failed = false;
      types.setReport([&](std::string) { failed = true; });
      (void)types.layout(type);
      types.setReport({});
      return failed;
    };
    for (const auto &instance : mir.classInstances()) {
      if (!types.describes(instance.type) || instance.type.arguments.empty())
        continue;
      ++seen;
      SemanticType type = instance.type;
      type.arguments.front() = SemanticType::typeParameter(1);
      const bool open = fails(type);
      type.arguments.front().projectionConcept = 1;
      const bool projection = fails(type);
      type.arguments.front() = SemanticType::Unknown;
      const bool unknown = fails(type);
      if (open || !projection || !unknown) {
        ++failures;
        std::cerr << "reflected argument: open " << open << ", projection "
                  << projection << ", unknown " << unknown << '\n';
      }
    }
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const FrontendResult result =
      Frontend(options).analyze(std::filesystem::current_path() / "regions.gti",
                                R"(
import std.meta;
class Cell { public: int value; Cell(int value) : value(value) {} };
constexpr int count() {
  mut int n = 0;
  constexpr for (auto field : std::meta::fields_of<Cell>()) { n += 1; }
  return n;
}
int main() { static_assert(count() == 1); return 0; }
)",
                                {root / "prelude.gti"}, {}, {root});
  (void)result;
  return failures + (seen != 0 ? 0 : 1);
}

GTI_UNIT_TEST(region_check_structural_reflected_identity_controls) {
  const std::string source = R"(
import std.meta;
class Cell<T> { public: Cell() = default; };
class Queries { public: T echo<T>(T value) { return value; } };
int material<T>(T value) { return 1; }
T resultOnly<std::default_initializable T>() { return T(); }
int localOnly<std::default_initializable T>() { T value = T(); return 1; }
class Material<T> { public: T value; Material(T value):value(value){} int observe() { return 1; } };
int main() {
  Material<int> object{0};
  int used = resultOnly<int>() + localOnly<int>() + object.observe();
  static_assert(std::meta::is_same<Cell<std::meta::return_type<Queries, 0>>&,
                                  Cell<std::meta::parameter_type<Queries, 0, 0>>&>());
  return material<int>(0) - 1;
}
)";
  int failures = check("nested reflected identity", source,
                       {{"is_same", accepted},
                        {"material", accepted},
                        {"resultOnly", accepted},
                        {"Material::observe", accepted},
                        {"localOnly", accepted},
                        {"main", accepted}});
  enum class Damage {
    Unknown,
    MissingIdentity,
    Projection,
    MissingNominal,
    ForeignClass,
    ForeignEnum,
    ExtraArgument,
    Callable,
    NestedCallable,
    NestedPack,
    Material,
    MaterialResult,
    MaterialReceiver,
    MaterialLocal
  };
  const auto damage = [](Damage kind) -> Edit {
    return [=](const HirProgram &hir, MirProgram &mir) {
      std::optional<SemanticType> original;
      std::vector<MirFunctionInstance *> identities;
      MirFunctionInstance *material = nullptr;
      MirFunctionInstance *resultOnly = nullptr, *receiver = nullptr,
                          *localOnly = nullptr;
      for (const auto &fn : hir.functionInstances()) {
        if (!fn.source)
          continue;
        auto *instance =
            const_cast<MirFunctionInstance *>(mir.findFunctionInstance(fn.id));
        if (!instance)
          continue;
        if (fn.source->name().lexeme == "is_same") {
          if (instance->typeArguments.empty())
            throw std::runtime_error("missing reflected type argument");
          original = instance->typeArguments.front();
          identities.push_back(instance);
        }
        if (fn.source->name().lexeme == "material")
          material = instance;
        if (fn.source->name().lexeme == "resultOnly")
          resultOnly = instance;
        if (fn.source->name().lexeme == "observe")
          receiver = instance;
        if (fn.source->name().lexeme == "localOnly")
          localOnly = instance;
      }
      if (!original || identities.empty() ||
          original->kind != SemanticType::Reference ||
          original->arguments.size() != 1 ||
          original->arguments.front().kind != SemanticType::Class ||
          original->arguments.front().arguments.size() != 1 ||
          original->arguments.front().arguments.front().kind !=
              SemanticType::TypeParameter ||
          !original->arguments.front().arguments.front().genericParameterId)
        throw std::runtime_error("missing actual nested symbolic identity");
      SemanticType changed = *original;
      auto &cell = changed.arguments.front();
      auto &symbol = cell.arguments.front();
      switch (kind) {
      case Damage::Unknown:
        symbol = SemanticType::Unknown;
        break;
      case Damage::MissingIdentity:
        symbol.genericParameterId = 0;
        break;
      case Damage::Projection:
        symbol.projectionConcept = 1;
        break;
      case Damage::MissingNominal:
        cell.classId = 0;
        break;
      case Damage::ForeignClass:
        cell.classId = static_cast<ClassId>(-1);
        break;
      case Damage::ForeignEnum:
        cell = SemanticType::Enum;
        cell.enumId = static_cast<EnumId>(-1);
        break;
      case Damage::ExtraArgument:
        changed.arguments.push_back(cell);
        break;
      case Damage::Callable:
        changed = SemanticType::functionSignature(symbol, {symbol});
        break;
      case Damage::NestedCallable: {
        const auto originalSymbol = symbol;
        symbol =
            SemanticType::functionSignature(originalSymbol, {originalSymbol});
        break;
      }
      case Damage::NestedPack: {
        const auto originalSymbol = symbol;
        symbol = SemanticType::concreteTypePack(
            originalSymbol.genericParameterId, {originalSymbol});
        break;
      }
      case Damage::MaterialResult:
        if (!resultOnly || resultOnly->typeArguments.size() != 1)
          throw std::runtime_error("missing material result control");
        resultOnly->typeArguments.front() = changed;
        resultOnly->returnType = changed;
        resultOnly->body.returnType = changed;
        return;
      case Damage::MaterialReceiver: {
        if (!receiver || !receiver->owner)
          throw std::runtime_error("missing material receiver control");
        auto *owner = const_cast<MirClassInstance *>(
            mir.findClassInstance(*receiver->owner));
        if (!owner || owner->type.arguments.size() != 1)
          throw std::runtime_error("missing concrete receiver type");
        owner->type.arguments.front() = changed;
        return;
      }
      case Damage::MaterialLocal: {
        if (!localOnly || localOnly->typeArguments.size() != 1)
          throw std::runtime_error("missing body-local control");
        localOnly->typeArguments.front() = changed;
        bool sawValue = false;
        for (auto &value : localOnly->body.values)
          if (value.info.type == SemanticType::Int32) {
            value.info.type = changed;
            sawValue = true;
          }
        if (!sawValue)
          throw std::runtime_error("missing body-local material value");
        return;
      }
      case Damage::Material:
        if (!material || material->typeArguments.size() != 1 ||
            material->parameterTypes.size() != 1)
          throw std::runtime_error("missing material control");
        material->typeArguments.front() = changed;
        material->parameterTypes.front() = changed;
        return;
      }
      for (auto *instance : identities)
        instance->typeArguments.front() = changed;
    };
  };
  for (Damage kind :
       {Damage::Unknown, Damage::MissingIdentity, Damage::Projection,
        Damage::MissingNominal, Damage::ForeignClass, Damage::ForeignEnum,
        Damage::ExtraArgument, Damage::Callable, Damage::NestedCallable,
        Damage::NestedPack})
    failures += check("unproved nested identity", source,
                      {{"is_same", unsupported}}, damage(kind));
  failures += check("symbolic material still requires layout", source,
                    {{"material", unsupported}}, damage(Damage::Material));
  failures +=
      check("material result retains concrete proof", source,
            {{"resultOnly", unsupported}}, damage(Damage::MaterialResult));
  failures += check("material receiver retains concrete proof", source,
                    {{"Material::observe", unsupported}},
                    damage(Damage::MaterialReceiver));
  failures += check(
      "body-local material retains concrete proof", source,
      {{"localOnly", unsupported, "a type the compiler did not make concrete"}},
      damage(Damage::MaterialLocal));
  failures +=
      check("reflection cannot hide an ordinary conflict", source + R"(
int conflict() { mut int value = 0; int& kept = value; value = 1; return kept; }
)",
            {{"is_same", accepted}, {"conflict", rejected}}, {}, {}, true);
  return failures;
}

GTI_UNIT_TEST(region_check_nonmaterial_nominal_identity_controls) {
  class Changed : public RegionSchemeProvider {
  public:
    Changed(RegionSchemeProvider &from, RegionScheme row) : from(from) {
      changed.emplace(row.owner.id, std::move(row));
    }
    PersistentInstanceIdentities
    instanceIdentities(const HirProgram &program) const override {
      return from.instanceIdentities(program);
    }
    const RegionScheme &regionScheme(const SchemeOwner &owner) override {
      const auto found = changed.find(owner.id);
      return owner.kind == SchemeOwner::Kind::Class && found != changed.end()
                 ? found->second
                 : from.regionScheme(owner);
    }
    RegionTypes
    substituteRegionTypes(const std::vector<RegionType> &types,
                          const RegionSubstitution &substitution,
                          const std::unordered_set<SchemeRegion> &repeated,
                          const RegionSource &fresh) override {
      return from.substituteRegionTypes(types, substitution, repeated, fresh);
    }
    RegionTypes freshRegionType(const SemanticType &type,
                                const RegionSource &fresh) override {
      return from.freshRegionType(type, fresh);
    }
    RegionTypes instanceRegionType(const SemanticType &type,
                                   const RegionSource &fresh) override {
      return from.instanceRegionType(type, fresh);
    }
    const RegionScheme &lambdaScheme(const SemanticType &type) override {
      return from.lambdaScheme(type);
    }
    WrittenLocal writtenLocalType(const SchemeOwner &body,
                                  const VariableDecl &local,
                                  const RegionSource &fresh) override {
      return from.writtenLocalType(body, local, fresh);
    }
    WrittenRegions writtenRegions(const SchemeOwner &body,
                                  const Expr &expression,
                                  const RegionSource &fresh) override {
      return from.writtenRegions(body, expression, fresh);
    }

    std::vector<SchemeOwner>
    intrinsicDeclarations(IntrinsicKind kind) override {
      return from.intrinsicDeclarations(kind);
    }

    std::vector<const Stmt *> declarations() override {
      return from.declarations();
    }

    std::map<std::size_t, RegionScheme> changed;

  private:
    RegionSchemeProvider &from;
  };

  int failures = 0;
  std::size_t seen = 0;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    for (const auto &fn : hir.functionInstances()) {
      if (!fn.source || fn.source->name().lexeme != "tag")
        continue;
      const auto *instance = mir.findFunctionInstance(fn.id);
      if (!instance || instance->typeArguments.size() != 1)
        throw std::runtime_error("missing nonmaterial instance");
      const auto &argument = instance->typeArguments.front();
      if (argument.kind != SemanticType::Reference ||
          argument.arguments.size() != 1)
        throw std::runtime_error("missing nominal reference identity");
      const auto &nominalType = argument.arguments.front();
      if (nominalType.kind != SemanticType::Class ||
          nominalType.arguments.size() != 2 ||
          nominalType.arguments.front().kind != SemanticType::TypeParameter ||
          !nominalType.arguments.front().genericParameterId)
        throw std::runtime_error("nonmaterial control became concrete");
      ++seen;
      const auto row =
          schemes.regionScheme({SchemeOwner::Kind::Class, nominalType.classId});
      if (!row.receiver || row.receiver->arguments.size() != 2 ||
          row.receiver->erased.arguments.size() != 2 ||
          row.receiver->regions.size() != 2 || row.typeParameters.size() != 2)
        throw std::runtime_error("missing canonical nominal slots");
      const auto probe = [&](RegionSchemeProvider &provider, bool accepted) {
        regions::TypeTable types(mir, provider);
        bool unsupported = false;
        types.setReport([&](const std::string &) { unsupported = true; });
        const auto *shape = types.signature(
            {SchemeOwner::Kind::Function, instance->declaration},
            MirBodyKind::Function, instance->id, nullptr,
            instance->typeArguments, instance->parameterTypes,
            &instance->returnType);
        if ((shape && !unsupported) != accepted) {
          ++failures;
          std::cerr << "nonmaterial nominal identity: wrong proof outcome\n";
        }
      };
      probe(schemes, true);
      for (int mutation = 0; mutation != 6; ++mutation) {
        Changed provider(schemes, row);
        auto &damaged = provider.changed.at(row.owner.id);
        auto &receiver = *damaged.receiver;
        switch (mutation) {
        case 0: // Repeated type pattern cannot describe two distinct actuals.
          receiver.arguments[1] = receiver.arguments[0];
          receiver.erased.arguments[1] = receiver.erased.arguments[0];
          break;
        case 1: // A static specialization cannot absorb a fresh own slot.
          receiver.regions[0] = staticSchemeRegion;
          break;
        case 2: // Repeated specialization slot cannot silently equate fresh
                // slots.
          receiver.regions[1] = receiver.regions[0];
          break;
        case 3: // Signature-only nominal carriers need callable proof.
          damaged.typeParameters[0].signature = true;
          damaged.typeParameters[0].held = false;
          damaged.typeParameters[0].variance = RegionVariance::Covariant;
          break;
        case 4:
          receiver.erased.valueArguments.push_back(CompileTimeValue::uint64(1));
          break;
        case 5:
          receiver.arguments[1].packExpansion = true;
          break;
        }
        probe(provider, false);
      }
      probe(schemes, true);
    }
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "nonmaterial_identity.gti", R"(
import std.meta;
class Queries { public: T echo<T>(T value) { return value; } };
class Pair<T,U> {
public:
  int& first;
  int& second;
  Pair(int& first, int& second): first(first), second(second) {}
};
int tag<T>() { return 1; }
int main() { return tag<Pair<std::meta::return_type<Queries, 0>, int>&>(); }
)",
      {root / "prelude.gti"}, {}, {root});
  if (seen != 1 || !result.semanticValid) {
    ++failures;
    std::cerr << "missing symbolic ordinary tag instance\n";
  }
  return failures;
}

// Even a nonmaterial use cannot discard the rank proof of a nominal callable
// carrier.
GTI_UNIT_TEST(region_check_nonmaterial_signature_carrier) {
  return check("nominal callable identity still needs rank proof", R"(
import std.meta;
import std.functional;
class Queries { public: T echo<T>(T value) { return value; } };
struct Carrier<T> { std::function_ptr<int(T)> invoke; };
int tag<T>() { return 1; }
int main() { return tag<Carrier<std::meta::return_type<Queries, 0>>>(); }
)",
               {{"tag", unsupported}});
}

// An ambient read during invocation meets the already activated receiver.
// The same read while evaluating another argument still meets only reservation.
GTI_UNIT_TEST(region_check_global_invocation_after_activation) {
  return check("global invocation after activation", R"(
struct State {
  mut int n = 1;
  State() = default;
  int read() { return this.n; }
  int during() mut { return readGlobal(); }
  void set(int value) mut { this.n = value; }
};
mut State state{};
int readGlobal() { return state.n; }
int badReceiver() { return state.during(); }
int goodLocalReceiver() { mut State local{}; return local.during(); }
int goodNestedRead() { state.set(readGlobal()); return state.n; }
int goodSharedReceiver() { return state.read(); }
int badAlias() { mut State& alias = state; return alias.during(); }
int freeDuring(mut State& value) { return readGlobal(); }
int badArgument() { return freeDuring(state); }
class Reader {
public:
  Reader(mut State& value) { int observed = readGlobal(); }
};
int badConstructor() { Reader reader{state}; return 0; }
int main() { return goodLocalReceiver() + goodNestedRead() + goodSharedReceiver(); }
)",
               {{"badReceiver", rejected},
                {"badAlias", rejected},
                {"badArgument", rejected},
                {"badConstructor", rejected},
                {"goodLocalReceiver", accepted},
                {"goodNestedRead", accepted},
                {"goodSharedReceiver", accepted}},
               {}, {}, true);
}

// Parking is transport, not proof that the callee received the argument.
// The staged mutation removes only pass()'s final assignment. Parking and
// liveness remain, and this accepted case must then become unsupported.
GTI_UNIT_TEST(region_check_parked_arguments_require_consumption) {
  return check("parked arguments need a final relation", R"(
void put(mut int& value) { value = 2; }
int ordinary() { mut int value = 1; put(value); return value; }
int branch(bool first) {
  mut int value = 1;
  if (first) { put(value); } else { put(value); }
  return value;
}
class ReadOnDrop<lifetime a> {
  int&<a> value;
public:
  ReadOnDrop(int&<a> value) : value(value) {}
  ~ReadOnDrop() { int observed = this.value; }
};
int badCleanup() { mut int value = 1; ReadOnDrop<_> held{value}; put(value); return 0; }
int goodCleanup() { mut int value = 1; { ReadOnDrop<_> held{value}; } put(value); return value; }
class View<lifetime a> {
public:
  int&<a> value;
  View(int&<a> value) : value(value) {}
};
void replace(mut View<_>& out, View<_> next) { out = next; }
int goodFlowBack() {
  int first = 1; int second = 2; mut View<_> out{first};
  replace(out, View(second)); return out.value;
}
int badFlowBack() {
  int first = 1; mut View<_> out{first};
  { int second = 2; replace(out, View(second)); }
  return out.value;
}
int main() { return ordinary() + branch(true) + goodCleanup() + goodFlowBack(); }
)",
               {{"ordinary", accepted},
                {"branch", accepted},
                {"goodCleanup", accepted},
                {"badCleanup", rejected},
                {"goodFlowBack", accepted},
                {"badFlowBack", rejected}},
               {}, {}, true);
}

// SSA temporary receivers and references retained for a consuming object's
// destructor are input borrows. They must precede the invocation too.
GTI_UNIT_TEST(region_check_late_input_borrows_before_invocation) {
  return check("late input borrows precede invocation", R"(
struct State {
  mut int value = 1;
  State() = default;
  int during() mut { return readGlobal(); }
};
mut State state{};
int readGlobal() { return state.value; }
class Holder<lifetime a> {
  mut int&<a> value;
public:
  Holder(mut int&<a> value) : value(value) {}
  ~Holder() { this.value = 3; }
  int during() && { return readGlobal(); }
};
int temporaryReceiver() { return State().during(); }
int badConsumed() { return Holder(state.value).during(); }
int goodConsumed() { mut int local = 1; return Holder(local).during(); }
int main() { return temporaryReceiver() + goodConsumed(); }
)",
               {{"temporaryReceiver", accepted},
                {"badConsumed", rejected},
                {"goodConsumed", accepted}},
               {}, {}, true);
}

// InitializeBase keeps its prepared reference through construction.
GTI_UNIT_TEST(region_check_invocation_base_preparation) {
  return check("base constructor operand preparation", R"(
class Base { public: int e; Base(int& e, int n) : e(e + n) {} };
class Derived : public Base {
public:
  Derived(int& e, int n) : Base(e, n) {}
};
int main() { int value = 3; Derived base{value, 2}; return base.e; }
)",
               {{"main", accepted}}, {}, {}, true);
}

GTI_UNIT_TEST(region_check_unstaged_base_preparation) {
  return check("unstaged base operand remains uncovered", R"(
struct Shelf {
  mut int value = 3;
  Shelf() = default;
  int& get() { return this.value; }
  mut int& get() mut { return this.value; }
  int read() { return this.value; }
};
class Base { public: int e; Base(int& e, int n) : e(e + n) {} };
class Derived : public Base {
public:
  Derived(mut Shelf& shelf) : Base(shelf.get(), shelf.read()) {}
};
int main() { mut Shelf shelf{}; Derived base{shelf}; return base.e; }
)",
               {{"main", unsupported}}, {}, {}, true);
}

// Delaying an indexed result does not delay protection of the receiver
// while the accessor itself is executing.
GTI_UNIT_TEST(region_check_index_invocation_activation) {
  return check(
      "index invocation before result activation", R"(
struct State {
  mut int n = 1;
  State() = default;
  mut int& operator[](int i) mut { int observed = readGlobal(); return this.n; }
  int& operator[](int i) { return this.n; }
};
mut State state{};
int readGlobal() { return state.n; }
int badAccessor() { state[0] = 3; return state.n; }
int goodAccessor() { mut State local{}; local[0] = readGlobal(); return local.n; }
int main() { return goodAccessor(); }
)",
      {{"badAccessor", rejected, "a called body"}, {"goodAccessor", accepted}},
      {}, {}, true);
}

// A loop asks for its end while the iterator already has the range. That is
// fine only if the end keeps nothing, whatever its type names.
GTI_UNIT_TEST(region_check_end_that_keeps_the_range) {
  const std::string keeps = R"(
import std.vector;
struct End<lifetime a> { std::vector<int>&<a> all; End(std::vector<int>&<a> all) : all(all) {} };
class Walk<lifetime a> {
  mut std::vector<int>&<a> all; mut uint64_t at = 0u64;
public:
  Walk(mut std::vector<int>&<a> all) : all(all) {}
  bool operator!=(End<_>& end) { return this.at < end.all.size(); }
  void operator++() mut { this.all.clear(); this.at = this.at + 1u64; }
  mut int& operator*() mut { return this.all[this.at]; }
  int& operator*() { return this.all[this.at]; }
};
class Range {
  mut std::vector<int> all{};
public:
  Range() { this.all.push_back(1); }
  Walk<_> begin_mut() mut { return Walk<_>(this.all); }
  End<_> end() { return End<_>(this.all); }
};
int main() { mut Range r{}; for (mut auto& v : r) { v = 2; } return 0; }
)";
  const std::string empty = R"(
import std.list;
import std.vector;
struct View<lifetime a> { int&<a> value; View(int&<a> value) : value(value) {} };
int main() {
  mut std::list<std::vector<View<_>>> lists{};
  mut int found = 0;
  for (mut auto& item : lists) for (auto& view : item) found = view.value;
  return found;
}
)";
  return check("an end that keeps the range", keeps, {{"main", rejected}}) +
         check("an end that names a lifetime", empty, {{"main", accepted}});
}

// An object that nothing went into has whichever lifetime its use asks for,
// and what is stored in it later still has to outlive it.
GTI_UNIT_TEST(region_check_defaulted_object) {
  return check("an object made of nothing", R"(
import std.string;
import std.vector;
struct Bag<lifetime a> { mut std::vector<std::string_view<a>> items{}; Bag() = default; };
Bag<a> made<lifetime a>(std::string_view<a> text) { return Bag<a>(); }
uint64_t kept() {
  mut Bag<_> bag = Bag<_>();
  { std::string t{"a text that is long enough"}; bag.items.push_back(t.view()); }
  return bag.items[0u64].size();
}
int main() { return int(kept() + made("text").items.size()); }
)",
               {{"made", accepted}, {"kept", rejected}});
}

// A move that nothing says ends the duty to destroy leaves its variable with a
// destructor. For a task `std::move` says so, for anything else only the MIR.
// Changed: in `task` the moves are no `std::move`, in `object` the move has no
// lifecycle event. No program was found: in the two for tasks that get to the
// line (regions/body.cpp:2818), every other move of a task hands its duty on,
// and none for other classes had a move without the event.
GTI_UNIT_TEST(region_check_forged_moves) {
  const std::string source = R"(
import std.async;
import std.vector;
async void push(mut std::vector<int>& v) { await std::async::yield_now(); v.push_back(4); }
async int task() {
  mut std::vector<int> v{};
  auto pending = push(v);
  auto other = std::move(pending);
  await other;
  v.clear();
  return 0;
}
class Guard<lifetime a> {
  mut int&<a> value;
public:
  Guard(mut int&<a> value) : value(value) {}
  Guard(Guard& other) = delete;
  Guard(Guard&& other) = default;
  ~Guard() { this.value = 0; }
};
void take(Guard guard) {}
int object() {
  mut int value = 1;
  Guard guard{value};
  take(std::move(guard));
  value = 2;
  return value;
}
async int main() { return await task() + object() - 2; }
)";
  int tasks = 0, objects = 0;
  const auto moves = [](const HirProgram &hir, MirProgram &mir,
                        std::string_view name, const auto &change) {
    for (MirBlock &block : bodyOf(hir, mir, name).blocks)
      for (MirInstruction &one : block.instructions)
        if (!one.tombstone && one.intrinsic == IntrinsicKind::Move)
          change(one);
  };
  const int normal =
      check("real moves", source, {{"task", accepted}, {"object", accepted}});
  const int forged =
      check("forged moves", source,
            {{"task", rejected, "conflicts with a borrow"},
             {"object", rejected, "conflicts with a borrow"}},
            [&](const HirProgram &hir, MirProgram &mir) {
              // The other one takes the task for the `await`.
              moves(hir, mir, "task", [&](MirInstruction &one) {
                one.intrinsic = IntrinsicKind::None;
                ++tasks;
              });
              moves(hir, mir, "object", [&](MirInstruction &one) {
                objects += !one.lifecycle.empty();
                one.lifecycle.clear();
              });
            });
  return normal + forged + (tasks != 2) + (objects != 1);
}

// A task borrows what the call was given until it is awaited or destroyed, and
// a suspension lets everything else run.
GTI_UNIT_TEST(region_check_tasks) {
  return check("tasks", R"(
import std.async;
import std.functional;
import std.string;
import std.vector;
async int size(std::string& s) { await std::async::yield_now(); return int(s.size()); }
async int add(int& a, int& b) { await std::async::yield_now(); return a + b; }
async int& pick(int& a) { await std::async::yield_now(); return a; }
async void push(mut std::vector<int>& v) { await std::async::yield_now(); v.push_back(4); }
async std::string_view view(std::string& s) { await std::async::yield_now(); return s.view(); }
async void put(mut std::vector<std::string_view>& to, std::string_view s) { await std::async::yield_now(); to.push_back(s); }
std::task<int> relay(std::string& s) { return size(s); }
mut int count = 0;
void bump() { count = count + 1; }
async int length(std::string_view n) { await std::async::yield_now(); return int(n.size()); }
class Server {
  mut std::function<std::task<int>()> job;
public:
  Server(std::function<std::task<int>()> job) : job(std::move(job)) {}
  async int go() { return await this.job() + await this.job(); }
};
async int v_twice(int& a) { auto t = add(a, a); int s = await t; int& r = await pick(a); return s + r; }
async int v_after() {
  mut std::vector<int> v{}; v.push_back(1);
  await push(v);
  int& first = v[0u64];
  auto f = async [](std::vector<int>& s) -> int { await std::async::yield_now(); return int(s.size()); };
  return first + await f(v);
}
async int v_moved() {
  mut std::vector<int> v{};
  auto pending = push(v);
  auto other = std::move(pending);
  await other;
  v.clear();
  return 0;
}
int wipe(mut std::string& s) { s.clear(); return 1; }
async int v_same_statement() { mut std::string s{"a text"}; return await size(s) + wipe(s); }
async int v_callable() {
  int by = 2;
  mut std::function<std::task<int>(int)> f{async [by](int n) -> int { await std::async::yield_now(); return n * by; }};
  int t = await f(3);
  f.reset();
  return t;
}
async int w_pending() { mut std::string s{"a text"}; auto t = size(s); s.clear(); return await t; }
async int w_moved_text() { mut std::string s{"a text"}; auto t = size(s); std::string other = std::move(s); return await t; }
std::task<int> w_escapes() { std::string s{"a text"}; return size(s); }
async std::string& w_local(std::string s) { await std::async::yield_now(); return s; }
async int w_result() { mut std::string s{"a text"}; std::string_view v = await view(s); s.clear(); return int(v.size()); }
async int w_stored() { mut std::vector<std::string_view> all{}; { std::string s{"a text"}; await put(all, s.view()); } return int(all[0u64].size()); }
async int w_suspended() { int& c = count; await std::async::yield_now(); return c; }
async int w_argument() { mut std::vector<int> v{}; v.push_back(1); int& first = v[0u64]; await push(v); return first; }
async int w_closure() {
  auto f = async [](std::string& s) -> int { await std::async::yield_now(); return int(s.size()); };
  mut std::string s{"a text"}; auto t = f(s); s.clear(); return await t;
}
async int w_capture() {
  mut std::string s{"a text"};
  auto f = async [&s]() -> int { await std::async::yield_now(); return int(s.size()); };
  auto t = f(); s.clear(); return await t;
}
async int w_relayed() { mut std::string s{"a text"}; auto u = relay(s); s.clear(); return await u; }
async int w_callable() {
  int by = 2;
  mut std::function<std::task<int>(int)> f{async [by](int n) -> int { await std::async::yield_now(); return n * by; }};
  auto t = f(3);
  f.reset();
  return await t;
}
async int w_given() {
  std::function<std::task<int>(std::string_view)> f{length};
  mut std::string s{"a text"}; auto t = f(s.view()); s.clear(); return await t;
}
std::task<int> w_callable_escapes() {
  int by = 2;
  std::function<std::task<int>(int)> f{async [by](int n) -> int { await std::async::yield_now(); return n * by; }};
  return f(3);
}
async int main() { Server s{std::function<std::task<int>()>(async []() -> int { return 1; })}; return await s.go(); }
)",
               {{"v_twice", accepted},
                {"v_after", accepted},
                {"v_moved", accepted},
                {"v_same_statement", accepted},
                {"v_callable", accepted},
                {"w_pending", rejected},
                {"w_moved_text", rejected},
                {"w_escapes", rejected},
                {"w_local", rejected},
                {"w_result", rejected},
                {"w_stored", rejected},
                {"w_suspended", rejected},
                {"w_argument", rejected},
                {"w_closure", rejected},
                {"w_capture", rejected},
                {"w_relayed", rejected},
                {"w_callable", rejected},
                {"w_given", rejected},
                {"w_callable_escapes", rejected}},
               {}, {}, true);
}

// Code generation splits an async body into resumable parts. What the check
// says is about the body before that.
GTI_UNIT_TEST(region_check_resumed_body) {
  const std::string source = R"(
import std.async;
async int one() { await std::async::yield_now(); return 1; }
async int main() { return await one(); }
)";
  return check("a resumed body", source,
               {{"one", unsupported, "the resumed form of an async body"},
                {"main", unsupported}},
               [](const HirProgram &hir, MirProgram &mir) {
                 bodyOf(hir, mir, "one").asyncResume = true;
               });
}

// A closure with `auto` parameters has one type for each kind of argument, with
// the same captures. Types with other captures are not related that way.
GTI_UNIT_TEST(region_check_generic_closure_captures) {
  const std::string source = R"(
int run(int& x) { auto f = [&x](n) { return x + int(n); }; return f(1) + f(2u64); }
int main() { int x = 1; return run(x); }
)";
  std::size_t changed = 0;
  return check("one closure", source, {{"run", accepted}}) +
         check("closures with other captures", source, {{"run", unsupported}},
               [&](const HirProgram &, MirProgram &mir) {
                 for (const MirLambdaInstance &one : mir.lambdaInstances())
                   if (!one.captureTypes.empty() && changed++ == 0)
                     const_cast<MirLambdaInstance &>(one).captureTypes.clear();
               }) +
         (changed < 2);
}

// A callee knows the lifetimes in a type argument as ordinary ones. Given a
// callable for any lifetime it stays one for any, unless the callee or another
// argument relates those lifetimes to something.
GTI_UNIT_TEST(region_check_callable_as_type_argument) {
  return check("a callable as a type argument", R"(
import std.functional;
import std.string;
import std.vector;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
void push(mut std::vector<V<_>>& l, V<_> v) { l.push_back(v); }
void look(mut std::vector<V<_>>& l, V<_> v) { }
class Box<T> { public: mut T v; Box(T v) : v(std::move(v)) {} void set(T x) mut { this.v = std::move(x); } void nop() mut {} };
using Fn = std::function_ptr<void(mut std::vector<V<_>>&, V<_>)>;
void put<T>(mut T& a, T b) { a = std::move(b); }
mut std::string_view<static> kept = "x";
void only(std::string_view<static> t) { kept = t; }
void any(std::string_view t) { }
using G = std::function_ptr<void(std::string_view)>;
int v_reset() {
  mut std::function<int(std::string_view)> f{[](std::string_view n) -> int { return int(n.size()); }};
  std::string a{"abc"}; int s = f(a.view()); f.reset(); return s;
}
int v_nothing() { mut Box<Fn> b{Fn(look)}; b.nop(); int j = 1; mut std::vector<V<_>> list{}; list.push_back(V(j)); { int k = 2; b.v(list, V(k)); } return list[0u64].n; }
int w_method() { mut Box<Fn> b{Fn(look)}; b.set(Fn(push)); int j = 1; mut std::vector<V<_>> list{}; list.push_back(V(j)); { int k = 2; b.v(list, V(k)); } return list[1u64].n; }
int w_function() { mut Fn f{look}; put(f, Fn(push)); int j = 1; mut std::vector<V<_>> list{}; list.push_back(V(j)); { int k = 2; f(list, V(k)); } return list[1u64].n; }
int w_static() { mut Box<G> b{G(any)}; b.set(G(only)); { std::string s{"a text"}; b.v(s.view()); } return int(kept.size()); }
int main() { return 0; }
)",
               {{"v_reset", accepted},
                {"v_nothing", accepted},
                {"w_method", rejected},
                {"w_function", rejected},
                {"w_static", rejected}},
               {}, {}, true);
}

// A generic body that hides its callable is judged a second time, with that
// callable for any lifetime. It has no number then, so what the body asks of
// itself has others: beyond the last one in `put`, and of another argument in
// `swap`.
GTI_UNIT_TEST(region_check_callable_in_recursion) {
  return check("a hidden callable in a body that calls itself", R"(
import std.functional;
import std.memory;
import std.string;
import std.vector;
using Fn = std::function_ptr<int(std::string_view)>;
int any(std::string_view t) { return 1; }
mut std::vector<std::string_view<static>> kept{};
int keep(std::string_view<static> t) { kept.push_back(t); return 1; }
class Base { mut int* tag = nullptr; public: Base() {} virtual int call() { return 0; } };
class Hidden<std::copy_constructible F> : public Base { public: mut F f; Hidden(F f) : Base(), f(f) {} int call() override { return this.f("a"); } };
int put<F>(mut F& to, F from, int n) requires std::copy_constructible<F> {
  if (n == 0) { to = from; return 1; }
  std::shared_ptr<Base> t = std::upcast_shared<Base, Hidden<F>>(std::make_shared<Hidden<F>>(to));
  return put(to, from, n - 1);
}
int swap<F>(F from, std::string_view x, std::string_view y, mut std::vector<std::string_view>& out, int n) requires std::copy_constructible<F> {
  if (n == 0) { out.push_back(x); return 1; }
  std::shared_ptr<Base> t = std::upcast_shared<Base, Hidden<F>>(std::make_shared<Hidden<F>>(from));
  return swap(from, y, x, out, n - 1);
}
int v_put() { mut Fn a{any}; int r = put(a, Fn(any), 2); std::string s{"a text"}; return a(s.view()) - r; }
int w_put() { mut Fn a{any}; int r = put(a, Fn(keep), 2); std::string s{"a text"}; return a(s.view()) - r; }
int v_swap() { std::string s{"abc"}; std::string t{"xyz"}; mut std::vector<std::string_view> out{}; int r = swap(Fn(any), s.view(), t.view(), out, 1); return int(out[0u64].size()) - r; }
int w_swap() { std::string s{"abc"}; mut std::vector<std::string_view> out{}; mut int r = 0; { std::string t{"xyz"}; r = swap(Fn(any), s.view(), t.view(), out, 1); } return int(out[0u64].size()) - r; }
int main() { return 0; }
)",
               {{"v_put", accepted},
                {"put", accepted},
                {"w_put", rejected},
                {"v_swap", accepted},
                {"swap", accepted},
                {"w_swap", rejected}},
               {}, {}, true);
}

// The other way round: a virtual method has the callables of its object for any
// lifetime, and is judged again with them as they were made. They come first,
// so what the method asks of the second type argument has a higher number then.
// With the lower number, `v_between` would ask it of the callable instead: only
// one that is neither for any lifetime nor for `static` shows the difference.
GTI_UNIT_TEST(region_check_recursion_of_a_virtual_method) {
  return check("a virtual method that calls itself", R"(
import std.functional;
import std.memory;
import std.string;
import std.vector;
using Fn = std::function_ptr<int(std::string_view)>;
int any(std::string_view t) { return 1; }
mut std::vector<std::string_view<static>> kept{};
int keep(std::string_view<static> t) { kept.push_back(t); return 1; }
class Base { mut int* tag = nullptr; public: Base() {} virtual int call() { return 0; } };
class Hidden<std::copy_constructible X> : public Base { public: mut X x; Hidden(X x) : Base(), x(x) {} };
class Deep<std::copy_constructible F, std::copy_constructible X> {
public:
  mut F f; mut X x;
  Deep(F f, X x) : f(f), x(x) {}
  virtual int hold(int n) mut {
    if (n == 0) {
      std::shared_ptr<Base> t = std::upcast_shared<Base, Hidden<X>>(std::make_shared<Hidden<X>>(this.x));
      return this.f("a");
    }
    return this.hold(n - 1);
  }
};
class Local<std::copy_constructible F, std::copy_constructible X> {
public:
  mut F f; mut X x;
  Local(F f, X x) : f(f), x(x) {}
  virtual int hold(int n) mut {
    if (n == 0) {
      std::shared_ptr<Base> t = std::upcast_shared<Base, Hidden<X>>(std::make_shared<Hidden<X>>(this.x));
      std::string s{"b"};
      return this.f(s.view());
    }
    return this.hold(n - 1);
  }
};
int v_deep() { mut Deep<Fn, std::string_view> d{Fn(any), "abc"}; return d.hold(2); }
int v_keep() { mut Deep<Fn, std::string_view> d{Fn(keep), "abc"}; return d.hold(2); }
int w_text() { std::string s{"abc"}; mut Deep<Fn, std::string_view> d{Fn(any), s.view()}; return d.hold(2); }
int v_local() { mut Local<Fn, std::string_view> d{Fn(any), "abc"}; return d.hold(2); }
int v_between<lifetime a>(std::string_view<a> t, std::function_ptr<int(std::string_view<a>)> f) {
  mut Deep<std::function_ptr<int(std::string_view<a>)>, std::string_view> d{f, "abc"};
  return d.hold(2);
}
int w_between<lifetime a>(std::string_view<a> t, std::function_ptr<int(std::string_view<a>)> f) {
  mut Local<std::function_ptr<int(std::string_view<a>)>, std::string_view> d{f, "abc"};
  return d.hold(2);
}
int w_keep() { mut Local<Fn, std::string_view> d{Fn(keep), "abc"}; return d.hold(2); }
int main() { return 0; }
)",
               {{"v_deep", accepted},
                {"v_keep", accepted},
                {"w_text", rejected},
                {"v_local", accepted},
                {"v_between", accepted},
                {"w_between", rejected},
                {"w_keep", rejected}},
               {}, {}, true);
}

// A macro's type parameters, and a field that is called without `this`.
GTI_UNIT_TEST(region_check_written_names) {
  return check("names in macros and called fields", R"(
import std.functional;
import std.string;
#macro bool same<T>(T value, T other) { T saved = value; return saved == other; }
class Holder {
  std::function_ptr<int(int)> run;
public:
  Holder(std::function_ptr<int(int)> run) : run(run) {}
  int once(int n) { return run(n); }
};
bool v_macro() { return same!(3, 4); }
bool v_text() { std::string a{"a text"}; return same!(a.view(), "b"); }
int v_field() { std::function_ptr<int(int)> f{[](int n) -> int { return n; }}; Holder h{f}; return h.once(2); }
bool w_text() { mut std::string_view t = ""; { std::string a{"a text"}; t = a.view(); } return same!(t, "b"); }
int main() { return 0; }
)",
               {{"v_macro", accepted},
                {"v_text", accepted},
                {"v_field", accepted},
                {"w_text", rejected}},
               {}, {}, true);
}

// The rows of an array, a closure with `auto` parameters and enum payloads.
GTI_UNIT_TEST(region_check_rows_closures_payloads) {
  return check("rows, closures and payloads", R"(
import std.string;
enum class Any { Plain(int value), Text(std::string_view value), Empty };
void fill(mut int[3]& row) { row[0u64] = 1; }
int v_row() { mut int grid[2][3] = {{1, 2, 3}, {4, 5, 6}}; mut int[2][3]& all = grid; mut int[3]& row = all[1]; fill(row); return grid[1][0]; }
int w_row() { mut int grid[2][3] = {{1, 2, 3}, {4, 5, 6}}; mut int[2][3]& all = grid; mut int[3]& row = all[1]; grid[1][0] = 2; fill(row); return 0; }
int v_closure() { mut int n = 1; auto f = [&n](x) { return x; }; int a = f(3); bool b = f(true); n = 2; return b ? a : n; }
int w_closure() { mut int n = 1; auto f = [&n](x) { return x; }; int a = f(3); n = 2; bool b = f(true); return b ? a : n; }
int v_payload() { int k = 1; std::string s{"a text"}; Any b = Any::Text(s.view()); return k == 1 && b == Any::Text("abc") ? 1 : 0; }
int w_payload() { int k = 1; mut std::string s{"a text"}; Any b = k == 1 ? Any::Text(s.view()) : Any::Empty; s.clear(); return b == Any::Text("abc") ? 1 : 0; }
int main() { return 0; }
)",
               {{"v_row", accepted},
                {"w_row", rejected},
                {"v_closure", accepted},
                {"w_closure", rejected},
                {"v_payload", accepted},
                {"w_payload", rejected}},
               {}, {}, true);
}

// Lifetimes that a callee only relates to each other.
GTI_UNIT_TEST(region_check_callable_related_arguments) {
  return check("lifetimes that are related to each other", R"(
import std.functional;
import std.memory;
import std.string;
using Fn = std::function<int(std::string_view)>;
int v_shared() { Fn f{[](std::string_view n) -> int { return int(n.size()); }}; auto held = std::make_shared<Fn>(std::move(f)); int a = (*held)("hi"); { std::string s{"a text"}; int b = (*held)(s.view()); } return a; }
int v_clone() { Fn f{[](std::string_view n) -> int { return int(n.size()); }}; Fn g = f.clone(); std::string s{"a text"}; return g(s.view()); }
int main() { return 0; }
)",
               {{"v_shared", accepted}, {"v_clone", accepted}}, {}, {}, true) |
         check("a shared callable for static text", R"(
import std.functional;
import std.memory;
import std.string;
mut std::string_view<static> kept = "x";
using Fn = std::function<int(std::string_view<static>)>;
int w_shared() { Fn f{[](std::string_view<static> n) -> int { kept = n; return 1; }}; auto held = std::make_shared<Fn>(std::move(f)); { std::string s{"a text"}; int b = (*held)(s.view()); } return int(kept.size()); }
int main() { return 0; }
)",
               {{"w_shared", rejected}}, {}, {}, true);
}
