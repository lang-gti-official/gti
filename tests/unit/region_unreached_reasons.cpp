// Reasons of the borrow check (RFC 0021) for no verdict that no program
// reaches: each case takes a real program, changes one fact that the compiler
// hands to the check, and the check has to notice.
#include "gti/frontend.h"
#include "gti/hir.h"
#include "gti/mir.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <string_view>

namespace {
using namespace lang;

// The schemes of the program, but for what a case changes.
struct Schemes : RegionSchemeProvider {
  explicit Schemes(RegionSchemeProvider &from) : from(from) {}

  std::function<void(const SchemeOwner &, RegionScheme &)> scheme;
  std::function<void(WrittenLocal &)> written;
  std::function<void(const SemanticType &, RegionTypes &)> instance;
  bool withoutStorage = false;

  std::optional<RegionStorageDeclaration>
  storageDeclaration(SymbolId id) const override {
    if (withoutStorage)
      return std::nullopt;
    return from.storageDeclaration(id);
  }
  std::optional<std::string> storageMemberIdentity(SymbolId id) const override {
    return from.storageMemberIdentity(id);
  }
  std::vector<GenericBody> genericBodies() const override {
    return from.genericBodies();
  }
  PersistentInstanceIdentities
  instanceIdentities(const HirProgram &program) const override {
    return from.instanceIdentities(program);
  }
  const RegionScheme &regionScheme(const SchemeOwner &owner) override {
    const RegionScheme &real = from.regionScheme(owner);
    if (!scheme)
      return real;
    const auto [found, added] =
        changed.try_emplace({static_cast<int>(owner.kind), owner.id}, real);
    if (added)
      scheme(owner, found->second);
    return found->second;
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
    RegionTypes result = from.instanceRegionType(type, fresh);
    if (instance)
      instance(type, result);
    return result;
  }
  const RegionScheme &lambdaScheme(const SemanticType &type) override {
    return from.lambdaScheme(type);
  }
  WrittenLocal writtenLocalType(const SchemeOwner &body,
                                const VariableDecl &local,
                                const RegionSource &fresh) override {
    WrittenLocal result = from.writtenLocalType(body, local, fresh);
    if (written)
      written(result);
    return result;
  }
  WrittenRegions writtenRegions(const SchemeOwner &body, const Expr &expression,
                                const RegionSource &fresh) override {
    return from.writtenRegions(body, expression, fresh);
  }
  std::vector<SchemeOwner> intrinsicDeclarations(IntrinsicKind kind) override {
    return from.intrinsicDeclarations(kind);
  }
  const HirConstantInstances *constantInstances() const override {
    return from.constantInstances();
  }
  std::vector<const Stmt *> declarations() override {
    return from.declarations();
  }

private:
  RegionSchemeProvider &from;
  std::map<std::pair<int, std::size_t>, RegionScheme> changed;
};

struct Facts {
  const HirProgram &hir;
  MirProgram &mir;
  Schemes &schemes;
  // How many facts the case changed.
  int changes = 0;
};

bool unproven(const RegionCheckReport &report, std::string_view reason) {
  return std::ranges::any_of(report.bodies, [&](const RegionBodyReport &body) {
    return body.verdict == RegionVerdict::Unsupported &&
           std::ranges::any_of(body.unsupported, [&](const auto &one) {
             return one.first.contains(reason);
           });
  });
}

// `source` is accepted as it is, and has no verdict for `reason` once `change`
// has changed a fact.
int forged(std::string_view reason, const std::string &source,
           const std::function<void(Facts &)> &change) {
  FrontendOptions options;
  options.inspectionOnly = true;
  if (source.contains("import std.thread;")) {
    options.target = TargetInfo::host();
    options.target.executionProfile = ExecutionProfile::Concurrent;
    options.target.runtimeCapabilities.threads = true;
  }
  int failures = 1;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    failures = 0;
    const auto expect = [&](bool value, std::string_view what,
                            const RegionCheckReport &report) {
      if (value)
        return;
      ++failures;
      std::cerr << reason << ": " << what << '\n'
                << formatRegionReport(report, true);
    };
    const RegionCheckReport real = checkRegions(hir, mir, schemes);
    expect(!real.bodies.empty() &&
               std::ranges::all_of(real.bodies,
                                   [](const RegionBodyReport &body) {
                                     return body.verdict ==
                                            RegionVerdict::Accepted;
                                   }),
           "the real program is not accepted", real);
    MirProgram changed = mir;
    Schemes own(schemes);
    Facts facts{hir, changed, own};
    change(facts);
    const RegionCheckReport report = checkRegions(hir, changed, own);
    expect(facts.changes != 0, "nothing was changed", {});
    expect(unproven(report, reason), "the change was not noticed", report);
  };
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  const auto result = Frontend(options).analyze(
      "unreached.gti", source, {library / "prelude.gti"}, {}, {library});
  for (const Diagnostic &diagnostic : result.diagnostics)
    std::cerr << diagnostic.code << ' ' << diagnostic.message << '\n';
  return failures;
}

