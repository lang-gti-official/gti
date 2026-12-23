Assign to mutable fields through a temporary guard, as in `cell.borrow_mut()->value = 1;`. The guard stays alive until the full expression ends.
