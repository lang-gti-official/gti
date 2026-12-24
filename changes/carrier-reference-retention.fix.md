A function can no longer leave a reference to its own `std::string_view`, or to
another object that borrows, in storage its caller owns. This compiled and left
a dangling reference. It is now `GTI-S2045`, as for a reference to an `int`.
