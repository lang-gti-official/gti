A generic class whose base is an exact specialization for some arguments no
longer uses the members of the base's generic form. An operator could run a
method that the object does not have; a field, a method or a virtual method
stopped with an internal compiler error (GTI-B0001). Each is GTI-S2040 now.
Circular inheritance between generic classes is reported instead of being
followed without end.
