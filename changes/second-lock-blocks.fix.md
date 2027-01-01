Make a second `lock()` of a `std::mutex` by the same thread block on every
system. The platform's default kind of mutex left this undefined, and a lock
that returns would give out two guards for the same value.
