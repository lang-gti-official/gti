A static field whose initializer borrows text from a global now gets an ordinary
error (`GTI-S2045`) instead of an internal compiler error. Declare the view as a
global of the namespace.
