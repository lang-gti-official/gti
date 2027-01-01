Fix an internal compiler error when moving a named reference-bearing enum
returned by a function into another enum. The nested payload retains its
checked owner, access permissions, field paths and active-variant conditions.
