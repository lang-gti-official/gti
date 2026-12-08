Slicing a `std::string_view` local that an `if` rebinds to another view of the
same text (`mut auto section = part; if (b) section = part.substr(1, 2);` then
`section.substr(0, 1)`) no longer fails with an internal compiler error
("call-result loan does not preserve the selected receiver or argument source
identity"), nor, in a procedural macro, with "could not be staged as verified
MIR". The slice borrows the text itself, so the local can be rebound or leave
scope while the slice is live.
