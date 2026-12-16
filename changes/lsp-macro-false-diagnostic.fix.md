The language server no longer reports GTI-S2124 "The procedural input grammar
does not match the resolved signature." right after a valid edit inside a call
to a source-input procedural macro, such as `view! { ... }`. The early check of
an edited function body now reads each call with the input grammar the full
build chose, and leaves a call the edit introduced to the full analysis.
