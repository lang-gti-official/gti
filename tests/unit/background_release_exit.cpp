// Process exit drains background release without leaving the queue allocation
// behind.
#include "gti/background_release.h"
#include "unit_test.h"

#include <memory>

GTI_UNIT_TEST(background_release_drains_at_exit) {
  lang::BackgroundRelease::start();
  for (int index = 0; index < 256; ++index)
    lang::BackgroundRelease::release(std::make_shared<int>(index));
  return 0;
}
