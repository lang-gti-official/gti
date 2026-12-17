// Dropping unused package code keeps the program's own symbols that nothing
// refers to.
#include <dlfcn.h>
int found_by_name(void) { return 1; }
static int by_name(void) {
  return dlsym(dlopen(0, RTLD_NOW), "found_by_name") != 0;
}
#ifdef __APPLE__
int own_symbols(void) { return by_name(); }
#else
int found_by_section __attribute__((section("own_symbols_set"))) = 1;
extern int __start_own_symbols_set[], __stop_own_symbols_set[];
int own_symbols(void) {
  return by_name() && __stop_own_symbols_set - __start_own_symbols_set == 1;
}
#endif
