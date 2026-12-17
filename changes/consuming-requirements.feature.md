Generic functions can use a `requires` expression such as
`{ std::move(parent).child(std::move(item)) } -> P;` to call a method
on a moved receiver. GTI checks the argument moves and exact result type.
