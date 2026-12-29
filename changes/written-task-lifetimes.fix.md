A function that returns a `std::task` with a written lifetime can now take text
in that lifetime, and an interface can declare such a function. Both used to
stop with an internal compiler error (`GTI-B0001`).
