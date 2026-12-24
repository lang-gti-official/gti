A constant that keeps an address also compiles with `-g` and in a project
profile with debug information: a computed one, as in
`constexpr const int* last = at(2);`, and a class whose fields borrow global
constants. Both stopped with GTI-S2057 there.
