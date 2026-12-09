The borrow checker now knows that reading a namespace-global, static or
thread-local `std::string_view` or `c_string` reads no borrow: such storage
only ever receives ownerless text, wherever it is written from. Reads of global
text after a local view has ended are therefore proven rather than accepted
without a proof. Storing a view of a local owner into global text is still
rejected.
