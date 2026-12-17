The compiler keeps a stored borrow live through failure cleanup when its
carrier's destructor can read the borrowed value. This includes generic
storage that destroys an element held at a final address.
