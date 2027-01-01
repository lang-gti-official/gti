A generic function can call a by-value callable parameter inside an
`if constexpr` that depends on the callable's type, and a `std::function` or
`std::function_ptr` parameter whose signature names a type parameter. Both
stopped with an internal compiler error (GTI-B0001).
