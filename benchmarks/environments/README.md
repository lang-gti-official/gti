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

The original driver combines package, profile, target and CLI flags, resolves
the package graph before target selection and builds executables by target
name under the selected profile and machine triple. Preserve these defaults
for projects without environment selection. Use the same resolver for named
and explicit plans, select active aliases before script planning and carry
the immutable role separately from user-definable flags.
