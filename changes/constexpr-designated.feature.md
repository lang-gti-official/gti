Structs built by field name work in constant expressions, as in
`constexpr Point origin = {.x = 3, .y = 4};`. The struct needs no `constexpr`
constructor. This covers `constexpr` bindings and tables, `static_assert`, and
`constexpr` and `consteval` functions.