void eachBody(Facts &facts, const std::function<void(MirBody &)> &visit) {
  for (const auto &one : facts.mir.functionInstances())
    visit(const_cast<MirBody &>(one.body));
  for (const auto &one : facts.mir.constructorInstances())
    visit(const_cast<MirBody &>(one.body));
}

void eachInstruction(
    Facts &facts,
    const std::function<void(MirBody &, MirInstruction &)> &visit) {
  eachBody(facts, [&](MirBody &body) {
    for (MirBlock &block : body.blocks)
      for (MirInstruction &instruction : block.instructions)
        if (!instruction.tombstone)
          visit(body, instruction);
  });
}

// The type of a value has to be changed where it is made and where it is
// listed.
void retype(MirBody &body, MirInstruction &instruction,
            const SemanticType &type) {
  instruction.info.type = type;
  for (MirValue &value : body.values)
    if (value.id == instruction.result)
      value.info.type = type;
}

// A class of the program, by a part of its name.
const MirClassInstance *classOf(const Facts &facts, std::string_view name) {
  for (const HirClassInstance &one : facts.hir.classInstances())
    if (one.source && one.source->name().lexeme == name)
      return facts.mir.findClassInstance(one.id);
  return nullptr;
}

const std::string view = R"(
class View<lifetime a> { public: int&<a> n; View(int&<a> n) : n(n) {} };
)";
const std::string keeper = R"(
class Keeper<lifetime a> {
public:
  mut int&<a> n;
  int other = 0;
  Keeper(mut int&<a> x) : n(x) {}
};
int main() { mut int k = 0; Keeper<_> one{k}; return one.n; }
)";

void eachFieldInitializer(
    Facts &facts,
    const std::function<void(MirBody &, MirConstructorInitializer &)> &visit) {
  for (const auto &one : facts.mir.constructorInstances())
    for (const auto &initializer : one.initializers)
      if (initializer.storesReference)
        visit(const_cast<MirBody &>(one.body),
              const_cast<MirConstructorInitializer &>(initializer));
}
} // namespace

// The loan names the field that keeps a parameter, and so does the initializer.
GTI_UNIT_TEST(region_unreached_borrow_kept_in_another_field) {
  return forged("a borrow kept in a field that its initializer does not name",
                keeper, [](Facts &facts) {
                  eachFieldInitializer(
                      facts, [&](MirBody &, MirConstructorInitializer &one) {
                        one.field += 1000;
                        ++facts.changes;
                      });
                });
}

// Both name a field that is no reference.
GTI_UNIT_TEST(region_unreached_borrow_kept_in_a_number) {
  return forged(
      "a borrow kept in a field that holds none", keeper, [](Facts &facts) {
        SymbolId number = 0;
        for (const HirClassInstance &one : facts.hir.classInstances())
          if (one.source && one.source->name().lexeme == "Keeper")
            for (const HirClassField &field : one.fields)
              for (const HirBinding &binding : one.fieldInitializers.bindings)
                if (binding.id == field.binding && binding.variable &&
                    binding.variable->name().lexeme == "other")
                  number = binding.info.symbol;
        eachFieldInitializer(
            facts, [&](MirBody &body, MirConstructorInitializer &one) {
              for (MirLoan &loan : body.loans)
                if (number != 0 && loan.storedField == one.field) {
                  loan.storedField = number;
                  ++facts.changes;
                }
              one.field = number;
            });
      });
}

// A constructor whose signature has no object cannot fill a field of it.
GTI_UNIT_TEST(region_unreached_field_without_its_object) {
  return forged("a field initializer without its object", keeper,
                [](Facts &facts) {
                  facts.schemes.scheme = [&](const SchemeOwner &owner,
                                             RegionScheme &scheme) {
                    if (owner.kind != SchemeOwner::Kind::Constructor)
                      return;
                    scheme.receiver.reset();
                    ++facts.changes;
                  };
                  (void)facts.schemes.regionScheme(
                      {SchemeOwner::Kind::Constructor,
                       facts.hir.constructorInstances().front().declaration});
                });
}

