A view taken from an array or vector of views that borrow different owners
now keeps every one of those owners borrowed. Before, after
`std::string_view e = a[0]; std::string_view r = e.substr(0, 3);` the
compiler accepted moving, reassigning or appending to an owner while `r` was
still in use, and `r` then read freed memory. The same happened when the
element came from a class's array or vector field, directly or through a
reference to the object (`e = box.a[0]`). These programs are now rejected
(GTI-S2017).

Calling a view method on such an element directly (`a[0].substr(0, 1)`,
`list[1u64].substr(0, 2)`, `box.a[0].substr(0, 2)`) no longer fails with an
internal compiler error (GTI-B0001), including in `constexpr` functions. The
result borrows the owners, not the array, so it may outlive the array and the
array's elements may be reassigned while it is in use.
