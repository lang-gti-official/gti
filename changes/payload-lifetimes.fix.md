A function could return or store a payload enum that holds a reference to its
parameter's own storage while its signature promised the longer lifetime of what
that parameter borrows, as in
`Slot<a> make<lifetime a>(Own<a>& own) { return Slot<_>::some(own.count); }`.
The caller could then change or end the owner and read a wrong value. This is
now `GTI-S2127`, as it already was for a class. It also holds for such a value
inside another type, as in `Option<Slot<a>>`, for an enum behind an alias that
reorders or repeats its lifetimes, as `using Flip<lifetime a, lifetime b> =
Both<b, a>`, and for a `std::pair` made by
`std::make_pair`. Write the lifetime of the borrow, `Own<a>&<b> own`, and return
`Slot<b>`. That compiles, but if `Own` stores a reference of its own, the
compiler still accepts a caller that changes the object while the enum is used
(#1530). Return the reference instead, `int& own_ref(Own& own)`, and store it in
a class that the caller builds; such a caller is then rejected. An enum built
from that reference stops with an internal compiler error for now (#1542).
