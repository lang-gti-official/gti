A static field whose initializer borrows text, as in
`static std::string_view<static> first = name.view();`, now gets an ordinary
error (`GTI-S2045`) instead of an internal compiler error. Make the field an
owning `std::string`, or declare the view as a global of the namespace.
