An enum whose payload is an object that borrows, such as a guard with a
destructor or a `std::ref_cell` guard, no longer fails with an internal compiler
error when it is constructed, returned from a function, passed by value or
matched with `case some(auto& guard)`. The guard's destructor runs once, when
the enum is destroyed, and what it borrows stays borrowed until then.
