A function may store a borrowed argument only where its written lifetimes
  allow. Storing `std::string_view<b>` in a `std::vector<std::string_view<a>>`
  is now `GTI-S2127` unless `b` is `a` or outlives it. With matching lifetimes,
  a body may also store `owner.view()` of a `std::string&<a>` parameter. Callers,
  including calls through an interface, treat a store the lifetimes allow as one
  that happens. Parameters written without lifetimes are unchanged.
