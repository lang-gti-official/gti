An object that holds a `mut` reference can again be passed by value through a
function that returns it, as in `auto last = std::copy(first, end,
Writer(buffer));`, and then used. This was recently rejected with `GTI-S2017`
once the temporary it was made from was gone.
