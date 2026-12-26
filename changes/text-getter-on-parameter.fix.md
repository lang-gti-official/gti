Fix an internal compiler error when a getter that returns a stored `string_view`
is called on a parameter or on `this`, and the text is bound to a local or goes
into a call that takes it by reference (#1543).
