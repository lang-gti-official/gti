A call whose stores the borrow checker cannot yet place no longer counts as storing nothing. Before, these calls could keep a borrow from a sink in the sink's container without the checker noticing, and reading the guard afterwards read freed storage:

- a recursive call, direct or mutual, made while its function's, constructor's or lambda's own stores are still being worked out;
- a lambda or override call inside a function that stores into the caller's reach;
- a call whose `mut` reference argument names storage without carrying a loan, such as `K<_> k{out, held}` with a constructor that pushes a holder of a `T&` into `out`: the checker placed the holder's borrow only where the holder's own referent lives, not in `out`;
- a constructor call through a field of the new object, such as `this.y.flush()` or `this.go()`, where the field holds a `mut` reference to a sink, directly, in a nested member or in a base.

Each now keeps the owners of its `mut` sink arguments borrowed (GTI-S2017). A recursive function or lambda that stores nothing is still accepted.
