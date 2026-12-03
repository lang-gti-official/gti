Preserve native POSIX thread creation and join errors through the thread
runtime. A failed spawn cleans up its task once, and a failed join keeps
the handle available for a later retry.
