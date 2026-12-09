Borrow checking no longer loses track of a function's borrows when it reads
  a value that cannot hold one, such as an integer or a `std::string`. Some
  programs that read such a value beside a call with unknown effects are now
  reported where the owner changes rather than at the call.
