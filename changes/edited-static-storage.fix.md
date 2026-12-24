Editing a function so that one of its statics has another initial value, type
or size now takes effect. A development build after such an edit kept the
static of the previous build, and a static array that had grown could
overwrite other storage.
