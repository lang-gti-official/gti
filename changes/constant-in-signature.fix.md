A named constexpr integer can be an array extent or a value argument in a
function signature: `int first(int[n]& a)`, `Arr<n> make()`. Such programs
stopped with an internal compiler error (GTI-B0001) or a false type mismatch.
A constant whose initializer calls a function is not known there yet and is
reported as GTI-S2026.
