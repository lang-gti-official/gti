Fix internal compiler errors when borrowing through indexed arrays, chained accessors and temporary views constructed from shared parameter fields.
Report a lifetime error when a retained span would outlive its temporary vector, and allow immediate use of the span length. Preserve exact stored-field suppliers through shared parameters and reference aliases, including mixed shared and mutable fields, without retaining unrelated independently borrowed siblings.
Nested consuming getters retain only their declared lifetime suppliers, while verification rejects a changed return address whose claimed owner proof no longer matches.

Preserve external scalar referents when getters populate returned carriers, including mixed-access fields and reference-bearing enum payloads.
