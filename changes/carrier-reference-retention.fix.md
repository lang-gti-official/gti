A function can no longer leave a reference to its own `std::string_view`, or to
another object that borrows, in storage its caller owns. This compiled and left
a dangling reference. It is now `GTI-S2045`, as for a reference to an `int`.
A reference to a part of such an object, returned by a call (`own_of(pair)`), is
rejected in the same way.
