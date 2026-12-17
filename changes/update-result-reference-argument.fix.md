Passing `x++`, `++x`, `x += n` or `x = v` straight to a function that takes the
argument by read-only reference, such as `std::println("{}", x++)`, no longer
stops with internal compiler error GTI-B0001. The argument is the old value for
`x++` and the new value otherwise, and `x` is updated once.
