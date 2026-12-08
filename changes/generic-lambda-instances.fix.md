A lambda written in a generic function, method or constructor keeps each
instance's own types wherever it is passed: stored in `std::function`,
`std::move_only_function` or another generic class, and beside another instance
of the same lambda. Such programs were rejected with a mismatch against an
unsubstituted type such as `mut T&`, or ended in an internal compiler error,
and a lambda passed on by a generic constructor could run another instance's
body. A failed `return` expression in a `void` function no longer also reports
that the function cannot return a value.
