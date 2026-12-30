All members of a union now count as the same memory for borrow checking. A
program that kept using a reference to one member, such as `int& whole =
number.whole;`, after it wrote, passed on or mutably borrowed another member,
such as `number.bits = 2u32;`, was accepted and read changed bytes through the
reference. It is now rejected with GTI-S2017, as are two overlapping member
borrows in one call when either is mutable. Two unions, two fields inside one
member, and a write after the last use of the reference stay valid.

An optimized build could also drop a bounds check after a method changed a
union through one member and the value was read through another, and then read
outside the array. The check now stays. The raw pointer audit follows a pointer
stored in one member when it is read from another.
