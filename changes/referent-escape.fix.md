A function, method or lambda can no longer store a borrow of a class or
  string that a reference parameter or `this` refers to in its caller's object,
  such as `void put(mut PV& h, Pt& s) { h = PV(s); }`, unless its lifetimes
  allow it. The `int&` form was already rejected; the others compiled and
  could read freed memory (#921).
