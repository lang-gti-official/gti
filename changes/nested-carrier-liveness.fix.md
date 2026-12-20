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