// The pointer that a function becomes has the lifetimes of its signature.
GTI_UNIT_TEST(region_unreached_pointer_with_other_slots) {
  return forged(
      "a pointer whose slots are not its signature's",
      "import std.functional;" + view + R"(
class Two<A, B> { public: int n = 0; Two() {} };
int read(View<_> v) { return v.n; }
int main() {
  int k = 0;
  Two<int, View<_>> two{};
  std::function_ptr<int(View<_>)> p{read};
  return p(View<_>(k)) + two.n;
}
)",
      [](Facts &facts) {
        const MirClassInstance *two = classOf(facts, "Two");
        if (!two)
          return;
        eachInstruction(facts, [&](MirBody &body, MirInstruction &one) {
          if (one.intrinsic != IntrinsicKind::FunctionPointerFromItem ||
              !one.result)
            return;
          SemanticType type = two->type;
          type.arguments[0] = one.info.type.arguments.front();
          retype(body, one, type);
          ++facts.changes;
        });
      });
}

// A raw pointer gives a reference to what it points to and to nothing else. The
// two types differ only in a number.
GTI_UNIT_TEST(region_unreached_raw_borrow_of_another_type) {
  return forged(
      "a raw borrow without matching pointee slots", R"(
class Number<uint64_t N> { public: int n = 0; Number() {} };
class Holder {
  const Number<3>* p = nullptr;
public:
  Holder(const Number<3>* p) : p(p) {}
  Number<3>&<this> get() { unsafe { return *this.p; } }
};
int main() {
  Number<3> one{};
  Number<4> other{};
  Holder holder{&one};
  return holder.get().n + other.n;
}
)",
      [](Facts &facts) {
        eachInstruction(facts, [&](MirBody &body, MirInstruction &one) {
          if (one.intrinsic != IntrinsicKind::RawBorrow)
            return;
          const SemanticType real = one.info.type;
          const bool reference = real.kind == SemanticType::Reference;
          const SemanticType &number =
              reference ? real.arguments.front() : real;
          for (const auto &type : facts.mir.classInstances())
            if (type.type.classId == number.classId && type.type != number) {
              retype(body, one,
                     reference ? SemanticType::referenceTo(type.type,
                                                           AccessMode::ReadOnly)
                               : type.type);
              ++facts.changes;
              return;
            }
        });
      });
}

// The statements of a macro in an initializer are in the same body.
GTI_UNIT_TEST(region_unreached_macro_without_its_statements) {
  return forged(
      "a macro whose statements are not known", R"(
#macro int sum(int expression) {
  mut int saved = expression;
  saved += 1;
  return saved;
}
int number = sum!(4);
int main() { return number - 5; }
)",
      [](Facts &facts) {
        for (HirValue &value :
             const_cast<std::vector<HirValue> &>(facts.hir.module().values))
          if (value.kind == HirValueKind::ScopedResult && value.regionBody) {
            value.regionBody = 100000;
            ++facts.changes;
          }
      });
}

// `T<a>` says something of a type parameter that the function has.
GTI_UNIT_TEST(region_unreached_bound_of_an_unknown_parameter) {
  return forged(
      "a lifetime written for a type parameter without its type", R"(
int go<T, lifetime a>(T x, int&<a> n) requires outlives<T, a> {
  T<a> y = x;
  return n;
}
int main() { int k = 0; return go(3, k); }
)",
      [](Facts &facts) {
        facts.schemes.written = [&](WrittenLocal &written) {
          for (SchemeOutlives &bound : written.bounds)
            if (std::holds_alternative<GenericParameterId>(bound.longer)) {
              bound.longer = GenericParameterId{100000};
              ++facts.changes;
            }
        };
        (void)checkRegions(facts.hir, facts.mir, facts.schemes);
      });
}

namespace {
const std::string thread = R"(
import std.thread;
int main() {
  auto other = [](int x) -> void {};
  other(1);
  auto one = std::thread::start([]() -> void {});
  if (!one) { return 1; }
  [[discard]] std::move(one).value().join();
  return 0;
}
)";

void eachTask(Facts &facts,
              const std::function<void(MirThreadTaskAdapter &)> &visit) {
  for (const MirThreadTaskAdapter &one : facts.mir.threadTaskAdapters()) {
    visit(const_cast<MirThreadTaskAdapter &>(one));
    ++facts.changes;
  }
}
} // namespace

