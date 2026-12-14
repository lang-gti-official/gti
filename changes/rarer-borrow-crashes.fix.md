Fixed compiler crashes on lists of objects that store references: iterating or
copying a list parameter, storing a reference to such a list in an object, and
adding to one through another object, a lambda or a destructor. Calls like
`emplace_back(value)` that would leave an element referring to a copy of `value`
are now a normal error.
