Borrow checking no longer loses track of a function's borrows when it reads
  a value that cannot hold one, such as an integer or a `std::string`.
