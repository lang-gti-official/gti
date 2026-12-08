// Dropping unused package code keeps the program's own symbols that nothing
// refers to.
#ifdef __APPLE__
#include <dlfcn.h>
int found_by_name(void) { return 1; }
int own_symbols(void) { return dlsym(RTLD_DEFAULT, "found_by_name") != 0; }
#else
int found_by_section __attribute__((section("own_symbols_set"))) = 1;
extern int __start_own_symbols_set[], __stop_own_symbols_set[];
int own_symbols(void) {
  return __stop_own_symbols_set - __start_own_symbols_set;
}
#endif
