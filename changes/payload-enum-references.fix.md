A payload enum that stores a reference can now be named by a reference result,
such as a vector element, a dereferenced iterator or a function's result, and
forwarded through a parameter pack, as `std::vector::emplace_back` does. Both
crashed the compiler with `GTI-B0001`.
