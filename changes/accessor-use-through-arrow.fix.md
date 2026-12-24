A read through `->`, as in `nodes[i]->left`, selects the read-only form of
each accessor on the way, also when `nodes` is mutable. So do the right
operand of a compound assignment, an index, and the subject of a `switch`
without payload patterns. A step that writes still selects the `mut` form.
