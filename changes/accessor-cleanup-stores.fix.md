Accept storing a view through an accessor, such as `holder.at().text =
owner.view()`, into an object whose destructor reads it, when the viewed text
outlives the object.
