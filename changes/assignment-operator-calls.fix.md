An `operator=` that a class declares is now called for every assignment to an
object of that class. Before, an assignment to a field, an element or a
dereferenced pointer silently used the generated copy instead, and so did any
assignment when the operator takes its own class by reference. A field also
accepts a value of another type now if its class has an `operator=` for it, as
in `this.name = view;` with a `std::string` field.
The library functions that assign to an existing element call it too: `std::fill`,
`std::transform`, `std::array::fill` and `insert_or_assign` of both maps.
