// Byte pressure can drop tree ownership while a snapshot still owns every
// declaration.
#include "gti/frontend_cache.h"
#include "unit_test.h"

#include <iostream>

GTI_UNIT_TEST(live_parsed_unit) {
  lang::FrontendCache cache(
      {.maximumEntries = 3, .maximumEstimatedBytes = 4096});
  lang::FrontendUnitCacheKey key{.canonicalPath = "shared.gti",
                                 .sourceGeneration = 1,
                                 .sourceDigest = 2,
                                 .syntaxDigest = 3,
                                 .dependencyDigest = 4};
  auto first = std::make_shared<lang::EmptyStmt>(lang::Token{});
  auto last = std::make_shared<lang::EmptyStmt>(lang::Token{});
  auto names = std::make_shared<lang::LifetimeNames>();
  auto store = [&] {
    cache.storeParsed(key, 8192,
                      {.declarations = {first, last}, .lifetimeNames = names});
  };
  store();
  {
    auto hit = cache.lookupParsed(key);
    if (!hit || hit->declarations != lang::StmtList{first, last} ||
        hit->lifetimeNames != names || cache.stats().estimatedBytes > 4096) {
      std::cerr
          << "A live parse should keep its complete identity within budget.\n";
      return 1;
    }
  }
  auto changed = key;
  ++changed.dependencyDigest;
  if (cache.lookupParsed(changed))
    return 1;
  cache.invalidate(key.canonicalPath);
  if (cache.lookupParsed(key))
    return 1;
  store();
  names.reset();
  if (cache.lookupParsed(key)) {
    std::cerr << "A parse cannot outlive the lifetime names it needs.\n";
    return 1;
  }
  store();
  std::weak_ptr<lang::Stmt> released = last;
  last.reset();
  if (!released.expired() || cache.lookupParsed(key)) {
    std::cerr << "A missing declaration must force a full parse.\n";
    return 1;
  }
  return 0;
}
