Writing a payload enum that can hold a reference into raw storage of an object
whose own fields can hold no reference, with `std::construct_owned_at` or
`std::initialize_owned_at`, is rejected with GTI-S2019 instead of an internal
compiler error.
