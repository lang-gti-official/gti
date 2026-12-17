A function can return a reference to an object that itself holds references
  when it reaches that object through a reference parameter's stored references,
  as in `X& pick(Y& y) { return y.x; }`, at any depth and through local
  reference aliases. These programs used to stop with an internal compiler
  error. Returning a reference read through a parameter's stored reference via a
  local alias (`Box& r = x.b; return r;`) no longer stops with one either.
