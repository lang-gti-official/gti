Accept a written lifetime on a text result, as in
`std::string_view<a> named<lifetime a>(std::string&<a> text)`, in functions,
methods, static methods and operators. The result borrows exactly the
parameters that name the lifetime, so a method's receiver may change while the
text is in use.
