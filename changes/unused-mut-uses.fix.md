`GTI-S2096` no longer calls a binding's `mut` unused when an enum payload takes
it as `mut T&`, or when a `mut` method, call or argument goes through a `mut`
reference that the binding stores. Removing that `mut` broke the program.
