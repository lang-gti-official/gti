# Experimental environment comparison

Run `python3 benchmarks/environments/baseline.py /absolute/path/to/gti` from
this checkout for both binaries. The harness builds ordinary unannotated
two-target applications on macOS. Each sample starts in a fresh project,
builds the same target again, then edits the body and rebuilds. Each resulting
binary must print the expected role. Clean refers to project outputs and
does not flush system caches. Times include the compiler process and exclude
running the product.

The baseline was built from 2aae5d9c247f6eba3310dd9c4721435ac96833d2 with
CMake, Ninja, Release and Homebrew LLVM 23.1.2 on arm64 macOS. Project builds
use the default dev profile at -O0. Three repetitions per target across
desktop, server, hardware and simulator gave twelve samples per condition.

| Compiler | Clean median (ms) | Warm median (ms) | Edited median (ms) |
| --- | ---: | ---: | ---: |
| Parent | 140.42 | 44.05 | 89.53 |
| Experimental | 139.81 | 44.29 | 92.09 |

The original driver combines package, profile, target and CLI flags, resolves
the package graph before target selection and builds executables by target
name under the selected profile and machine triple. Preserve these defaults
for projects without environment selection. Use the same resolver for named
and explicit plans, select active aliases before script planning and carry
the immutable role separately from user-definable flags.

The initial experimental run changed the medians by −0.61 ms, +0.24 ms
and +2.56 ms respectively. The 2.86% edited-build increase on this small
sample warrants watching. These measurements do not isolate a cause or
establish performance on larger applications.

## End-to-end review

Run these commands after building the Release compiler and the test runner.

```sh
build/gti-test tests/project/environment_pairs tests/project/environment_annotations tests/ui/environment tests/project/scoped_configuration_defines
ctest --test-dir build -R '^(project_model|lsp_project_facts|lsp_configuration|module_navigation_lsp|source_modules_runtime)$' --output-on-failure
build/gti_unit_tests --test package_registry_model
python3 scripts/validation_checks.py smoke --build build
```

The paired fixture builds four independent native host executables. It checks
normalized explicit and preset plans, parallel builds, exclusive adapter
dependencies, missing role-specific strings, a cross-boundary call, a denied
capability, warm reuse, a changed program and report replay. The hardware
role uses a host adapter. There is no board, service transport or generated
client binding in this experiment. Those integration concerns belong to
subsequent framework work. The annotation fixture separately exercises
shared declarations, reflection, generics, overloads and module availability.
