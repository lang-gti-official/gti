Borrow checking keeps track of more borrows when code reads a value that
  cannot hold one through a reference parameter, `this`, a local reference or
  a `switch` payload. Some safe programs it used to reject now compile.
