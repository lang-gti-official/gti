A lambda that reads, edits or replaces a `std::string_view` or `c_string` it
captured by reference, as in `[&name]() { return name.size(); }` or
`[mut &kept]() { kept = "text"; }`, no longer causes an internal compiler
error when the captured view holds literal or static text.
