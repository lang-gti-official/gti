Compile-time evaluation (constexpr bindings and procedural macros) now accepts
several valid programs it used to refuse. These are: reading or indexing an
array after a part of one element was moved out; assigning to a local, a
unique_ptr, an optional or a payload enum after it was moved from; using a
heap object after one of its fields was moved out; a temporary passed by
reference in one operand of `&&`, `||` or `?:`; and a wrapper that keeps a
reference after the object holding it was moved. A consuming call on a field,
such as `std::move(this.s).value()`, no longer destroys the taken value a
second time, which could give a wrong constant. Running out of steps while
destroying an object is now reported as the step limit, not as a missing
destructor or an unsupported operation.
