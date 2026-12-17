Fix an internal compiler error when a function or method loops over a list of
objects that store references, such as
`for (Reading& reading : this.readings)`.
