A lambda that copies or moves an immutable local `std::string_view` or
`c_string` initialized from a string literal, static or thread-local text, or
another such binding now holds ownerless text. Inside the lambda that capture
may be stored, passed to a `mut` call that keeps it, or returned, and the
lambda's result may be stored by callers. Such calls were rejected with
GTI-S2045 before. Captures of borrowed or owned text, and of mutable local
views, keep the existing local-use restriction.
