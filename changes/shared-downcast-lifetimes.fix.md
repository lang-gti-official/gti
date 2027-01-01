`std::shared_ptr::downcast<Derived>()` now requires that `Derived` holds only
`static` lifetimes, and refuses a target with a callable type argument that
takes or returns a borrow, such as `Handler<std::function_ptr<void(std::string_view)>>`.
A downcast compares types without their lifetimes, so it could hand out an
object that keeps `static` text as one that takes any text. Put such a callable
in a field of a class of its own. A generic function that downcasts to its type
parameter `D` needs `requires outlives<D, static>`. A closure that captures such
a callable is still accepted in a target. With `GTI_NATIVE_BORROW_CHECK=1` the
callable has to be for `static` or for any lifetime. A closure that has one as a
parameter, as its result or through a type argument is refused.
