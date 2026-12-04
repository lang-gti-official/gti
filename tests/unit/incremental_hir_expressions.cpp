// Restoring HIR expression ownership requires the same roots and value edges.
#include "gti/hir.h"
#include "gti/hir_expression_cache.h"
#include "unit_test.h"

GTI_UNIT_TEST(incremental_hir_expression_inputs) {
  using namespace lang;
  HirBody body;
  body.values.resize(3);
  for (std::size_t i = 0; i < body.values.size(); ++i)
    body.values[i].id = i + 1;
  body.values[2].operands = {1};
  body.values[2].receiver = 2;
  body.fullExpressions.push_back({.id = 1, .roots = {3}});
  HirExpressionCache seed;
  const auto key = seed.key(body);
  if (key.empty())
    return 1;
  for (auto &value : body.values)
    value.fullExpression = 1;
  seed.remember(key, body);
  for (auto &value : body.values)
    value.fullExpression = 0;
  HirExpressionCache warm;
  auto bytes = seed.snapshot();
  warm.restore(bytes);
  if (!warm.apply(warm.key(body), body) || warm.restoredHits() != 1)
    return 1;
  for (auto &value : body.values) {
    if (value.fullExpression != 1)
      return 1;
    value.fullExpression = 0;
  }
  body.values[2].receiver.reset();
  if (warm.apply(warm.key(body), body))
    return 1;
  body.values[2].receiver = 2;
  body.fullExpressions[0].roots = {1};
  if (warm.apply(warm.key(body), body))
    return 1;
  HirExpressionCache broken;
  bytes.pop_back();
  broken.restore(bytes);
  return broken.apply(key, body) ? 1 : 0;
}
