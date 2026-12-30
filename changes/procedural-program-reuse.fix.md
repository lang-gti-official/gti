- Reuse verified procedural macros across invocations, builds and editor
  analyses. Editing a caller can now run a macro with new input without
  preparing its unchanged program again.
- Fix spurious edit comparison failures when a function-item declaration
  number coincides with a different compiled function instance.
- Verbose builds and language server traces report procedural macro preparation, constant evaluation and application work separately.
