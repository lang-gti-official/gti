Reject a constructor that leaves its object borrowing one of its own locals or
by-value parameters, such as `int t = 3; this.item = View<a>(t);`. These
compiled and read a dead stack slot after the constructor returned. They now
get GTI-S2045, as the same store in a method already did.
