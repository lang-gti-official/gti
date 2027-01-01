# gti-test: the directory-walking test runner. One `.gti` file under
# tests/ui is one test; adding a test touches no registration. See
# tests/ui/README.md and docs/plans/archive/test-suite-redesign.md.
add_executable(gti-test
  "${PROJECT_SOURCE_DIR}/tests/runner/main.cpp"
  "${PROJECT_SOURCE_DIR}/tests/runner/execute.cpp"
  "${PROJECT_SOURCE_DIR}/tests/runner/snapshot.cpp"
  "${PROJECT_SOURCE_DIR}/tests/runner/lsp.cpp"
  "${PROJECT_SOURCE_DIR}/tests/runner/project.cpp"
  "${PROJECT_SOURCE_DIR}/tests/runner/test_file.cpp"
  "${PROJECT_SOURCE_DIR}/tests/unit/region_choice.cpp")
target_link_libraries(gti-test PRIVATE gti_driver)
# Workers end with _exit; under source coverage they write their profile
# first, so in-process cases count (docs/architecture/verification.md).
if(GTI_ENABLE_SOURCE_COVERAGE)
  target_compile_definitions(gti-test PRIVATE GTI_SOURCE_COVERAGE)
endif()
target_include_directories(gti-test SYSTEM PRIVATE ${GTI_LLVM_INCLUDE_DIRS})
# --isolate runs the sibling `gti`.
add_dependencies(gti-test gti)
# LSP tests drive the sibling `gti_lsp`.
if(TARGET gti_lsp)
  add_dependencies(gti-test gti_lsp)
endif()

# CI sets this so every gti-test entry below also writes a per-case JUnit
# report, <directory>/<entry>.xml; the workflows upload it. Empty: none.
set(GTI_TEST_REPORT_DIRECTORY "" CACHE PATH
  "Directory for the gti-test entries' per-case JUnit reports (CI)")
function(gti_test_report name out)
  if(GTI_TEST_REPORT_DIRECTORY)
    set(${out} --junit "${GTI_TEST_REPORT_DIRECTORY}/${name}.xml" PARENT_SCOPE)
  else()
    set(${out} "" PARENT_SCOPE)
  endif()
endfunction()

# Per-test limits are CPU seconds measured on a fast development machine and
# doubled here. Hosted runners are slower than that allows (about 3.3x on
# Linux, 2.5x on macOS), so pull-request and merge-queue CI configures
# GTI_TEST_TIMEOUT_SCALE=2 and full validation 3; sanitizer or other slow
# trees scale every bound further.
# (TestThroughput.cmake defines the cache entry after this file and also
# multiplies each entry's TIMEOUT below by it.)
set(gti_test_timeout_scale "${GTI_TEST_TIMEOUT_SCALE}")
if(NOT gti_test_timeout_scale MATCHES "^[1-9][0-9]*$")
  set(gti_test_timeout_scale 1)
endif()
math(EXPR gti_test_time_scale "2 * ${gti_test_timeout_scale}")

# CTest reserves processors for each nested worker pool. Keep the pool and
# reservation within the same budget that CI computed for this runner.
set(gti_test_workers 4)
if("$ENV{GTI_TEST_JOBS}" MATCHES "^[1-9][0-9]*$" AND
   "$ENV{GTI_TEST_JOBS}" LESS gti_test_workers)
  set(gti_test_workers "$ENV{GTI_TEST_JOBS}")
endif()

# The per-commit gti-test entries, all named gti_test_ui*, so `ctest -R
# '^gti_test_ui'` runs every tests/ui, tests/project and tests/lsp case and
# CI's gate selects them with one pattern. One entry for the whole tree
# outgrew a 600 s bound on 4-vCPU hosted runners (about 2.5x slower than a
# development machine), so tests/ui is sharded; each entry stays near a
# minute locally and its bound only catches hangs.
# - gti_test_ui: the runner's self-test, `--tidy` over every root, and the
#   tests/project and tests/lsp cases. Validation blocks cite this name.
#   Those are whole builds: with two workers the entry needs 540-600 s, so its
#   bound is higher than that of the shards.
# - gti_test_ui_<i>: shard i of tests/ui (`gti-test --shard i/N`, by a stable
#   hash of the path). Raise gti_test_ui_shards when a shard nears two
#   minutes locally. At 6,800 files four shards took 118-137 s each locally
#   and hosted macOS runs about 3x slower, near the 600 s bound; eight keep
#   each shard near a minute locally.
set(gti_test_ui_shards 8)
gti_test_report(gti_test_ui gti_test_ui_report)
add_test(NAME gti_test_ui
  COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/runner/check.py"
    $<TARGET_FILE:gti-test> --jobs ${gti_test_workers} --without-ui ${gti_test_ui_report})
