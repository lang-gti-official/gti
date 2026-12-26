`warning[GTI-S2096]` no longer reports a `mut` fixed array as never used
mutably when a range-for iterates it with a `mut` element reference, such as
`for (mut T& element : array)`. Removing that `mut` would make the loop
invalid, so the binding is now counted as used mutably, as it already was for
`std::vector`.
