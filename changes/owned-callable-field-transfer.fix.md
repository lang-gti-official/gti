Fixed an LLVM backend error when moving a callable field out of an owned
record into a by-value argument, including when passing a listener to
`std::make_shared`.
