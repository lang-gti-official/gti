// Expression requirements inherit the complete names and overloads of their
// exact sealed catalog without copying every visible namespace.
#include "gti/frontend.h"
#include "unit_test.h"

#include <stdexcept>

GTI_UNIT_TEST(requirement_namespace_reuse) {
  lang::FrontendWorkMetrics work;
  lang::FrontendOptions options;
  options.workMetrics = &work;
  const auto checked =
      lang::Frontend(options).analyze("requirement-namespace.gti", R"GTI(
struct Number { Number() = default; };
int measure(Number& value) { return 1; }
bool measure(bool value) { return value; }
concept Measured<T> = requires(T& value) { { measure(value) } -> int; };
int read<T>(T& value) requires Measured<T> { return measure(value); }
int main() { Number value{}; return read(value); }
)GTI");
  if (!checked.canGenerateCode() || !work.semanticQueryNamespaceReuses)
    throw std::runtime_error(
        "a sealed requirement worker must resolve the correct overload without "
        "rebuilding its namespace indexes");
  if (!work.semanticQueryNamespaceShares)
    throw std::runtime_error(
        "sealed probes copied all namespace symbols before lookup");
  return 0;
}
