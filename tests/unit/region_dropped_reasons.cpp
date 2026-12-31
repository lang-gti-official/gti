// Reasons that the check once dropped: whoever got the answer did not read why
// it was not complete.
#include "region_forged.h"

namespace {

using namespace region_forged;
using Kind = SemanticType::Kind;

// `p` takes a callable. Its signature binds the lifetime of that callable's
// argument, and the changed one names `static` there.
GTI_UNIT_TEST(region_dropped_reason_of_a_pointer_call) {
  return forged("a call through a function pointer: ",
                R"(
import std.functional;
int through(std::function_ptr<int(std::function_ptr<int(int&)>)> p,
            std::function_ptr<int(int&)> q) {
  return p(q);
}
int apply(std::function_ptr<int(int&)> q) { int k = 0; return q(k); }
int read(int& n) { return n; }
int main() {
  std::function_ptr<int(std::function_ptr<int(int&)>)> p{apply};
  std::function_ptr<int(int&)> q{read};
  return through(p, q);
}
)",
                [](Facts &facts) {
                  facts.schemes.instance = [&](const SemanticType &type,
                                               RegionTypes &result) {
                    if (type.kind != Kind::FunctionSignature ||
                        type.arguments.size() != 2 ||
                        type.arguments[1].kind != Kind::Class)
                      return;
                    result.types.front()
                        .arguments[1]
                        .arguments.front()
                        .arguments[1]
                        .regions.front() = staticSchemeRegion;
                    ++facts.changes;
                  };
                });
}

} // namespace