set_tests_properties(gti_test_ui PROPERTIES PROCESSORS ${gti_test_workers} TIMEOUT 900
  ENVIRONMENT "GTI_TEST_TIME_SCALE=${gti_test_time_scale}")
foreach(gti_test_ui_shard RANGE 1 ${gti_test_ui_shards})
  set(gti_test_ui_name gti_test_ui_${gti_test_ui_shard})
  gti_test_report(${gti_test_ui_name} gti_test_ui_shard_report)
  add_test(NAME ${gti_test_ui_name}
    COMMAND gti-test "${PROJECT_SOURCE_DIR}/tests/ui"
      --shard ${gti_test_ui_shard}/${gti_test_ui_shards} --jobs ${gti_test_workers}
      ${gti_test_ui_shard_report})
  set_tests_properties(${gti_test_ui_name} PROPERTIES PROCESSORS ${gti_test_workers} TIMEOUT 600
    ENVIRONMENT "GTI_TEST_TIME_SCALE=${gti_test_time_scale};GTI_TEST_LAST_RUN=${CMAKE_CURRENT_BINARY_DIR}/${gti_test_ui_name}.last-run")
  # The seeded-bug measure's gate tier (suite-measures.yml) selects by label.
  set_property(TEST ${gti_test_ui_name} APPEND PROPERTY LABELS "gti-test-ui")
endforeach()

