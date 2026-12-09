A virtual or overriding method can no longer keep text it was passed,
or an object that holds references (`GTI-S2045`). A call through the base type could not tell that it did, so safe
code could change the owner and then read freed memory. Store a copy
instead, such as a `std::string`.
