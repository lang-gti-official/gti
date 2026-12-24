Reject text that a constructor, a lambda, a method or an override stores in
another argument, or through a raw pointer into one, when the text can be freed
first. This includes a callback that a generic function calls with the text. An
edited build checks callers again when a function starts to do so. Two gaps
remain. Text stored only through a raw pointer that the caller passed is not
tracked. Neither is text that a method first copies from its object into a local.
