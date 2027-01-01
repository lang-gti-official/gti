An `operator=` that a class declares is now called for every assignment to an
object of that class. Before, an assignment to a field, an element or a
dereferenced pointer silently used the generated copy instead, and so did any
assignment when the operator takes its own class by reference. A field also
accepts a value of another type now if its class has an `operator=` for it, as
in `this.name = view;` with a `std::string` field.
The library functions that assign to an existing element call it too: `std::fill`,
`std::transform`, `std::array::fill` and `insert_or_assign` of both maps.
Three kinds of programs change with this. First, `a = std::move(b)` and `a = R(2)`
call an `operator=(R&)` now, where they moved the value before. A target that was
moved from is still initialized without a call. If it was moved from on only some
paths, as in `if (c) { take(std::move(a)); } a = R(2);`, the assignment is an
error now for such a class (#1505): assign the new value directly after the move.
Second, the five library functions above reject a class whose only operator is
`operator=(mut T&)`. Declare `operator=(T&)` as well. Third, an assignment whose
`operator=` makes a borrowing value from its parameter can be rejected although
it keeps nothing (#1502).
