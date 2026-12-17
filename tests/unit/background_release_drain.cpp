// Stopping background release destroys every queued value before process
// shutdown.
#include "gti/background_release.h"
#include "unit_test.h"

#include <atomic>
#include <memory>

GTI_UNIT_TEST(background_release_drains_on_stop) {
  std::atomic<int> destroyed = 0;
  lang::BackgroundRelease::start();
  for (int index = 0; index < 256; ++index) {
    lang::BackgroundRelease::release(
        std::shared_ptr<int>(new int(index), [&destroyed](int *value) {
          delete value;
          ++destroyed;
        }));
  }
  lang::BackgroundRelease::stop();
  return destroyed == 256 ? 0 : 1;
}