# Every single-file example (`examples/*.gti`) must analyse to verified MIR
# with no diagnostics: gti-test treats a directive-less file as check-pass.
# examples/gti-test.defaults holds the few per-example analysis options;
# imports of sibling directories (`import "demo/html.gti"`) are copied beside
# the case. Subdirectories hold project-style examples and those modules;
# project tests own them. Running and census belong to the slow tier's corpus
# tool.
file(GLOB gti_examples CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/examples/*.gti")
gti_test_report(gti_test_examples gti_test_examples_report)
add_test(NAME gti_test_examples
  COMMAND gti-test --root "${PROJECT_SOURCE_DIR}/examples" --jobs ${gti_test_workers}
    ${gti_test_examples_report} ${gti_examples})
# Examples are whole programs, several above the 2 s check budget; the scaled
# limit here only catches hangs.
math(EXPR gti_examples_time_scale "8 * ${gti_test_timeout_scale}")
set_tests_properties(gti_test_examples PROPERTIES PROCESSORS ${gti_test_workers}
  ENVIRONMENT "GTI_TEST_TIME_SCALE=${gti_examples_time_scale};GTI_TEST_LAST_RUN=${CMAKE_CURRENT_BINARY_DIR}/gti-test-examples.last-run")

# The daily slow tier's gti-test entries (TestThroughput.cmake labels them
# `slow`, so per-commit full validation leaves them to slow.yml):
# - gti_test_slow: every `//@ slow` test under tests/slow, at its 120 s limit.
# - gti_test_isolate: tests/ui with every case in a fresh `gti` process through
#   the real CLI. Per-commit runs share one analysed stdlib per worker, a path
#   users never take; this proves both paths agree.
# - gti_test_package: every single-file run test of tests/ui as a precompiled
#   library and a client calling it (`gti-test --package`), so each language
#   feature works, and stays precompiled, across a package boundary. Its JSON
#   report counts the library bodies each client compiled from source;
#   GTI_TEST_PACKAGE_COMPARE names an earlier report to hold them to.
gti_test_report(gti_test_slow gti_test_slow_report)
add_test(NAME gti_test_slow
  COMMAND gti-test "${PROJECT_SOURCE_DIR}/tests/slow" --jobs ${gti_test_workers}
    ${gti_test_slow_report})
set_tests_properties(gti_test_slow PROPERTIES PROCESSORS ${gti_test_workers} TIMEOUT 1800
  ENVIRONMENT "GTI_TEST_TIME_SCALE=${gti_test_time_scale};GTI_TEST_LAST_RUN=${CMAKE_CURRENT_BINARY_DIR}/gti-test-slow.last-run")
# - gti_unit_tests_slow: the RFC 0003 retained-storage unit cases over about
#   2 s each (forged and structural MIR checks over std-importing programs)
#   and the every-budget GTI_TRACE_MACRO_STEPS replay; gti_unit_tests_<i> skip
#   them unless GTI_UNIT_SLOW=1.
add_test(NAME gti_unit_tests_slow
  COMMAND gti_unit_tests --timeout 900
    --test macro_step_trace_every_budget
    --test ownerless_failure_snapshot_retention
    --test ownerless_generic_array_element_return_proof
    --test ownerless_inline_array_call_supplier_set
    --test ownerless_multiple_text_owners
    --test ownerless_owned_storage_borrowed_read
    --test ownerless_owned_storage_multiple_owners
    --test ownerless_owned_storage_multiple_records
    --test ownerless_owned_storage_read_wrapper
    --test ownerless_owned_storage_receiver_read
    --test ownerless_owned_storage_receiver_write
    --test ownerless_owned_storage_reference_argument
    --test ownerless_owned_storage_reference_receiver
    --test ownerless_replacement_dependency_verification
    --test ownerless_retaining_call_conditional_cleanup_proof
    --test ownerless_retaining_explicit_cleanup
    --test ownerless_retaining_local_cleanup
    --test ownerless_retaining_local_construction
    --test ownerless_retaining_named_callable_escape
    --test ownerless_retaining_store_contract_separation
    --test ownerless_retaining_store_effects_on_lowered_program
    --test ownerless_returned_text_retention
    --test replaced_record_and_pack_proofs
)
set_tests_properties(gti_unit_tests_slow PROPERTIES TIMEOUT 1800
  ENVIRONMENT "GTI_UNIT_SLOW=1;GTI_TEST_TIME_SCALE=${gti_test_time_scale}")
gti_test_report(gti_test_isolate gti_test_isolate_report)
add_test(NAME gti_test_isolate
  COMMAND gti-test "${PROJECT_SOURCE_DIR}/tests/ui" --isolate --jobs ${gti_test_workers}
    ${gti_test_isolate_report})
set_tests_properties(gti_test_isolate PROPERTIES PROCESSORS ${gti_test_workers} TIMEOUT 3600
  ENVIRONMENT "GTI_TEST_TIME_SCALE=${gti_test_time_scale};GTI_TEST_LAST_RUN=${CMAKE_CURRENT_BINARY_DIR}/gti-test-isolate.last-run")
gti_test_report(gti_test_package gti_test_package_report)
if(GTI_TEST_REPORT_DIRECTORY)
  list(APPEND gti_test_package_report
    --json "${GTI_TEST_REPORT_DIRECTORY}/gti_test_package.json")
endif()
add_test(NAME gti_test_package
  COMMAND gti-test "${PROJECT_SOURCE_DIR}/tests/ui" --package --jobs ${gti_test_workers}
    ${gti_test_package_report})
set_tests_properties(gti_test_package PROPERTIES PROCESSORS ${gti_test_workers} TIMEOUT 3600
  ENVIRONMENT "GTI_TEST_TIME_SCALE=${gti_test_time_scale};GTI_TEST_LAST_RUN=${CMAKE_CURRENT_BINARY_DIR}/gti-test-package.last-run")

# gti-corpus: one walk of the example corpus checking the whole-program
# analysis invariants (body-analysis order, trusted-body parity, instance
# reuse) per entry, with a JSON report. Slow tier only.
add_executable(gti-corpus "${PROJECT_SOURCE_DIR}/tests/corpus/gti_corpus.cpp")
target_link_libraries(gti-corpus PRIVATE gti_compiler)
add_test(NAME gti_corpus
  COMMAND gti-corpus --root "${PROJECT_SOURCE_DIR}" --jobs ${gti_test_workers}
          --json "${CMAKE_CURRENT_BINARY_DIR}/gti-corpus.json")
set_tests_properties(gti_corpus PROPERTIES TIMEOUT 7200 PROCESSORS ${gti_test_workers})

# gti_unit_tests: every tests/unit/*.cpp linked into one executable of C++
# unit tests of library code (runtime, driver, LLVM passes, formatter). A file
# declares GTI_UNIT_TEST cases (tests/unit/unit_test.h); adding one needs no
# CMake edit. `gti_unit_tests --list`, `--test NAME`.
file(GLOB gti_unit_sources CONFIGURE_DEPENDS
  "${PROJECT_SOURCE_DIR}/tests/unit/*.cpp")
add_executable(gti_unit_tests ${gti_unit_sources})
target_include_directories(gti_unit_tests PRIVATE
  "${PROJECT_SOURCE_DIR}/tests/unit" "${PROJECT_SOURCE_DIR}/runtime/src")
target_include_directories(gti_unit_tests SYSTEM PRIVATE ${GTI_LLVM_INCLUDE_DIRS})
target_compile_features(gti_unit_tests PRIVATE cxx_std_23)
target_compile_definitions(gti_unit_tests PRIVATE GTI_UNIT_TESTS_RUNNER)
target_link_libraries(gti_unit_tests PRIVATE
  gti_driver gti_llvm_backend gti_runtime Threads::Threads
  ${CMAKE_DL_LIBS})
# The embedding context checks are assertions.
set_source_files_properties(
  "${PROJECT_SOURCE_DIR}/tests/unit/runtime_embedding_tests.cpp"
  PROPERTIES COMPILE_OPTIONS "-UNDEBUG")
# These cases look into the analyzer, whose header needs the generated
# diagnostic registry.
set_source_files_properties(
  "${PROJECT_SOURCE_DIR}/tests/unit/procedural_omitted_refusal.cpp"
  "${PROJECT_SOURCE_DIR}/tests/unit/region_missing_bodies.cpp"
  PROPERTIES INCLUDE_DIRECTORIES "${PROJECT_BINARY_DIR}/generated")
# Isolated unit cases share the existing worker budget. Keep the direct
# invocation serial for debugging, mutation runs and the slow inventory.
set(gti_unit_workers 2)
if(DEFINED GTI_TEST_CASE_JOBS AND GTI_TEST_CASE_JOBS LESS gti_unit_workers)
  set(gti_unit_workers ${GTI_TEST_CASE_JOBS})
endif()
if(gti_test_workers LESS gti_unit_workers)
  set(gti_unit_workers ${gti_test_workers})
endif()
# gti_unit_tests_<i>: shard i of the cases (`gti_unit_tests --shard i/N`, by a
# stable hash of the name). All of them together needed 760 s on an idle
# development machine and 1030 s on a hosted Linux runner, against one limit of
# 900 s (1800 s there); a shard has that limit for a fifth of the cases. No
# entry is called gti_unit_tests: a pattern for that name must fail instead of
# running a part. A changed number
# of shards needs the names in tests/ci_darwin_tests.json and
# tests/ci_test_durations.json, which tests/ci_release_test.py compares.
set(gti_unit_test_shards 5)
# The instrumented library job needs a larger limit for each shard. Individual
# case limits still cover a stuck or excessively slow test.
set(GTI_UNIT_TEST_TIMEOUT "900" CACHE STRING "Unscaled time limit for each unit test shard")
if(NOT GTI_UNIT_TEST_TIMEOUT MATCHES "^[1-9][0-9]*$")
  message(FATAL_ERROR "GTI_UNIT_TEST_TIMEOUT must be a positive integer")
endif()
foreach(gti_unit_test_shard RANGE 1 ${gti_unit_test_shards})
  set(gti_unit_test_name gti_unit_tests_${gti_unit_test_shard})
  add_test(NAME ${gti_unit_test_name}
    COMMAND gti_unit_tests --shard ${gti_unit_test_shard}/${gti_unit_test_shards}
      --jobs ${gti_unit_workers})
  set_tests_properties(${gti_unit_test_name} PROPERTIES
    PROCESSORS ${gti_unit_workers} TIMEOUT "${GTI_UNIT_TEST_TIMEOUT}"
    ENVIRONMENT "GTI_TEST_TIME_SCALE=${gti_test_time_scale}")
endforeach()
