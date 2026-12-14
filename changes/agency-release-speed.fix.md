Release builds can reuse precompiled standard-library functions and checked dependency code when the toolchain also includes standard-library module bundles.
LLVM can start optimizing application code while libraries finish generating machine code. Checking borrows at branch joins also avoids repeated copies of the function being compiled.
