A local `std::string_view` that is reassigned, outright or inside an `if`, and
then passed to a borrowing call such as `source.substr(1)` no longer fails with
an internal compiler error ("call-result loan does not preserve the selected
receiver or argument source identity"). A procedural macro may also join a
view of `std::syntax::text` with a view of a local string at an `if`, which
previously made the macro fail with "could not be staged as verified MIR".
A view of ownerless text returned by a call, or a slice of one such as
`lit().substr(0, 6)`, can likewise be joined at an `if` with a parameter's view
without an internal compiler error ("body lowering rejected its checked HIR").
