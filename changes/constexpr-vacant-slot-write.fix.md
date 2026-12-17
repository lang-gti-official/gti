Constant evaluation now refuses assigning a whole object through a pointer to
an element that `clear()`, `std::destroy_at` or `std::take_at` left empty, as
it already refused reading or writing that element's fields. Use
`std::construct_at` to put a new object there.
