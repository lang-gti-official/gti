A function could return or store a payload enum that holds a reference to its
parameter's own storage while its signature promised the longer lifetime of what
that parameter borrows, as in
`Slot<a> make<lifetime a>(Own<a>& own) { return Slot<_>::some(own.count); }`.
The caller could then change or end the owner and read a wrong value. This is
now `GTI-S2127`, as it already was for a class. It also holds for such a value
inside another type, as in `Option<Slot<a>>`, and for a `std::pair` made by
`std::make_pair`. Write the lifetime of the borrow, `Own<a>&<b> own`, and return
`Slot<b>`.
