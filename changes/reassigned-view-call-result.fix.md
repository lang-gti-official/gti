A local `std::string_view` that is reassigned, outright or inside an `if`, and
then passed to a borrowing call such as `source.substr(1)` no longer fails with
an internal compiler error ("call-result loan does not preserve the selected
receiver or argument source identity"). A procedural macro may also join a
view of `std::syntax::text` with a view of a local string at an `if`, which
previously made the macro fail with "could not be staged as verified MIR".
