`std::shared_ptr<T>` can be named again for a class that holds a borrow, for
example as a parameter, in a vector or as a field. Such a pointer is always
empty, because `std::make_shared` still refuses the class. The name was refused
with GTI-S2029.
