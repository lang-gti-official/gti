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
while the new carrier is in use. When the source is behind a reference
parameter, the one-level form `Keep k{s.data}; Keep b{k.v};` no longer stops
with an internal compiler error (`GTI-B0001`).
