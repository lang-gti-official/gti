A value that holds a `std::thread` or a `std::mutex` of borrow-free data no
longer counts as possibly holding a borrow when it is read through a stored
reference after a local borrow has ended. Such reads, as in a render pass
that swaps `this.runtime.live` into a thread-local pass, were rejected with
GTI-S2017 ("Cannot use a borrowed value after its owner or retained
dependency has become unavailable") whenever any type reachable from the
value, such as a closure's captured state, owned a thread or a mutex. A
thread's worker owns a transfer-safe task, and a mutex holds only its
element, so a mutex of a view is still treated as holding a borrow.
