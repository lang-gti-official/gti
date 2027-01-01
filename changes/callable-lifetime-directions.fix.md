With the new borrow checker (`GTI_NATIVE_BORROW_CHECK=1`), a function pointer
that takes a borrow for one lifetime can be used where one for a longer lifetime
is named, and one that returns a borrow where a shorter one is named, as in
Rust. A requirement such as `requires outlives<F, static>` now counts for the
lifetimes in the signature of a callable: where `F` is behind a `mut` reference,
in a cell or written out, it was dropped.
