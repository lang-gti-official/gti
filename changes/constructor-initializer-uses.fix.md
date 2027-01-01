Editing a method no longer recompiles the whole program because a constructor
initializes a field or uses a parameter of the same name, or because the build
after the edit took a precompiled package copy of a function that cannot fail.
Edits to a Glazier component's `render()` now compile only what they affect.
