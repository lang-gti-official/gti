Swapping a container that holds borrowed text with a global, or through a
reference field, is now rejected (`GTI-S2045`), as is a lambda that stores one
reference parameter's text in another. Both let safe code read freed memory.
