A class with a reference member, or other borrowed state, whose method returns
one of its own `std::string_view` or `c_string` fields no longer causes an
internal compiler error. Such a class's text fields hold only ownerless text,
so storing a view of a local `std::string` into one now reports `GTI-S2045` at
the call instead of a misplaced use-after-free error.
