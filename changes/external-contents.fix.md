Borrow checking now proves reads through `this` and read-only reference
  parameters instead of treating them as unknown, so a function can keep text
  from a field of a reference parameter (`box.name.view()`) where its lifetimes
  allow it (#898), and a few programs that crashed the compiler now get an
  ordinary error.
