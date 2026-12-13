Reading a byte through a span field of a vector element, such as
`entries[row].bytes[column]`, no longer triggers an internal compiler error.
GTI keeps the owner borrowed while the element reference is live.
