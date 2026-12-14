# GTI Formatting Contract and Direction

Status: current tooling contract with a staged implementation direction.

GTI uses clang-format's configuration vocabulary where an option has a clear
meaning for GTI syntax. It does not link against LLVM LibFormat or copy
clang-format's C++-specific implementation.

That boundary is intentional. LibFormat includes C/C++ token annotation,
language-specific parsing, line construction, a penalty-based line-breaking
solver, compatibility behavior accumulated across many releases, and an LLVM
dependency surface. GTI currently needs familiar style controls, deterministic
GTI syntax handling, and one formatter implementation shared by the LSP and
`gti format`. It does not yet need the whole C++ formatting
engine.

Upstream references:

- [Clang-format style options](https://clang.llvm.org/docs/ClangFormatStyleOptions.html)
- [LibFormat integration](https://clang.llvm.org/docs/LibFormat.html)

## Configuration discovery

In the editor, formatting starts with the editor-supplied indentation width
and space/tab choice; `gti format` has no editor and starts from the GTI
defaults (`IndentWidth: 2`, `UseTab: Never`). GTI then searches from the
formatted file's directory toward the filesystem root and applies the nearest
`.gti-format` file, so a configuration's own `IndentWidth` and `UseTab` decide
the indentation in both.

`gti format init [directory]` creates a complete default `.gti-format` in an
existing directory, defaulting to the current directory. Initialization never
replaces an existing entry or follows a symbolic-link destination. The emitted
document is owned by `format_config` and parses back to the same GTI defaults,
so the CLI and LSP do not maintain separate style templates.

The file uses top-level YAML-style `Option: Value` entries. Blank lines,
comments beginning with `#`, and YAML document markers are accepted. A
`BasedOnStyle` entry is applied before explicit options regardless of its
position in the file. Later duplicate values win and produce a configuration
issue.

Valid entries still apply when another entry is invalid. The LSP writes
malformed, invalid, duplicate, and unsupported-option messages to its log with
the configuration path and line number, and `gti format` writes them to
stderr in the same `path:line: message` form, once per configuration file.
These issues do not change its exit status. The reusable parser also returns
those issues to other callers.

## Command-line formatting

```sh
gti format [--check] [path...]
gti format init [directory]
```

`gti format` formats each named file and every `.gti` file below each named
directory, defaulting to the current directory. A directory walk skips hidden
directories (such as `.git` and `.gti-toolchain`), directories named `build`,
and symbolic links; a path named on the command line is always formatted, even
a hidden or `build` directory or a file with another extension, and a named
symbolic link formats its target. A file named twice is formatted once. A path
spelled `init` is written `./init`, and `--` ends the options.

Each changed file is rewritten atomically: the formatted text is written to a
staged file in the same directory, given the original's permissions, and
renamed over it, so an interrupted run leaves either the old or the new text.
Unchanged files are not written. The path of each rewritten file is printed
to stdout. With `--check`, nothing is written; the path of each file that
would change is printed instead.

| Exit | Meaning |
| --- | --- |
| `0` | every file is formatted (with `--check`, already was) |
| `1` | `--check` found a file that would change |
| `64` | invalid command-line usage |
| `65` | the formatter rejected a source: invalid UTF-8 (`GTI-L0013`), a lone carriage return (`GTI-L0014`) or non-ASCII token text (`GTI-L0015`) |
| `74` | a path is missing or not a file or directory (`GTI-B2100`), cannot be read (`GTI-B2101`) or cannot be replaced (`GTI-B2102`) |

Every path is processed even after an error, and an error code outranks `1`.
A rejected source is left untouched and its diagnostic is rendered with the
compiler's own lexer code and location. `DisableFormat: true` leaves files
unchanged without examining them.

## Supported options

| Option | Values | GTI default | Meaning |
| --- | --- | --- | --- |
| `BasedOnStyle` | `GTI`, `LLVM` | inherited editor settings | Reset the base style before applying explicit entries |
| `IndentWidth` | integer `1` through `16` | `2` | Columns per structural indentation level |
| `UseTab` | `Never`, `ForIndentation`, `Always` | `Never` | Use spaces or tabs for indentation |
| `BreakBeforeBraces` | `Attach`, `Allman` | `Attach` | Keep block braces attached or place them on their own line |
| `BreakMethodChains` | `Preserve`, `Compact`, `OnePerLine`, `OnePerLineIncludingFirst` | `Preserve` | Keep written chain breaks or choose a uniform layout |
| `PackConstructorInitializers` | `BinPack`, `Never` | `BinPack` | Keep initializer lists compact, or unconditionally put each initializer on its own line |
| `BreakConstructorInitializers` | `BeforeColon`, `AfterColon` | `BeforeColon` | Where an unpacked constructor list starts; applies when packing is `Never` |
| `ConstructorInitializerIndentWidth` | integer `0` through `16` | `4` | Extra columns beyond the constructor declaration for an unpacked initializer list |
| `RequiresClausePosition` | `OwnLine`, `SingleLine` | `OwnLine` | Start a trailing `requires` clause on its own line, or keep it on the declaration line |
| `SpaceBeforeParens` | `Never`, `ControlStatements`, `Always` | `ControlStatements` | Control spacing before call, declaration, and control parentheses |
| `IndentCaseLabels` | `true`, `false` | `false` | Indent labels inside `switch`, with arm statements one level deeper |
| `AccessModifierOffset` | integer `-64` through `64` | one full outdent | Add a column offset to `public:` and `private:` relative to members |
| `MaxEmptyLinesToKeep` | integer `0` through `16` | `1` | Cap consecutive empty lines retained from the source |
| `SpacesBeforeTrailingComments` | integer `0` through `16` | `1` | Spaces before a trailing `//` comment |
| `SpaceBeforeAssignmentOperators` | `true`, `false` | `true` | Control the space before `=`, `+=`, and `-=` while retaining the space after |
| `ReferenceAlignment` | `Left`, `Right`, `Middle` | `Left` | Format GTI borrow markers as `T& name`, `T &name`, or `T & name` |
| `MarkupMacros` | `Auto`, `None`, comma-separated macro names | `Auto` | Select [embedded markup](#embedded-markup) |
| `DisableFormat` | `true`, `false` | `false` | Return the source unchanged |

`UseTab: ForIndentation` and `UseTab: Always` currently have the same effect.
Indentation uses tabs of `IndentWidth` columns plus spaces for a remainder,
including constructor continuations. The distinction is accepted now so those
meanings can diverge without changing configuration spelling later.

`BasedOnStyle: GTI` selects the existing GTI defaults. `BasedOnStyle: LLVM`
selects the overlapping LLVM defaults, including right-aligned references and
an access-modifier offset of `-2`. GTI-only syntax is always formatted by GTI's
own rules.

Example:

```yaml
BasedOnStyle: GTI
IndentWidth: 4
UseTab: Never
BreakBeforeBraces: Allman
BreakMethodChains: OnePerLine
SpaceBeforeParens: ControlStatements
IndentCaseLabels: true
AccessModifierOffset: -4
MaxEmptyLinesToKeep: 1
SpacesBeforeTrailingComments: 2
SpaceBeforeAssignmentOperators: true
ReferenceAlignment: Right
```

## Formatter architecture

The current formatter has four deliberately separate responsibilities:

1. `format_config` owns the default document and discovers and validates
   configuration without knowing about LSP or JSON-RPC;
2. `Formatter` is declared in `include/gti/formatter.h`; its scanner and
   structural formatting policy compile once in `src/compiler/formatter.cpp`
   and produce idempotent text; and
3. the driver safely scaffolds the default document and walks, formats and
   atomically replaces source files (`formatSourceFiles`), while the CLI owns
   command arguments, presentation and exit status; and
4. the LSP translates editor options, loads project configuration, reports
   configuration issues, and returns one whole-document edit.

Reference markers are recognized from declaration structure rather than only
from names declared in the formatted file. This keeps an included nominal
return type such as `LayerStack& GetLayerStack()` aligned consistently while
leaving expression-level bitwise `&` spacing unchanged.

Generic return types also recognize namespace-qualified out-of-class method
names: `Parcel<Item> app::Factory::create()` keeps type-argument brackets tight,
including nested types and intervening comments. This recognition is restricted
to declaration scope; relational expressions ending in a qualified call retain
their ordinary operator spacing. Formatting remains token-preserving and
idempotent, including incomplete method definitions.

Typed macro declarations use the same structural declaration formatting in
both implicit-void `#macro name(...)` and explicit-result
`#macro Result name<T>(...)` forms. Result-type generic arguments, macro generic
parameters, attributes and macro-local returns retain ordinary GTI spacing and
indentation without turning the declaration into a line-oriented directive.

The GTI base style attaches pointer and reference markers to the type:
`T* pointer` and `T& reference`. Declaration recognition covers standalone
`unsafe` function modifiers, preserving contract attributes followed by the
canonical `unsafe static constexpr` prefix without treating `unsafe` as an
attribute or reordering invalid declarations. It also covers standalone
function generic parameters, nominal parameter types supplied by another
source unit, and initialized raw-pointer locals without treating expression
operators such as `left * right` or `left & right` as declarators.

Line comments, block comments, and strings remain separate scanner concerns
because the compiler lexer intentionally discards comments. The formatter
preserves inline and multiline `/* ... */` contents, normalizes continuation
indentation beneath the containing structure, and remains idempotent.
Comment placement follows source lines. A comment that begins on the same
line as the preceding code stays trailing, as in `int y = 2; // note`. A line
comment that begins its own line, or a block comment alone on its line, keeps
its own line even where formatting joins or reflows the surrounding code, so
it continues to describe the code after it. A statement-ending `;` or closing
`}` keeps its line open only for a comment on that same line, so a block
comment leading the next line's code never joins two statements.
Formatting does not consult emitted C++ or delegate GTI syntax decisions to a
native C++ tool.

Designated initializers use one field per line. Collections containing those
initializers expand with them, retaining a separate brace level for each
element. Initializer lists already containing source line breaks are kept
multiline, while short single-line scalar lists, empty braces, and constructor
arguments such as `std::string{"tea"}` stay compact. Nested call, generic, and
capture-list commas do not start a new collection element. Trailing commas and
comments are preserved. This is the default structural layout, not a separate
configuration option; `IndentWidth` and `UseTab` apply, while
`BreakBeforeBraces` continues to control statement blocks. Formatting never
adds missing element braces or statement semicolons to incomplete input.

The formatter shares the compiler's source-text boundary. It validates strict
UTF-8 and LF/CRLF spelling before structural scanning, preserves an optional
leading BOM, preserves Unicode bytes inside comments and string or character
literals, and canonicalizes accepted CRLF input to LF output. Invalid UTF-8, a
lone CR, or non-ASCII token text is returned unchanged because formatting has
no authority to repair or reinterpret rejected source. The compiler lexer
decides those rejections, and `Formatter::formatSource` returns its
diagnostics so a caller such as `gti format` can report them.

Whitespace normalization is also constrained by the scanner's maximal-munch
boundaries. Before appending a token, the formatter rescans the adjacent
two- and three-token window and retains a separator when concatenation would
form a different token, comment opener, decimal literal, or ellipsis. A later
style rule may trim ordinary padding but cannot remove that pending lexical
separator. This keeps incomplete editor text such as `& &m` token-equivalent
and idempotent instead of changing it to `&&m` on the first pass.

A mutable field group is preserved as a braced class member. Its opening `mut`
uses the ordinary member indentation, enclosed fields use one additional level,
and the closing brace has no semicolon. Comments and conditional directives are
retained, and formatting never expands the group into repeated `mut` prefixes.

A class-scoped `using Name = Type;` declaration uses ordinary member
indentation. `public:`, `protected:`, and `private:` retain the configured access offset, and
formatting neither moves an alias across an access label nor rewrites its
qualified target. The same token-spacing rule around `=` is used at namespace
and class scope.

Static assertions retain their declaration form. Their keyword stays adjacent
to `(`, the condition uses ordinary expression spacing, and a message comma is
followed by one space: `static_assert(ready, "configuration must be ready");`.
Formatting does not interpret or rewrite the message.

A `return` followed by a parenthesized expression is always written as
`return (expression)`. This separator is structural and remains present for
every `SpaceBeforeParens` setting; that option continues to control call,
declaration, and control-statement parentheses.

The keyword operators `and` and `or` are binary operators, never callees, so
a parenthesized operand keeps its separating space under every
`SpaceBeforeParens` setting: `a or (b and c)`. (`not` is a reserved C++ word,
not a GTI operator; GTI spells negation `!`.)

The reserved word operators retain compact type-query spelling:
`sizeof(type)` and `alignof(type)`. Their grammar-owned parenthesis is never
separated from the operator, including under `SpaceBeforeParens: Always`.

The scanner treats `d`/`D` as part of a decimal binary64 literal, so formatting
never separates `0.1d` into a number and identifier. `double` follows the same
built-in type formatting as `float`.

Generic parameter and argument clauses use compact angle brackets, such as
`forward_list_iterator<T>`. The formatter treats comments and newlines as
syntax trivia while distinguishing those clauses from relational expressions;
ordinary comparisons retain spaces around `<`, `>`, `<=`, and `>=`. In
particular, `>=` is split into a generic close followed by assignment only for
the exact compact concept-declaration form `concept name<T>=...`; a comparison
never inherits generic-angle state across an assignment, statement boundary,
or unmatched delimiter.

Callable signature arguments retain that compact generic spelling, for example
`std::function<void(Event&)>` and `Handler<Result(Event&, Other*) mut>`.
Unnamed signature parameters follow the configured `ReferenceAlignment`, even
when their nominal types are imported from another source unit or separated
from their markers by comment trivia. Recognition is structural, not tied to
standard-library wrapper names, and does not change expression operator spacing.
Generic return types also retain compact angles after declaration modifiers,
including `export`, `constexpr`, and `unsafe`, as in
`export std::unique_ptr<Window> CreateWindow()`.

Constructor-local value parameters use the same compact clause, for example
`Buffer<uint64_t N>(T values[N])`. A brace after `(` or `,` in a call remains
an inline initializer (`make({1, 2}, {3, 4})`) rather than being formatted as a
statement block. This is syntax formatting only; the formatter does not infer
the selected fixed-array context. Explicit function and method values retain
the same generic-call form (`extent<4>()`, `first<int, 2>(values)`); a numeric
argument does not turn the angle tokens into relational operators.

Parameter and generic declaration defaults use ordinary assignment spacing,
for example `int choose(int value = fallback())` and
`T choose<T = int, uint64_t N = 2 + 1>()`. The formatter preserves complete
dependent value expressions and remains idempotent; semantic analysis decides
whether the parameter position, declaration kind, and expression are valid.

The same token distinction applies inside concept declarations and trailing
`requires` clauses. Concept applications retain compact generic angles while
their `&&`/`and` and `||`/`or` operators remain ordinarily spaced. Written
parentheses are preserved; formatting does not attempt to interpret or
validate the requirement semantically.

A requires-expression body, the brace after `requires` or its parameter
clause, is laid out like a block with one requirement per line. Each compound
requirement stays on one line with padded braces and a spaced arrow,
`{ sink.write(bytes) } -> int;`. The body's closing brace continues the
enclosing expression or clause, as in `} && requires(...) {` or a constrained
declaration's body brace:

```gti
int drain<T>(mut T& sink)
  requires requires(mut T& target) {
    { target.flush() } -> int;
  } {
  return sink.flush();
}
```

A trailing `requires` clause starts its own line, indented one level past the
declaration it constrains, and the declaration's brace or semicolon returns to
the declaration level:

```gti
T accumulate<Iterator, Sentinel, std::numeric T>(mut Iterator first,
                                                 Sentinel last, mut T init)
  requires std::input_iterator<Iterator> && std::accumulates_into<Iterator, T> {
  return init;
}
```

This is the style the shipped standard library and examples are written in;
before it was the formatter default, formatting `stdlib/std/numeric.gti`
joined the signature and its requirements into one long line. Because the
formatter has no `ColumnLimit`, the break is unconditional rather than
width-triggered. `RequiresClausePosition: SingleLine` keeps the clause on the
declaration line for projects that prefer it.

The clause is recognized structurally: `requires` introduces a clause only
where the grammar admits one, directly after a parameter clause and optionally
after the receiver qualifier `mut` or `&&`. `requires` is a GTI keyword, but the
formatter's recovery-oriented lexer does not assign compiler token kinds. A
non-clause occurrence is therefore formatted without clause indentation while
the compiler remains responsible for rejecting it as an identifier.

A `[[...]]` attribute list keeps one space after a preceding word, `)` or
comment on the same line, as in `export [[track_caller]] void f()`,
`else [[discard]] f();` and `if (ready) [[discard]] f();`. Consecutive lists
stay adjacent, as in `[[c_array(count)]][[link_name("values")]]`. A subscript
whose operand starts with a lambda capture is not an attribute list: its inner
`]` is followed by `(`, not `]`. The formatter does not move a misplaced
`export`; the parser's fix does.

A lambda's parameter clause, after its capture list, and a requires-expression's
parameter clause are parameter declarations, so their pointer and reference
markers follow `ReferenceAlignment` even when the parameter types come from
another source unit and inside a concept declaration:
`[](mut Window& window) -> void {}` and
`requires(mut T& sink, Bytes& bytes)`.

Lambda capture lists use ordinary comma and assignment spacing. The supported
call-argument spelling keeps the capture adjacent to the opening parenthesis,
as in `start([]() -> void {})`; later arguments retain comma spacing, as in
`submit(queue, []() -> void {})`. Comments retain their ordinary separation.
This rule also applies when the source breaks a line after the parenthesis.
The supported owned form is written `[target = std::move(source)]`; formatting preserves the
initializer expression and is idempotent, while semantic analysis—not the
formatter—decides whether it is the exact permitted move capture.
Statement boundaries inside a lambda body are relative to that body's opening
delimiter, so a lambda used as a call argument receives ordinary one-statement-
per-line layout even though the surrounding call still has an open parenthesis.
Semicolons in nested `for` headers remain inline. Closing call parentheses and
subscript brackets stay beside the body's closing brace, including empty and
nested lambda bodies; intervening comments keep their normal placement.

## Embedded markup

Procedural macro captures are opaque by default. The formatter keeps the
written invocation form, using `name! { ... };` or `name!({ ... });`.

The CLI and LSP use [package declarations](#package-provided-languages)
for `MarkupMacros: Auto` with a fallback for older Glazier releases.
In Glazier and projects with a direct official Glazier dependency, they select
`view!`, `eager_view!`, `glazier::view!` and `glazier::eager_view!`. A local
path dependency named `glazier` also qualifies if its package manifest confirms
that name. Discovery requires no download, build, macro expansion or
execution of project code.

Use `MarkupMacros: None` to keep markup captures opaque. To replace automatic
discovery, list the exact names of macros that use the same markup grammar.

```yaml
MarkupMacros: panel, ui::panel
```

Matching is lexical and does not resolve imports or aliases. An earlier
same-file macro declaration suppresses an unqualified match. With a current
compiler snapshot the LSP also requires a matching source-input prose range.
Only groups starting with a tag are eligible. Incomplete or unsupported
markup stays opaque.

Layout indents nested elements by `IndentWidth` and splits attributes onto
separate lines for multiline values or opening tags over 100 bytes including
indentation. Whitespace-only runs between children can change. Quoted values
and runs containing prose retain their bytes, including spaces around
interpolations. This can keep text beside the closing delimiter of a long
opening tag. Ordinary braced GTI expressions and handlers use GTI formatting
and must retain their token spellings. The formatter preserves complex
interpolations containing comments, nested macro calls or inline markup
branches. Tag and attribute semantics remain with the library.

## Package-provided languages

A package can ship an optional `gti-tooling.toml` next to `gti.toml`. Include
it in the published package. Existing toolchains ignore this file. For
example, a library with a simple query syntax can provide the following.

```toml
[embedded.query]
macros = ["sql", "db::sql"]
language = "sql"
formatter = "lines"
break-before = ["FROM", "WHERE"]
```

The table name is a local label. Each spelling names one source macro,
without the bang. The editor uses the [installed Tree-sitter
language](lsp.md) named by `language`. Parser names use lower-case ASCII
identifiers and exclude `gti`. Omit `formatter` for highlighting alone.
For GSX select `language = "gti_markup"` with `formatter = "markup"`.
An explicit `MarkupMacros` list takes precedence for those spellings.

The driver reads the containing package and direct dependencies only.
Path packages require a readable manifest. Git and registry packages need
a resolvable locked graph with verified local sources. Invalid or missing
data is ignored. Files must be regular, non-symlink TOML up to 64 KiB.
There can be up to 128 spellings and 128 break words per entry. Distinct
bindings for one spelling at the same priority disable that spelling.
A containing package overrides its dependencies. This is lexical selection
and grants no permission to import modules, build, fetch, or run scripts.

The declarative `lines` layout puts the body on indented lines and breaks
before exact, case-sensitive whitespace-separated words. It preserves
existing line breaks between words and quoted string contents, and skips
groups with braces, escapes, dollar signs or common comment markers. Use
it only where this whitespace policy is appropriate. It does not implement
a SQL grammar.

For a custom layout, choose an adapter identifier such as
`formatter = "query-format"`. A dependency can never supply a command.
To enable the adapter on a machine, set `GTI_TRUSTED_FORMATTERS` in the
CLI and LSP environment to the absolute path of a developer-controlled
TOML file containing a mapping such as the following.

```toml
[formatters]
query-format = "/opt/my-tools/bin/query-format"
```

Only grant this to trusted programs safe for arbitrary input. Any project
can request an enabled adapter when formatting, including format-on-save.
It runs with developer privileges in its executable's directory, without
shell expansion or arguments. The adapter receives the bytes between the
braces on stdin, including surrounding whitespace. It gets decimal
`GTI_FORMAT_INDENT_WIDTH`, `GTI_FORMAT_BASE_COLUMNS` and
`GTI_FORMAT_INSERT_SPACES` (1 or 0). Write the replacement body alone to
stdout, keep stderr empty (streams are combined) and exit zero. Missing
adapters, failure, a one-second timeout or output beyond the compiler's
syntax byte limit leave the group opaque. GTI verifies the outer boundary,
interpolation bytes and the sequence of non-whitespace bytes. Preserving
significant whitespace and idempotence are the adapter's responsibility.

## Dot method chains

Set `BreakMethodChains` in `.gti-format` to choose a layout for consecutive
dot method calls. A continuation is indented one `IndentWidth` beyond its
enclosing expression. A nested call chain has its own layout.

With `Preserve` (the default), the formatter keeps line breaks before or
after a method dot and normalizes indentation. Inline portions stay together.

```gti
return view().style(base)
  .child(header).child(body);
```

With `Compact`, the formatter joins method calls where comments and ordinary
block or blank-line rules allow.

```gti
return view().style(base).child(header).child(body);
```

With `OnePerLine`, the first method stays with the receiver and each
following method starts on a continuation line.

```gti
return view().style(base)
  .child(header)
  .child(body);
```

With `OnePerLineIncludingFirst`, every method in a chain of two or more
calls starts on a continuation line.

```gti
return view()
  .style(base)
  .child(header)
  .child(body);
```

Under `OnePerLine` and `OnePerLineIncludingFirst` the chain breaks are the
formatter's own, so they do not make an enclosing brace initializer
multiline: `std::string next{value.text().substr(0, 2)}` keeps compact braces
around its broken chain on every pass.

The formatter recognizes balanced method-call segments. Field selection and
qualified names keep their ordinary spacing rules. Macro arguments keep their
opaque contents, and comments retain their source attachment. These policies
apply independently of line width.

## Constructor initializer layout

To put each member initializer on its own line after the colon:

```yaml
PackConstructorInitializers: Never
BreakConstructorInitializers: AfterColon
ConstructorInitializerIndentWidth: 4
```

```gti
http_service(std::http::client client, std::http::url base_url) :
    m_client_(std::move(client)),
    m_base_url_(base_url.clone()) {}
```

The continuation width is relative to the constructor declaration, including
inside namespaces and classes. `BeforeColon` instead starts a new line with
`: first(...)` and aligns subsequent targets beneath `first`. The constructor
body returns to declaration indentation; `BreakBeforeBraces` still controls
its brace, and an empty body remains compact under `Attach`.

`BinPack` retains the existing compact behavior without width-based wrapping.
Only the two documented packing and colon styles are implemented; fit-based
packing, `BeforeComma`, and `AfterComma` remain unsupported configuration values.

A structural layout pass identifies constructor parameter clauses, optional
requirements, initializer targets, separator commas and the body boundary.
Balanced argument subtrees are opaque to this pass, preserving nested calls,
generic arguments, collections, and lambdas. Comments and lexical tokens are
preserved. Incomplete lists without a recognizable body boundary retain the
ordinary recovery-oriented layout; formatting does not invent missing syntax.
This mandatory-break policy is independent of line length and uses the same
formatter/configuration implementation for direct callers and the LSP.

## Deliberate next phases

The next low-risk style controls can build on the current structural state:

- `TabWidth`, `ContinuationIndentWidth`, and namespace indentation;
- custom brace wrapping for records, functions, namespaces, and control flow;
- empty-block and access-label empty-line policies;
- spaces within parentheses, brackets, generic angles, and initializer braces;
- include/import grouping or sorting only with an explicit proof that a rewrite
  preserves visibility and declaration order (current source-unit/module rules
  are already defined; this is a formatter transformation requirement); and
- format-disable regions with explicit GTI comment markers.

`ColumnLimit`, width-sensitive argument and constructor-initializer packing,
general continuation alignment, operator wrapping, and consecutive-declaration
alignment should arrive together with a real layout layer. That layer should build candidate
logical lines, measure display columns, select legal break points, and choose a
stable minimum-cost layout. Adding isolated string-length checks before that
model would make formatting nonlocal, fragile, and difficult to keep
idempotent.

Any new option must include direct option parsing coverage, representative
formatter output, idempotence, comment/string preservation where relevant, and
an LSP configuration-discovery test. Unsupported clang-format keys must not be
silently treated as implemented GTI behavior.
