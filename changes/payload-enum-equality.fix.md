`==` and `!=` on an enum with payload cases now compare the values: equal when
both have the same case and each field is equal by its own `==`. Before, `==`
was always false, or an internal compiler error for a move-only enum, and a
constant expression could not use it. Comparing an enum with a field whose type
has no usable `==` is now an error that names the field, and
`std::equality_comparable` agrees. Comparing two closures, which compared the
addresses of their storage, is now an error.
