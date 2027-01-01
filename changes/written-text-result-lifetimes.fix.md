Accept a written lifetime on a text result, as in
`std::string_view<a> named<lifetime a>(std::string&<a> text)`, in functions,
methods, static methods and operators. Each parameter that names the lifetime,
or one that outlives it, must be a text view passed by value or a read-only
`std::string&`. The result borrows exactly those parameters, so a method's
receiver may change while the text is in use.

An override that returns text or an object borrowed from another parameter than
its base method names is now rejected with GTI-S2042 instead of an internal
compiler error. So is a method
that writes `std::string_view<this>` over a base whose unwritten text borrows a
parameter or nothing.
