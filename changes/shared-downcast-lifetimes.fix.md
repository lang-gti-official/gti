`std::shared_ptr::downcast<Derived>()` now requires that `Derived` holds only
`static` lifetimes, and refuses a target with a callable type argument that
takes or returns a borrow, such as `Handler<std::function_ptr<void(std::string_view)>>`.
A downcast compares types without their lifetimes, so it could hand out an
object that keeps `static` text as one that takes any text. Put such a callable
in a field of a class of its own. A generic function that downcasts to its type
parameter `D` needs `requires outlives<D, static>`.
