Programs with the concurrent execution profile accept `constexpr` globals and
statics that hold constant text inside a struct or fixed array, such as
`constexpr Entry[2] names = {...}` with a `std::string_view` field. Only a direct
`constexpr std::string_view` qualified before.
