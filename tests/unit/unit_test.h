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
// GTI_NATIVE_BORROW_CHECK=1 makes the new borrow checker decide in every case.
// A case about the checkers themselves, such as what the new one reports or
// where it differs from the earlier one, declares itself with
// GTI_UNIT_TEST_OWN_CHECK: it starts in reporting mode whatever the environment
// says, and asks for the new checker's decision through FrontendOptions. A
// callback of FrontendOptions needs this, because no analysis with one can
// admit a program. A case that only looks at a valid program uses
// analyzeAdmitted (native_check_test_support.h) instead.
//
// Outside the gti_unit_tests target (GTI_UNIT_TESTS_RUNNER undefined) a case
// is the file's `main`, so a one-case file can still be compiled on its own,
// as the installed-library smoke and the native cthread harnesses do.
#pragma once

#if !defined(GTI_UNIT_TESTS_RUNNER)

#define GTI_UNIT_TEST(name)                                                    \
  int main([[maybe_unused]] int argc, [[maybe_unused]] char **argv)
#define GTI_UNIT_TEST_OWN_ENGINE(name) GTI_UNIT_TEST(name)
#define GTI_UNIT_TEST_OWN_CHECK(name) GTI_UNIT_TEST(name)

#else

namespace gti_unit {

using CaseFunction = int (*)(int argc, char **argv);

enum class Own { Nothing, Engine, Check };

struct Registration {
  Registration(const char *name, const char *file, CaseFunction function,
               Own own);
};

} // namespace gti_unit

#define GTI_UNIT_TEST_CASE(name, own)                                          \
  static int gti_unit_case_##name(int argc, char **argv);                      \
  static const ::gti_unit::Registration gti_unit_registration_##name(          \
      #name, __FILE__, gti_unit_case_##name, ::gti_unit::Own::own);            \
  static int gti_unit_case_##name([[maybe_unused]] int argc,                   \
                                  [[maybe_unused]] char **argv)
#define GTI_UNIT_TEST(name) GTI_UNIT_TEST_CASE(name, Nothing)
#define GTI_UNIT_TEST_OWN_ENGINE(name) GTI_UNIT_TEST_CASE(name, Engine)
#define GTI_UNIT_TEST_OWN_CHECK(name) GTI_UNIT_TEST_CASE(name, Check)

#endif
