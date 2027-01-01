Fix an internal compiler error when a constructor copies an initialized
field containing shared references into a local. Copies retain the field's
current owners across assignments and loop iterations.
