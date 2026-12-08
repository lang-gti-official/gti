Fix internal compiler errors when a program stores references or text views in
an object or container and also calls something that cannot keep them, such as
a lambda, `std::println` or a container of numbers. Reading an empty container
of such objects, and storing text from the same owner repeatedly in a loop, no
longer fail either.
