A subscript store whose right operand copies a class out of the same
container, such as `values[0] = keep(values[0])`, no longer fails with an
internal compiler error ("two-phase loan activates while overlapping loan
remains live").
