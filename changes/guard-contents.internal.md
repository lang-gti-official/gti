Borrow checking proves reads through a guard of storage that can hold only
  text, such as a std::ref_cell of a vector of views, relying on the rule that
  a guard cannot store borrowed text or references.
