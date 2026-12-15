Fix source MIR checking for programs that import `std.async`. The scheduler
resets a released socket slot through an explicit mutable reference.
