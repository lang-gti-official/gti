The compiler no longer hangs on a generic class or function that needs itself
with a larger type argument at each step, such as `Node<T>` with a field
`std::unique_ptr<Node<Pair<T, T>>>`. It reports GTI-S2105, which now names the
class and its growing argument. A valid type that is nested many levels deep,
such as `Box<Box<Box<...>>>`, no longer takes twice as long with each level.
