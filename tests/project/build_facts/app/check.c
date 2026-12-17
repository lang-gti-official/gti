#include <string.h>
#if defined(LOCAL) || defined(EXPLICIT)
#error dependency flags leaked into client
#endif
#if defined(GTI_BUILD_DEBUG) && defined(CLIENT) && GTI_BUILD_OPTIMIZATION == 1
#define EXPECTED "dev"
#elif defined(GTI_BUILD_RELEASE) && !defined(CLIENT) &&                        \
    GTI_BUILD_OPTIMIZATION == 3
#define EXPECTED "release"
#elif defined(GTI_BUILD_DEBUG_INFO) && GTI_BUILD_OPTIMIZATION == 2
#define EXPECTED "instrumented"
#else
#error wrong native profile
#endif
int native_facts(void) {
  if (strcmp(GTI_BUILD_PROFILE, EXPECTED))
    return 42;
#ifdef GTI_BUILD_TEST
  return 10;
#else
  return 0;
#endif
}
