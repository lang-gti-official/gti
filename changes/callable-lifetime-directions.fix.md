With the new borrow checker (`GTI_NATIVE_BORROW_CHECK=1`), a function pointer
that takes a borrow for one lifetime can be used where one for a longer lifetime
is named, and one that returns a borrow where a shorter one is named, as in
Rust. Three wrong forms are errors now. A requirement such as
`requires outlives<F, static>` did not count the lifetimes in the signature of a
callable `F` behind a `mut` reference, in a cell or written out. Nor did it
count one in the parameter of a parameter. And a `std::function` whose argument
is a callable for any lifetime could be used as one whose argument takes only
`static` borrows.
