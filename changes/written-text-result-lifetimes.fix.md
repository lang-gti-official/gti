Accept a written lifetime on a text result, as in
`std::string_view<a> named<lifetime a>(std::string&<a> text)`, in functions,
methods, static methods and operators. Each parameter that names the lifetime,
or one that outlives it, must be a text view passed by value or a read-only
`std::string&`. The result borrows exactly those parameters, so a method's
receiver may change while the text is in use.
