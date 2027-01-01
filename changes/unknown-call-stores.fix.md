A call whose stores the borrow checker cannot yet place no longer counts as storing nothing. Before, these calls could keep a borrow from a sink in the sink's container without the checker noticing, and reading the guard afterwards read freed storage:

- a recursive call, direct or mutual, made while its function's or lambda's own stores are still being worked out;
- a lambda call inside a function that stores into the caller's reach;
- a call whose `mut` reference argument names storage without carrying a loan, such as `K<_> k{out, held}` with a constructor that pushes a holder of a `T&` into `out`: the checker placed the holder's borrow only where the holder's own referent lives, not in `out`;
- a constructor call through a member or base of the new object that holds a `mut` reference to a sink, such as `this.inner.y.flush()`.

Each now keeps the owners of its `mut` sink arguments borrowed (GTI-S2017). A recursive function or lambda that stores nothing is still accepted. A store that an override makes, called through an interface reference, is not covered (#1422).
