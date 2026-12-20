A reference stored inside a nested by-value carrier now keeps its source
borrowed until its last use. Before this fix, in `Pack p{Keep(s.data)};
s.data.clear(); return int(p.inner.v.size());`, the carrier's borrow ended
after construction, so the source could be cleared, replaced or written
while the stored reference was still in use. GTI now rejects these programs
with `GTI-S2017` at any nesting depth, through methods, fields, helpers,
aliases, moves, loops, lambdas, interfaces and carriers that store
references to carriers. A use that comes before the change still compiles.

A carrier built from a reference stored inside another carrier, as in
`Pack p{Keep(s.data)}; Keep b{p.inner.v};`, also keeps the source borrowed
while the new carrier is in use: passed by reference or by value, through
its method, copied, captured by a lambda, stored in a vector, or used to
build another carrier. Before, `s.data.clear(); return total(b);` after
those two lines compiled and read freed memory. A reference obtained
through such a carrier keeps the source borrowed too: with
`Pack p{Keep(s.rows[0])}`, binding `int& e = b.v[0];`, replacing `s.rows` and
then returning `e` compiled before. So did keeping a view of such an element
in a vector, or capturing it in a lambda, and using that after replacing
`s.rows`, including when the reference was declared in an inner block or a
branch. An element read through `b` while `b` is live, followed by a change of
the rows, now compiles when the rows belong to a local as well as to a
reference parameter. When the source is behind a reference parameter,
the one-level form `Keep k{s.data}; Keep b{k.v};` no longer stops with an
internal compiler error (`GTI-B0001`).

A lambda that captures a carrier by `mut&` now conflicts with a reference
read through a reference the carrier stores. With `C1` storing `mut Holder&
r`, `auto& e = c1.r.n;` followed by a lambda `[mut &c1]` that sets
`c1.get().n = 5` compiled, and the call changed `e`'s value while `e` was
still in use, although writing `c1.get().n` directly, or through `mut C1& rc =
c1`, was rejected. GTI now rejects the capture with `GTI-S2017`, whether the
lambda is called directly, moved and called later, passed to a function,
wrapped in a `std::function_ref` or called from another lambda. A read-only
capture `[&c1]` stays valid while such a reference read through `c1` is
live, unless that reference is mutable.
