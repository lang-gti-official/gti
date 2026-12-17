Borrow checking proves reads of a lambda's captures that may hold borrows,
  such as a shared pointer to a mutex of callables, from the caller's storage
  they name, instead of leaving them unknown.
