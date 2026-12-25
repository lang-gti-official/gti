A function can no longer leave a reference to its own `std::string_view`, or to
another object that borrows, in storage its caller owns. This compiled and left
a dangling reference. It is now `GTI-S2045`, as for a reference to an `int`.
A reference to a part of such an object, returned by a call (`own_of(pair)`), is
rejected in the same way.
The same holds for an object received by reference without a written lifetime.
That also refuses valid callers, which keep the object. Until RFC 0021 the
compiler cannot tell them from a caller that ends the object first, which left
a dangling reference.
A generic getter that makes its result from the object's own storage in an
`if constexpr` branch or through a protocol concept lends that storage. Storing
such a result past the object is now an error as well.
