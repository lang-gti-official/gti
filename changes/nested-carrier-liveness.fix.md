A reference stored inside a nested by-value carrier now keeps its source
borrowed until its last use. Before this fix, in `Pack p{Keep(s.data)};
s.data.clear(); return int(p.inner.v.size());`, the carrier's borrow ended
after construction, so the source could be cleared, replaced or written
while the stored reference was still in use. GTI now rejects these programs
with `GTI-S2017` at any nesting depth, through methods, fields, helpers,
aliases, moves, loops, lambdas, interfaces and carriers that store
references to carriers. A use that comes before the change still compiles.
