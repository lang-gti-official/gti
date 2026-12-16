Accept storing a view into an element of a container held in a field, such as
`box.labels[0].text = owner.view()`, when the element's destructor reads it and
the viewed text outlives the record.
