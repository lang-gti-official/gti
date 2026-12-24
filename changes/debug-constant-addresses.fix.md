A `constexpr` value that keeps a computed address, as in
`constexpr const int* last = at(2);`, also compiles with `-g` and in a project
profile with debug information.
