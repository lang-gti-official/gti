Reject programs that let `std::swap`, `std::exchange` or a container passed by
`mut` reference hold a reference after its owner is gone. These were accepted
and read freed memory. A function that stored such an object in its caller's
container now gets GTI-S2045; make the object in the caller and pass it in.
Valid swaps and exchanges of objects that store references now compile.
