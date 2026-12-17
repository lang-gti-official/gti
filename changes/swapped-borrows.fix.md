Reject programs that keep a reference after its owner is gone by way of
`std::swap`, `std::exchange`, a constructor that puts its argument in a list, or
a container passed by `mut` reference. These compiled and read freed memory. A
function or constructor that makes such an object and leaves it in a list its
caller keeps now gets GTI-S2045: make the object in the caller and pass it in.
Valid swaps and exchanges of containers of such objects now compile.
