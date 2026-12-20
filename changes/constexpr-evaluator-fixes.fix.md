Fix constant evaluation for indexing partially moved elements, borrowing a
referent after moving its carrier, and passing conditional temporaries by
reference. Consuming calls through retained receivers retire the original
place, and a step limit reached while projecting a payload for destruction
is reported as the step limit.
