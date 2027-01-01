A method that overrides a generic base's `T` method for a text type can now
write that its result has the lifetime of an argument, as in
`std::string_view<t> pick<lifetime t>(std::string_view<t> a) override`. The
compiler refused every such override with GTI-S2042.
