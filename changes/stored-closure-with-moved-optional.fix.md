A closure that captures a moved `std::optional<int>`, or another enum or class
with a payload that needs no cleanup, can be stored in a field and moved on.
Such a program ended with an internal compiler error.
