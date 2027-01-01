// Collect exact caller-store failures without granting authority or hiding
// later errors.
#include "../../src/compiler/mir_carrier_flow.h"
#include "gti/frontend.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"
#include <filesystem>
#include <iostream>
#include <set>
#include <tuple>
GTI_UNIT_TEST(mir_caller_store_enumeration) {
  gti_unit::useEarlierBorrowCheck(
      "loan records, which the native check does not read");

  using namespace lang;
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  struct Case {
    const char *name;
    const char *source;
    std::size_t witnesses, targets, loans, instructions;
    MirBorrowRejectionKind later;
    bool incomplete, symbol, grouped;
  };
  const Case cases[] = {
      {"two_targets_one_call", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
void put(mut std::vector<View<_>>&a,mut std::vector<View<_>>&b,View<_>v){a.push_back(v);b.push_back(v);}
void keep(mut std::vector<View<_>>&a,mut std::vector<View<_>>&b,int&x,int&y){put(a,b,View<_>(x));}
int main(){int x=1;int y=2;mut std::vector<View<_>> a{};mut std::vector<View<_>> b{};keep(a,b,x,y);return 0;}
)gti",
       2, 2, 1, 1, MirBorrowRejectionKind::None, false, false, false},
      {"two_groups_one_call", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
void keep(mut std::vector<std::vector<View<_>>>&out,int&x,int&y){mut std::vector<View<_>> row{};row.push_back(View<_>(x));row.push_back(View<_>(y));out.push_back(std::move(row));}
int main(){int x=1;int y=2;mut std::vector<std::vector<View<_>>> out{};keep(out,x,y);return 0;}
)gti",
       2, 1, 2, 1, MirBorrowRejectionKind::None, false, false, false},
      {"one_group_two_sources", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
class Both<lifetime a,lifetime b>{public:int&<a>x;int&<b>y;Both(int&<a>x,int&<b>y):x(x),y(y){}};
void keep(mut std::vector<Both<_,_>>&out,int&x,int&y){out.push_back(Both<_,_>(x,y));}
int main(){int x=1;int y=2;mut std::vector<Both<_,_>> out{};keep(out,x,y);return 0;}
)gti",
       1, 1, 1, 1, MirBorrowRejectionKind::None, false, false, true},
      {"branches", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
void keep(mut std::vector<View<_>>&a,mut std::vector<View<_>>&b,int&x,int&y){if(x==y){a.push_back(View<_>(x));}else{b.push_back(View<_>(y));}}
int main(){int x=1;int y=2;mut std::vector<View<_>> a{};mut std::vector<View<_>> b{};keep(a,b,x,y);return 0;}
)gti",
       2, 2, 2, 2, MirBorrowRejectionKind::None, false, false, false},
      {"loop", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
void keep(mut std::vector<View<_>>&a,mut std::vector<View<_>>&b,int&x,int&y){mut int i=0;while(i<2){a.push_back(View<_>(x));i+=1;}}
int main(){int x=1;int y=2;mut std::vector<View<_>> a{};mut std::vector<View<_>> b{};keep(a,b,x,y);return 0;}
)gti",
       1, 1, 1, 1, MirBorrowRejectionKind::None, false, false, false},
      {"later_local_expiry", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
void keep(mut std::vector<View<_>>&a,mut std::vector<View<_>>&b,int&x,int&y){a.push_back(View<_>(x));mut std::vector<View<_>> local{};{int shortOwner=3;local.push_back(View<_>(shortOwner));}int used=local[0u64].value;}
int main(){int x=1;int y=2;mut std::vector<View<_>> a{};mut std::vector<View<_>> b{};keep(a,b,x,y);return 0;}
)gti",
       1, 1, 1, 1, MirBorrowRejectionKind::ExpiredDependency, false, false,
       false},
      {"later_static_store", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
mut std::vector<View<_>> saved{};
void keep(mut std::vector<View<_>>&a,mut std::vector<View<_>>&b,int&x,int&y){a.push_back(View<_>(x));saved.push_back(View<_>(y));}
int main(){int x=1;int y=2;mut std::vector<View<_>> a{};mut std::vector<View<_>> b{};keep(a,b,x,y);return 0;}
)gti",
       1, 1, 1, 1, MirBorrowRejectionKind::StaticRetention, false, false,
       false},
      {"earlier_static_store", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
mut std::vector<View<_>> saved{};
void keep(mut std::vector<View<_>>&a,mut std::vector<View<_>>&b,int&x,int&y){saved.push_back(View<_>(y));a.push_back(View<_>(x));}
int main(){int x=1;int y=2;mut std::vector<View<_>> a{};mut std::vector<View<_>> b{};keep(a,b,x,y);return 0;}
)gti",
       0, 0, 0, 0, MirBorrowRejectionKind::StaticRetention, false, false,
       false},
      {"two_sources", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
void keep(mut std::vector<View<_>>&a,mut std::vector<View<_>>&b,int&x,int&y){a.push_back(View<_>(x));a.push_back(View<_>(y));}
int main(){int x=1;int y=2;mut std::vector<View<_>> a{};mut std::vector<View<_>> b{};keep(a,b,x,y);return 0;}
)gti",
       1, 1, 1, 1, MirBorrowRejectionKind::None, true, false, false},
      {"capture_store", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
int main(){int x=1;mut std::vector<View<_>> saved{};mut auto keep=[mut &saved](int&x)->void{saved.push_back(View<_>(x));};keep(x);return 0;}
)gti",
       1, 1, 1, 1, MirBorrowRejectionKind::None, false, true, false},
  };
  int failures = 0;
  for (const auto &test : cases) {
    auto require = [&](bool value, const char *message) {
      if (!value) {
        std::cerr << test.name << ": " << message << '\n';
        ++failures;
      }
    };
    bool observed = false;
    FrontendOptions options;
    options.inspectMir = [&](RegionSchemeProvider &, const HirProgram &hir,
                             const MirProgram &mir) {
      auto inspect = [&](const MirBody &body, std::size_t owner) {
        observed = true;
        auto result = verifyMirBody(body, owner, nullptr, &mir);
        require(!result.valid() && !mir.valid(),
                "unresolved caller-store body became valid");
        std::set<std::tuple<MirBlockId, MirInstructionId, MirPlaceRootKind,
                            std::size_t, std::optional<std::size_t>, MirLoanId>>
            witnesses;
        std::set<std::pair<MirPlaceRootKind, std::size_t>> targets;
        std::set<MirLoanId> loans;
        std::set<MirInstructionId> instructions;
        bool later = false;
        for (const auto &error : result.errors) {
          const auto &store = error.borrow.callerStore;
          if (!store) {
            later |= error.borrow.kind == test.later;
            continue;
          }
          require(error.borrow.kind ==
                          MirBorrowRejectionKind::CallerReference &&
                      error.owner == owner && error.bodyKind == body.kind,
                  "caller-store witness changed rule/body");
          require(witnesses
                      .emplace(error.block, error.instruction, store->root,
                               store->identity, store->packElement,
                               error.borrow.loan)
                      .second,
                  "duplicate worklist visit");
          targets.emplace(store->root, store->identity);
          loans.insert(error.borrow.loan);
          instructions.insert(error.instruction);
          require(store->root == (test.symbol ? MirPlaceRootKind::Symbol
                                              : MirPlaceRootKind::Binding),
                  "witness invents formal destination authority");
          const auto *loan = body.findLoan(error.borrow.loan);
          require(loan && (!test.grouped ||
                           loan->additionalDependencies.size() == 1),
                  "retained group lost an additional source");
        }
        require(witnesses.size() == test.witnesses &&
                    targets.size() == test.targets &&
                    loans.size() == test.loans &&
                    instructions.size() == test.instructions,
                "lost distinct caller-store obligations");
        if (test.later != MirBorrowRejectionKind::None)
          require(later, "lost independent failure outside caller-store rule");
        if (test.incomplete) {
          const auto flow = deriveMirCarrierFlow(body, &mir);
          require(!flow.incompleteEffectInstructions.empty(),
                  "test no longer exercises unresolved retention");
          // Collected rejections are not a complete effect inventory or
          // permission.
          require(!result.valid(), "incomplete retention was admitted");
        }
      };
      if (test.symbol) {
        for (const auto &lambda : mir.lambdaInstances())
          inspect(lambda.body, lambda.id);
      } else
        for (const auto &fn : mir.functionInstances()) {
          const auto *source = hir.findFunctionInstance(fn.id);
          if (source && source->source &&
              source->source->name().lexeme == "keep")
            inspect(fn.body, fn.id);
        }
    };
    auto result = Frontend(options).analyze(
        test.name, test.source, {library / "prelude.gti"}, {}, {library});
    require(observed, "missing checked body");
    require(!result.canGenerateCode(),
            "unproved caller retention generated code");
  }
  return failures;
}
