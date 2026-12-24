// Only a mutable field is writable, and the exclusive loan ends at the
// full-expression boundary even if the assignment itself has completed.
#include "gti/frontend.h"
#include "unit_test.h"

#include <string>

GTI_UNIT_TEST(temporary_guard_field_assignment) {
  const auto check = [](const std::string &body) {
    return lang::Frontend().analyze("writer.gti", R"(
struct Counter {
  mut int value = 0;
  int fixed = 0;
  Counter() = default;
};
class Writer {
  mut Counter& counter;
public:
  Writer(mut Counter& counter) : counter(counter) {}
  Writer(Writer& other) = delete;
  Writer(Writer&& other) = default;
  Counter&<this> operator->() { return this.counter; }
  mut Counter&<this> operator->() mut { return this.counter; }
  ~Writer() {}
};
Writer write(mut Counter& counter) { return Writer(counter); }
int main() {
  mut Counter counter{};
)" + body + "}");
  };
  if (!check("write(counter)->value = 1; return counter.value;")
           .canGenerateCode())
    return 1;
  auto conflict = check("return (write(counter)->value = 1) + counter.value;");
  if (conflict.diagnostics.size() != 1 ||
      conflict.diagnostics.front().code != "GTI-S2017")
    return 2;
  auto immutable = check("write(counter)->fixed = 1; return 0;");
  if (immutable.diagnostics.size() != 1 ||
      immutable.diagnostics.front().code != "GTI-S2000")
    return 3;
  return 0;
}
