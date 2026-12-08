Two kinds of borrowing code no longer fail with an internal compiler error:

- Reading or copying, through one object, another object that itself holds
  references, such as `std::string_view text = outer.inner.text();` where
  `inner` is a reference field.
- Storing a borrow read through a `mut` reference in a variable outside the
  current block, branch or loop, such as `views.push_back(box.view())` in a
  loop where `box` is a `mut Box&` parameter.

Changing the owner while such a borrow is in use is still rejected.
