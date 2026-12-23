Reject a constructor that leaves its object borrowing one of its own locals or
by-value parameters, such as `int t = 3; this.item = View<a>(t);`. These
compiled and read a dead stack slot after the constructor returned. They now
get GTI-S2045, as the same store in a method already did. The same applies to
a call's result that may borrow such a parameter, such as
`this.held = Pair<a>(own_of(p))` for `int& own_of(Pair<a>& p)`, and to a store
of what a parameter the object is not tied to refers to, such as `other` in
`K(int&<a> x, int& other) { this.item = View<a>(other); }`.
