Fix an internal compiler error when a getter returns a stored `string_view` with
literal text and the result goes straight into a call, as in
`std::println("{}", x.get())` (#1531).
