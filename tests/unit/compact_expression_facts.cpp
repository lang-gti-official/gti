// Shared token source names survive lexer reuse, and compact arithmetic facts
// preserve the exact GTI and native C scalar identities through IR lowering.
#include "gti/lexer.h"
#include "gti/semantic_core.h"
#include "unit_test.h"

#include <stdexcept>

GTI_UNIT_TEST(token_source_name_storage) {
  using namespace lang;
  const std::string path = "/workspace/src/a-source-with-a-long-filename.gti";
  Lexer lexer;
  const auto tokens = lexer.scan("int value = 1;", path);
  const Token copy = tokens.at(1);
  const auto independent = lexer.scan("int other;", path);
  lexer.scan("int third;", "third.gti");
  if (&tokens.front().source.text() != &copy.source.text() ||
      copy.source.text() != path || copy.source != independent.front().source ||
      !Token{}.source.text().empty())
    throw std::runtime_error("lost shared token source identity");
  return 0;
}

GTI_UNIT_TEST(compact_update_arithmetic_domain) {
  using namespace lang;
  static_assert(sizeof(ExpressionInfo) < 2 * sizeof(SemanticType));
  SemanticType native = SemanticType::Int64;
  native.nativeCScalar = NativeCScalarKind::LongLong;
  const auto result = UpdateArithmeticDomain::from(native);
  const auto symbolic = SemanticType::typeParameter(42);
  if (UpdateArithmeticDomain::from(symbolic).type() != symbolic ||
      result != UpdateArithmeticDomain::from(native) ||
      result.type() != native ||
      result == UpdateArithmeticDomain::from(SemanticType::Int64) ||
      UpdateArithmeticDomain{}.type() != SemanticType::Unknown)
    throw std::runtime_error("lost the arithmetic domain of a place update");
  return 0;
}
