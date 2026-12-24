A function can no longer leave a payload enum that borrows its own local, or a
parameter without a shared lifetime, in storage its caller owns. This compiled
and left a dangling reference. It is now `GTI-S2045`, as for a class. A function
with a declared lifetime may now store an object that refers to several of its
parameters.
