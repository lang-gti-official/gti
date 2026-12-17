Release builds can reuse precompiled standard-library functions and checked dependency code when the toolchain also includes standard-library module bundles.
LLVM can start optimizing application code while libraries finish generating machine code. Checking borrows at branch joins also avoids repeated copies of the function being compiled.
Project builds can check independent functions used by a procedural macro in parallel within the existing job limit.
GTI reuses verified public submodules and matching in-package macro expansions even when the application also imports the package root. Dependencies imported only by a sibling module now have a stable source path for diagnostics.
