A mutating method call on one field of `this` can now borrow an enum-typed
field of a container element stored in another field, such as
`this.backend.inspect(this.entries[i].source)`. Previously this failed with an
internal compiler error ("failed to construct valid MIR for borrow checking.
overlapping call-duration reference operands include a mutable borrow").
