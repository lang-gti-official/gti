More borrowing code no longer fails with an internal compiler error:

- Indexing a `mut` list whose borrowed elements were added in a loop or branch.
- Storing a borrow read through a member, an accessor or a list element, such
  as `views.push_back(this.box.view())` or `views.push_back(boxes[0].view())`,
  in a variable outside the current branch or loop. In a method of an object
  whose type holds no borrows, storing a member's text in a local list no longer
  needs a branch or loop to be accepted either.
- Storing an object that holds a reference in a variable outside the current
  branch or loop.
- Calling a function that takes an object holding a `mut` reference by value
  and returns a read-only borrow of what that refers to, which now compiles.

Changing the owner while such a borrow is in use is still rejected.
