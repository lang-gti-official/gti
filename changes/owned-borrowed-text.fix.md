A container holding borrowed text can no longer be moved into `std::make_unique`,
`std::make_shared` or another call that hides it (`GTI-S2045`), which let safe
code read freed memory. Text stored through a `std::unique_ptr` or an accessor
method now keeps its owner borrowed: changing the owner first is rejected, and
reading the text while the owner is unchanged, rejected or an internal error
before in some cases, is accepted.
