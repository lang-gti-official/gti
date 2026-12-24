Reject text that a constructor, a lambda, a method or an override stores in
another argument, or through a raw pointer into one, when the text can be freed
first. An edited build checks callers again when a function starts to do so.
