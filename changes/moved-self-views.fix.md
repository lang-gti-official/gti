Reject moving an object that holds a view of its own storage, such as a
string and a list of views into it. The views would keep referring to the
moved-from object.
