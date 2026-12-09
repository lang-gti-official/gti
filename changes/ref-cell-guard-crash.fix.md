Reading through a temporary guard, as in `(*cell.borrow())[0].size()`, no longer
fails with an internal compiler error, and neither does storing borrowed text
through a guard, which reports `GTI-S2045` where the text is borrowed.
