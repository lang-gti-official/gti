`std::swap` and `std::exchange` no longer lose track of the owner of text inside
the containers they move, which let safe code read freed memory. A lambda also
can no longer store one reference parameter's text in another. An exchange that
keeps the owner unchanged, rejected before, is now accepted.
