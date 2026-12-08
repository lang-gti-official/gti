Callbacks may return references. A generic body can use a callable's reference
result, including through a captured or stored callable, when a requirement
names the argument it borrows, as in
`requires(F& find, mut T&<a> state) { { find(state) } -> mut U&<a>; }`.
`std::move_only_function` accepts `R&(Args...)` and `mut R&(Args...)`, and
`std::function_ref` and `std::function_ptr` accept `mut R&(Args...)`: the result
borrows the signature's one reference argument, never the wrapper. A method
whose result region names a parameter no longer needs a `mut` receiver to
return a mutable reference. A generic lambda body may call a captured callable.
