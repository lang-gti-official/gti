After an edit, a development build with the LLVM backend compiles only the
functions that the edit affects and links them with the rest of the previous
build. Most edits to functions, methods and constructors qualify, including
adding, renaming or removing a function. Any other edit compiles the program as
before. `gti build --verbose` says which happened and why.
