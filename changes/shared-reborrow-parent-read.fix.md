A mutable reference to a borrow carrier stays readable while a shared
reference taken through it is live. With `Holder& p = view.peek();` live
through `mut View& view`, reads such as `view.h.count()`, `view.tag`, another
`view.peek()` or `View& shell = view` were rejected with GTI-S2017 and are now
accepted, as are read-only methods that return a reference, such as
`c.own_count()`, while a shared `T&<o>` result of the same carrier is live.
Writes, mutable methods, mutable reborrows, moves and passing the carrier to a
`mut` parameter while the shared reference is live are still rejected. A
read-only result of a `mut` method, or a reference derived from it, is not a
shared reference here: while it is live the carrier still admits no reads.
