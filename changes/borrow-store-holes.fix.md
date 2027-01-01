Reject text that a constructor, a lambda, a method or an override stores in
another argument, or through a raw pointer into one, when the text can be freed
first. This includes a callback that a generic function calls with the text. An
edited build checks callers again when a function starts to do so. A closure may
borrow a container that already holds text; that was an internal error. Some
gaps remain. A global is not checked when a constructor run by
`std::make_unique` or `std::make_shared` stores text in it, or when the
destructor of a callee's local does. Text stored only through a raw pointer
that the caller passed is not tracked. Neither is text that a method first
copies from its object into a local.
