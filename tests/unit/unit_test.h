// gti_unit_tests: C++ unit tests of library code (runtime, driver, LLVM
// passes, formatter) that does not need a GTI program. Every `.cpp` in
// tests/unit is linked into one executable; a file declares its cases with
// GTI_UNIT_TEST(name) { ... return 0; } and needs no CMake edit.
//
// A case returns 0 to pass, 77 to skip, anything else to fail; it may also
// exit, abort or crash, because each case runs in its own child process. A
// case receives the executable as argv[0] plus any arguments given after
// `--test NAME --`. When a case re-executes argv[0], the child runs the same
// case again with the new arguments.
//
// Procedural macros run on the compiler's default engine, as in gti. A case
// about the engines themselves, or about the interpreter, declares itself with
// GTI_UNIT_TEST_OWN_ENGINE: it starts as the compiler library does, with the
// interpreter and nothing installed, and may install an engine.
//
// Outside the gti_unit_tests target (GTI_UNIT_TESTS_RUNNER undefined) a case
// is the file's `main`, so a one-case file can still be compiled on its own,
// as the installed-library smoke and the native cthread harnesses do.
#pragma once

#include <cstdlib>

namespace gti_unit {
// Runs the rest of the case with the borrow check before RFC 0021. Only for a
// case whose subject the native check does not have, which `reason` names:
// delete such a case together with that subject.
inline void useEarlierBorrowCheck([[maybe_unused]] const char *reason) {
  setenv("GTI_NATIVE_BORROW_CHECK", "0", 1);
}
} // namespace gti_unit

#if !defined(GTI_UNIT_TESTS_RUNNER)

#define GTI_UNIT_TEST(name)                                                    \
  int main([[maybe_unused]] int argc, [[maybe_unused]] char **argv)
#define GTI_UNIT_TEST_OWN_ENGINE(name) GTI_UNIT_TEST(name)

#else

namespace gti_unit {

using CaseFunction = int (*)(int argc, char **argv);

struct Registration {
  Registration(const char *name, const char *file, CaseFunction function,
               bool ownEngine = false);
};

} // namespace gti_unit

#define GTI_UNIT_TEST_CASE(name, own_engine)                                   \
  static int gti_unit_case_##name(int argc, char **argv);                      \
  static const ::gti_unit::Registration gti_unit_registration_##name(          \
      #name, __FILE__, gti_unit_case_##name, own_engine);                      \
  static int gti_unit_case_##name([[maybe_unused]] int argc,                   \
                                  [[maybe_unused]] char **argv)
#define GTI_UNIT_TEST(name) GTI_UNIT_TEST_CASE(name, false)
#define GTI_UNIT_TEST_OWN_ENGINE(name) GTI_UNIT_TEST_CASE(name, true)

#endif
