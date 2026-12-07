Development builds of projects link standard-library functions that were
compiled with the toolchain instead of checking and compiling them in every
project and library. A standard library other than the toolchain's own, and
optimized, debug and test builds, still compile it from source.
