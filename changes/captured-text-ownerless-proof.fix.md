Destroying a polymorphic owner, such as a local `std::move_only_function` or a
`std::unique_ptr` to an interface, no longer makes a `mut` method look like it
might keep its text arguments. A call that passes it a captured, borrowed or
lambda-parameter `std::string_view` it never stores is no longer rejected with
GTI-S2045, provided every implementation of that interface in the program
cleans up only its own state.