// A thread calls its task with nothing.
GTI_UNIT_TEST(region_unreached_task_with_a_parameter) {
  return forged("a task that takes something", thread, [](Facts &facts) {
    eachTask(facts, [&](MirThreadTaskAdapter &task) {
      for (const MirLambdaInstance &one : facts.mir.lambdaInstances())
        if (!one.parameterTypes.empty())
          task.lambdaTarget = one.id;
    });
  });
}

GTI_UNIT_TEST(region_unreached_task_without_its_function) {
  return forged("a task without its function", thread, [](Facts &facts) {
    eachTask(facts, [](MirThreadTaskAdapter &task) {
      task.lambdaTarget.reset();
      task.functionTarget.reset();
    });
  });
}

// Each start of a thread has its task.
GTI_UNIT_TEST(region_unreached_task_without_its_value) {
  return forged("a task without its value", thread, [](Facts &facts) {
    eachTask(facts, [](MirThreadTaskAdapter &task) {
      task.spawnInstruction += 100000;
    });
  });
}

// What a task returns goes to whoever joins the thread.
GTI_UNIT_TEST(region_unreached_task_with_a_lost_result) {
  return forged("a task whose result nothing keeps",
                "import std.functional;\nimport std.string_view;" + thread + R"(
void keep(std::string_view<static> text) {}
std::function_ptr<void(std::string_view<static>)> make() {
  return std::function_ptr<void(std::string_view<static>)>(keep);
}
int use() { auto p = make(); p("a"); return 0; }
)",
                [](Facts &facts) {
                  for (const HirFunctionInstance &one :
                       facts.hir.functionInstances())
                    if (one.source && one.source->name().lexeme == "make")
                      eachTask(facts, [&](MirThreadTaskAdapter &task) {
                        task.lambdaTarget.reset();
                        task.functionTarget = one.id;
                      });
                });
}

// A waker belongs to the program's executor and holds no borrow.
GTI_UNIT_TEST(region_unreached_waker_with_a_borrow) {
  return forged("a waker that borrows", "import std.async;" + view + R"(
async int one() { await std::async::yield_now(); return 1; }
int main() {
  int k = 0;
  View<_> v{k};
  return std::async::run(one()) + v.n - 1;
}
)",
                [](Facts &facts) {
                  const MirClassInstance *borrower = classOf(facts, "View");
                  if (!borrower)
                    return;
                  eachInstruction(
                      facts, [&](MirBody &body, MirInstruction &one) {
                        if (one.kind != MirInstructionKind::AsyncCurrentWaker)
                          return;
                        retype(body, one, borrower->type);
                        ++facts.changes;
                      });
                });
}

// A place starts at one of the kinds of storage that the check knows.
GTI_UNIT_TEST(region_unreached_place_with_an_unknown_root) {
  return forged("a place with an unknown root",
                "int main() { mut int k = 0; k = 2; return k - 2; }",
                [](Facts &facts) {
                  eachBody(facts, [&](MirBody &body) {
                    for (MirPlace &place : body.places)
                      if (place.root == MirPlaceRootKind::Binding) {
                        place.root = static_cast<MirPlaceRootKind>(100);
                        ++facts.changes;
                      }
                  });
                });
}

// Every operand names a value of its body.
GTI_UNIT_TEST(region_unreached_value_that_is_not_listed) {
  return forged("a value that the body does not list",
                view + "int main() { int k = 0; View<_> v{k}; return v.n; }",
                [](Facts &facts) {
                  eachInstruction(facts, [&](MirBody &, MirInstruction &one) {
                    for (MirOperand &operand : one.operands)
                      if (operand.kind == MirOperandKind::Value) {
                        operand.value += 100000;
                        ++facts.changes;
                      }
                  });
                });
}

namespace {
const std::string global = R"(
class Pair { public: int n; int m; Pair(int n) : n(n), m(n) {} };
Pair kept{2};
int main() { int& n = kept.n; return n - 2; }
)";
} // namespace

// Whether a global can change is known.
GTI_UNIT_TEST(region_unreached_global_without_its_facts) {
  return forged("a global without declaration facts", global, [](Facts &facts) {
    facts.schemes.withoutStorage = true;
    ++facts.changes;
  });
}

GTI_UNIT_TEST(region_unreached_global_without_a_type) {
  return forged("a global without a type", global, [](Facts &facts) {
    eachBody(facts, [&](MirBody &body) {
      for (MirPlace &place : body.places)
        if (place.root == MirPlaceRootKind::Symbol &&
            !place.projections.empty()) {
          place.symbol += 100000;
          ++facts.changes;
        }
    });
  });
}

