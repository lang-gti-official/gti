A function can no longer leave a reference to its own `std::string_view`, or to
another object that borrows, in storage its caller owns. This compiled and left
a dangling reference. It is now `GTI-S2045`, as for a reference to an `int`.
A reference to a part of such an object, returned by a call (`own_of(pair)`), is
rejected in the same way.
The same holds for an object received by reference without a written lifetime.
That also refuses valid callers, which keep the object. Until RFC 0021's checker
takes over, the compiler cannot tell them from a caller that ends the object
first, which left a dangling reference. Until then, return the reference and let
the caller store it, as in `out.push_back(View<_>(own_ref(pair)))`.
A generic getter can make its result from the object's own storage, in an
`if constexpr` branch or in code that it calls. Storing such a result past the
object is now an error as well. A result may be stored where the getter only
reads and copies values, as `T get() { return this.item; }` does. A getter that
does more is refused even if it is safe, until RFC 0021's checker takes over.
Until then, store the result of a getter that returns a `T&`.
