#include "gti/frontend.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>

GTI_UNIT_TEST(mir_caller_store_witness) {
  gti_unit::useEarlierBorrowCheck(
      "loan records, which the native check does not read");

  using namespace lang;
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  int failures = 0;
  const auto require = [&](bool okay, const char *message) {
    if (!okay) {
      std::cerr << message << '\n';
      ++failures;
    }
  };
  const std::string prefix = R"gti(
import std.vector;
class View<lifetime a> {
public:
  int&<a> at;
  View(int&<a> value) : at(value) {}
};
)gti";
  for (const bool second : {false, true}) {
    bool observed = false;
    FrontendOptions options;
    options.inspectMir = [&](RegionSchemeProvider &, const HirProgram &hir,
                             const MirProgram &mir) {
      for (const auto &function : mir.functionInstances()) {
        const auto *source = hir.findFunctionInstance(function.id);
        if (!source || !source->source ||
            source->source->name().lexeme != "keep")
          continue;
        observed = true;
        require(function.parameterBindings.size() == 3,
                "missing concrete formals");
        if (function.parameterBindings.size() != 3)
          continue;
        const auto proof =
            verifyMirBody(function.body, function.id, nullptr, &mir);
        require(!proof.valid(),
                "caller-store witness authorized an unproved store");
        require(!mir.valid(), "unproved store escaped as valid MIR");
        const auto rejection = std::find_if(
            proof.errors.begin(), proof.errors.end(), [](const auto &error) {
              return error.borrow.kind ==
                     MirBorrowRejectionKind::CallerReference;
            });
        require(rejection != proof.errors.end(),
                "missing caller-reference rejection");
        if (rejection == proof.errors.end())
          continue;
        const auto &witness = rejection->borrow.callerStore;
        require(witness.has_value(),
                "caller-store rule lost its typed destination");
        if (!witness)
          continue;
        require(witness->root == MirPlaceRootKind::Binding &&
                    witness->identity ==
                        function.parameterBindings[second ? 1 : 0] &&
                    !witness->packElement,
                "witness names another caller destination");
        require(rejection->bodyKind == MirBodyKind::Function &&
                    rejection->owner == function.id && rejection->block &&
                    rejection->instruction,
                "witness lost the rejecting operation");
        const auto *loan = function.body.findLoan(rejection->borrow.loan);
        const auto *place =
            loan ? function.body.findPlace(loan->source) : nullptr;
        require(place && place->root == MirPlaceRootKind::Binding &&
                    place->binding == function.parameterBindings[2],
                "witness lost the retained reference source");
      }
    };
    const auto result =
        Frontend(options).analyze("caller-store.gti", prefix + R"gti(
void keep(mut std::vector<View<_>>& first, mut std::vector<View<_>>& second, int& value) {
)gti" + (second ? "second" : "first") + R"gti(.push_back(View<_>(value));
}
int main() {
  int value = 1;
  mut std::vector<View<_>> first{};
  mut std::vector<View<_>> second{};
  keep(first, second, value);
  return 0;
}
)gti",
                                  {library / "prelude.gti"}, {}, {library});
    require(observed, "missing exact caller-store body");
    require(!result.canGenerateCode(),
            "unproved reference retention generated code");
    require(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
                        [](const auto &diagnostic) {
                          return diagnostic.code == "GTI-S2045";
                        }),
            "caller-store witness changed the source diagnostic");
  }
  require(
      !MirBorrowRejection{.kind = MirBorrowRejectionKind::CallerReference}
           .callerStore,
      "a generic caller-reference rejection acquired caller-store authority");
  return failures;
}
