Fix an internal compiler error for a class that keeps a reference to an enum
that cannot be copied, for example one that holds a `std::unique_ptr`. A
reference field, and a base that takes the enum by reference, now compile.
