Reject programs that keep an object in a list after something it refers to is
gone or changed, when the object holds a `mut` reference or several references.
These compiled and could read freed memory.

More borrowing code compiles instead of failing with an internal compiler error:

- Indexing a list of objects that hold references, when the list was filled in a
  branch or loop, and keeping a view of an element, as in
  `std::string_view text = tags[0].text();`.
- Storing what is read through a reference field, as in
  `views.push_back(tag.label.text())`, in a variable outside the current branch
  or loop.
- Storing a view of a reference that a function chose from several arguments.
- Keeping views of the elements in a mutable loop over a `std::mutable_span`.
