A call through a `std::function_ptr` now counts the effects of every function
  or lambda whose pointer the program forms. Passing a global by reference to a
  function that calls such a pointer, which may change that global, is
  rejected; it compiled and could read freed memory.
