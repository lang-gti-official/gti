More borrowing code compiles instead of failing with an internal compiler error:

- Indexing a `mut` list whose borrowed elements were added in a loop or branch.
- Storing a borrow read through a member, an accessor or a list element, such
  as `views.push_back(this.box.view())` or `views.push_back(boxes[0].view())`,
  in a variable outside the current branch or loop. The owner may be a local
  variable initialized from a call, a by-value parameter or the target of a
  `std::unique_ptr`.
- Storing such borrows in a range loop over `this.boxes`, or over the list that
  a method returns by reference.
- Storing an object that holds a reference in a variable outside the current
  branch or loop.
- Calling a function that takes an object holding a `mut` reference by value
  and returns a read-only borrow of what that refers to.

Outside any branch or loop, `views.push_back(this.box.view())` was rejected with
GTI-S2045 and is now accepted too.

Changing the owner while such a borrow is in use is still rejected.
