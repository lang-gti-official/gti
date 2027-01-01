A constant whose default argument calls the same function again, as in
`constexpr int f(int x = f())`, is now reported instead of crashing the
compiler. A generic struct whose field default needs itself no longer keeps the
compiler running without end.
