A named constant that is a null pointer, as in
`constexpr const int* none = nullptr;`, can be read at run time. It used to
stop with an internal compiler error (`GTI-B0001`).
