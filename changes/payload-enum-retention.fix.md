A function can no longer leave a payload enum that borrows its own local, or a
parameter without a shared lifetime, in storage its caller owns. This compiled
and left a dangling reference. It is now `GTI-S2045`, as for a class. If the
caller keeps the parameter alive, the program is safe but refused too, until
RFC 0021's checker takes over. Until then, let the function take the finished
enum, `void keep(mut std::vector<Slot>& out, Slot x)`, or write one lifetime for
the storage and the parameter. A function with a declared lifetime may now store
an object that refers to several of its parameters.
