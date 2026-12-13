Borrow checking now rejects a constructor reference that escapes its owner,
while accepting valid reads through the stored field and safe by-value calls
that return borrowed views. Several borrow-related internal compiler errors
and an incorrect mutable range warning are fixed.

Queued background releases are drained during shutdown, avoiding a leak.
