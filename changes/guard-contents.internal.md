Borrow checking proves reads through a guard of storage where only text could
  hold a borrow, such as a std::ref_cell of a vector of views.
