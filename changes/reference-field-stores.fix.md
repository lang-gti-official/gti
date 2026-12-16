Accept storing a view through a local reference into a field or a container
element, such as `mut Label& label = holder.label; label.text = owner.view();`,
into an object whose cleanup reads it, when the viewed text outlives it.