// An async function returns a task, which has the type of its result.
GTI_UNIT_TEST(region_unreached_task_without_a_result_type) {
  return forged("a task without a result type",
                "int two() { return 2; }\nint main() { return two() - 2; }",
                [](Facts &facts) {
                  eachBody(facts, [&](MirBody &body) {
                    body.async = true;
                    ++facts.changes;
                  });
                });
}

// A field has the same type in its class and in the body that fills it.
GTI_UNIT_TEST(region_unreached_field_with_another_type) {
  return forged("a field that its class describes differently", R"(
import std.string_view;
class Keeper { public: std::string_view<static> n = "a"; Keeper() {} };
int main() { Keeper one{}; return int(one.n.size()) - 1; }
)",
                [](Facts &facts) {
                  for (const auto &one : facts.mir.classInstances())
                    for (MirPlace &place :
                         const_cast<MirBody &>(one.fieldInitializers).places)
                      if (place.root == MirPlaceRootKind::Binding &&
                          place.type.kind == SemanticType::StringView) {
                        place.type = SemanticType::Int32;
                        ++facts.changes;
                      }
                });
}

GTI_UNIT_TEST(region_unreached_override_without_its_class) {
  return forged("an override without its owning class", R"(
interface Base { int id(); };
class Derived : public Base { public: Derived() {} int id() override { return 2; } };
int main() { Derived one{}; return one.id() - 2; }
)",
                [](Facts &facts) {
                  for (const auto &one : facts.mir.functionInstances())
                    if (!one.virtualRoots.empty() && one.owner) {
                      const_cast<MirFunctionInstance &>(one).owner = 100000;
                      ++facts.changes;
                    }
                });
}

namespace {
const std::string closure = R"(
int main() {
  int k = 2;
  auto two = [&k]() -> int { return k; };
  return two() - 2;
}
)";
} // namespace

GTI_UNIT_TEST(region_unreached_closure_without_its_definition) {
  return forged("the capture of a closure without its definition", closure,
                [](Facts &facts) {
                  auto &closures = const_cast<std::vector<MirLambdaInstance> &>(
                      facts.mir.lambdaInstances());
                  facts.changes += static_cast<int>(closures.size());
                  closures.clear();
                });
}

GTI_UNIT_TEST(region_unreached_closure_with_other_captures) {
  return forged("a closure whose captures its type does not describe", closure,
                [](Facts &facts) {
                  for (const auto &one : facts.mir.lambdaInstances()) {
                    auto &modes =
                        const_cast<MirLambdaInstance &>(one).captureModes;
                    modes.push_back(modes.front());
                    ++facts.changes;
                  }
                });
}

// The signature in the type of a pointer has a lifetime for each borrow.
GTI_UNIT_TEST(region_unreached_signature_without_lifetimes) {
  return forged("a signature without lifetimes",
                "import std.functional;" + view + R"(
int read(View<_> v) { return v.n; }
int main() {
  int k = 0;
  std::function_ptr<int(View<_>)> p{read};
  return p(View<_>(k));
}
)",
                [](Facts &facts) {
                  facts.schemes.instance = [&](const SemanticType &type,
                                               RegionTypes &result) {
                    if (type.kind != SemanticType::FunctionSignature)
                      return;
                    result.types.clear();
                    ++facts.changes;
                  };
                  (void)checkRegions(facts.hir, facts.mir, facts.schemes);
                });
}

// A result borrows from an input, or the signature names its lifetime.
GTI_UNIT_TEST(region_unreached_result_with_an_unknown_lifetime) {
  return forged("a result with a lifetime that nothing else has", R"(
int&<a> same<lifetime a>(int&<a> n) { return n; }
int main() { int k = 0; return same(k); }
)",
                [](Facts &facts) {
                  facts.schemes.scheme = [&](const SchemeOwner &owner,
                                             RegionScheme &scheme) {
                    if (owner.kind != SchemeOwner::Kind::Function ||
                        !scheme.result || scheme.result->regions.empty())
                      return;
                    scheme.regions.push_back(scheme.regions.back());
                    scheme.regions.back().kind = SchemeRegionKind::Bound;
                    scheme.result->regions.front() =
                        static_cast<SchemeRegion>(scheme.regions.size() - 1);
                    ++facts.changes;
                  };
                  (void)checkRegions(facts.hir, facts.mir, facts.schemes);
                });
}
