At `-O2` and `-O3`, the optimizer no longer removes an integer overflow check
that is safe only for a function's ordinary direct calls when the function is
also reached from a lambda, a destructor, a virtual method, a thread entry, a
recursive function, a `std::function` or other function pointer, a base
constructor initializer or `std::make_unique`. Such programs now trap as they
do at `-O0` instead of continuing with a wrapped value.
