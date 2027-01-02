# GTI Language Server Architecture

Status: Current implementation, with future symbol/index work explicitly
separated below.

Concept tests in expression positions use the constraint resolver's concept
symbol and type-argument occurrences. Hover, definition, references, semantic
tokens and wrong-arity diagnostics therefore use the same identities as a
requires-clause application. An incomplete angle application may temporarily
produce parser diagnostics; a repaired buffer rebuilds those compiler facts.
Tree-sitter distinguishes a concept application from an explicit generic call,
and formatting retains compact type angles before Boolean operators.

Associated type families use compiler-owned protocol member and input-binder
symbols. Declaration, conformance definition and projected member uses share
the exact contract identity; renamed family inputs retain their own independent
declarations. Hover uses the application occurrence's semantic type, definition
targets the protocol contract, and type completion after `C<P>::` offers its
declared members with their parameter lists. Alias validation publishes these
occurrences after conformance registration, avoiding stale early projections.
Tree-sitter marks each family declaration/definition as its input scope; the
formatter recognizes the parameter clause before a `using` definition's `=`.
No protocol-side family lookup or substitution is introduced.

Generic payload enum variant hover and completion use exact occurrence and
candidate types with the retained semantic instance signatures. Defaults and
transparent aliases print the same canonical owner and substituted payload
types. Definition and documentation still target the primary declaration.
Generic binder identities, optional `class` spelling and dirty dependency
overlays follow the existing snapshot/navigation protocol; the LSP does not
perform generic substitution itself.

Since 0.449.0 the source-defined global `expected` class and `unexpected`
function use ordinary type/function symbols, generic syntax, and call
occurrences. Neither spelling is an editor keyword or builtin-type exception.
Tree-sitter uses `user_type` and `call_expression`, while semantic highlighting
and navigation continue to follow the compiler-selected library declaration.
Formatting uses the same generic-type rules as unrelated imported classes; it
does not reserve these identifiers.

### Toolchain selection in Neovim

The opt-in `vim.g.gti_toolchain = "gtiup"` integration delegates installation
and channel selection to the toolchain manager. Its release prefix contains
matching compiler, LSP, standard library, runtime and Tree-sitter parser; the
editor never downloads updates itself. An explicit `gtiup update lsp` can
activate a compatible independently published adapter while preserving the
compiler, standard library and parser bytes. Restart the LSP client afterward;
`gtiup which gti_lsp` resolves the new immutable prefix. A shared frontend or
semantic change requires a complete toolchain update instead. See
[compatible LSP updates](build-and-driver.md#independent-compatible-lsp-updates). `gtiup which gti_lsp` runs from each
client's project root before the RPC process starts. Existing `gti.toml`, `.git`
and `CMakeLists.txt` root-marker priority is preserved; `gti-toolchain` is a
fallback marker, so an inherited workspace selection does not collapse nested
projects into one LSP root. The real selected binary,
rather than a proxy's location, determines the matching parser path. Explicit
`GTI_*_PATH` overrides continue to take precedence. A failed managed selection
never falls back to a plugin-local or arbitrary PATH compiler.

The legacy self-installing mode remains compatible. Managed mode disables its
build hook and PATH prepend, and does not compare the compiler's semantic
version to the plugin checkout's VERSION. `GTIInfo` reports the manager and
selected binaries; compiler/LSP version disagreement remains visible.
Tree-sitter parsers are process-global in Neovim: after one selected parser is
loaded, buffers selecting another parser fall back to regex syntax with a
warning. Query compatibility is checked before enabling structural highlights.
Separate editor instances can use different grammars. Separate LSP clients
can already use different toolchains within one instance.

The plugin selects `queries/` beside the installed `parser/gti.so` before
the first buffer attaches. It reads GTI and `gti_markup` highlights,
injections, indentation, folds, locals and rainbow delimiters as data,
without adding the install prefix to `runtimepath`. Markup inherits the
installed GTI query for each kind. Neovim's explicit query API replaces
cached runtime queries for those kinds, including checkout overrides.
An incomplete or incompatible bundle disables structural highlighting
with a warning. A legacy parser with no bundle continues to use plugin
queries. Update the plugin once for this selection behavior. Restart
Neovim after switching parsers. `:GTIInfo` shows the selected query source.

### Embedded markup highlighting

Neovim injects `gti_markup` into markup-shaped braced arguments of
`view!` and `eager_view!`, including their `glazier::` spellings and the
parenthesized form. This is a lexical hint and works in an unsaved buffer
before the server has a project snapshot. An unrelated macro with the same
spelling and a leading tag can receive these colors. The query never decides
which declaration the compiler resolves.

Both language names use the selected GTI parser binary. A braced template
is a separate Tree-sitter start shape. The host preserves balanced groups
and the injection supplies elements, attributes, prose and GTI expressions.
The expression nodes share GTI's grammar and highlighting queries, including
lambda bodies and nested macros. The compiler and LSP remain responsible
for name resolution, type information, diagnostics and navigation. A parser
without template support keeps its ordinary GTI highlighting.
When the theme leaves tag attributes or delimiters undefined, the plugin
links them to `Special` and `Delimiter` for this injection only.
With `rainbow-delimiters.nvim`, both ends of an element share one nesting
color, including the name and angle brackets. Self-closing tags use their
sibling depth. The plugin's configured palette controls the colors, and
attribute names and string values keep their ordinary theme highlights.

At buffer attachment, the plugin checks the nearest `.gti-format` for
`MarkupMacros`. `Auto` uses the names above. `None` disables the injection.
An explicit comma-separated list such as `panel, ui::panel` replaces the
defaults. Reopen the file after changing it. The plugin reads only this
option from regular config files up to 64 KiB and performs no project lookup
while typing. Highlighting loads no executable code from dependencies.

To test live captures after building `gti_tree_sitter`, run
`nvim --headless -u NONE -i NONE -l test/markup.lua ../build-release/gti.so`
from `tree-sitter-gti/`.

For [package-provided languages](formatting.md#package-provided-languages),
the server advertises `experimental.embeddedLanguagesProvider`. The plugin
requests `gti/embeddedLanguages` with a `textDocument.uri` on attach.
The response maps written macro names to installed Tree-sitter language
names. An empty value suppresses a conflicting binding. No parser paths,
queries or commands come from the package. Install the desired parser and
highlight queries separately. Missing parsers leave ordinary GTI highlighting.
For languages other than the bundled markup parser, injection covers the
inside of a complete brace group, including in `name!({ ... })`. Edits to
invocations use the live buffer. Reattach the client after editing package
metadata. Run `nvim --headless -u NONE -i NONE -n -l
tree-sitter-gti/test/embedded.lua build-release` from the repository root
for an end-to-end example using Neovim's Lua parser.

The LSP is an adapter over compiler-owned semantics:

Typed macro declarations and explicit `name!(...)` calls retain compiler-selected
declaration identities. Hover/signature text prints `#macro`, preserving an
explicit result type (including written `void`) and omitting only the generated
implicit `void` type. Definition
navigation and exact overload selection come from the same frontend records;
the protocol does not infer expansion semantics from `#` spelling or names.
Incomplete signatures, legacy-attribute migration and mixed macro/function
overloads publish ordinary compiler diagnostics through current snapshot and
UTF-16 conversion rules.

Procedural interpolation queries use the retained caller spans in the checked
expansion: hover, definition, rename and incomplete member completion share the
ordinary language-query path. Markup failures retain library-authored primary
and related locations with the same codes/messages as CLI diagnostics.
For a source macro the loaded unit records prose byte ranges. Semantic token
and comment scans skip these bytes, while the position mapper reads the
original UTF-8. Completion excludes prose and keeps embedded GTI visible.
Formatting uses the same [embedded markup](formatting.md#embedded-markup)
selection as the CLI. A matching document generation restricts selected
groups to known source-input ranges. Other groups retain their bytes.
Without a matching snapshot, a divergent group boundary leaves the buffer
unchanged.
A procedural macro's decoded string subspan arrives as a compiler source-byte
range. The diagnostic adapter converts it with the same UTF-16 position index
used for any written source range. A
`didChange` version that is not newer than the open document's accepted version
is ignored before mutating text or invalidating its snapshot. Cancellation and
generation checks still protect in-flight work.

### Read-only macro expansion inspection

`LanguageQueries::macroExpansion` selects a retained checked macro invocation
by its parser-owned source range and reads `SemanticModel::macroExpansionSites`.
It also exposes retained procedural expression aliases without executing a macro
inside an editor query. It renders substituted argument expressions, nested expansions, hygienic local
bindings and control flow as explanatory GTI. Display-only local labels
`name__macro_local_N` follow checked binding identities, not equal identifier
text. The display is not executable source, an ownership proof or a backend
input. It never triggers concrete semantic analysis or changes the snapshot.
Calls with no retained expansion, or several distinct concrete expansions for
one written invocation, return no result instead of guessing an instance.
Less-common argument syntax not represented by the display printer is marked
with an explicit omission comment. Output is deterministic and capped at
16 KiB, 4096 visited nodes and 64 levels; truncation is explicit and UTF-8 safe.

The server advertises
`experimental.macroExpansionProvider = { method: "gti/inspectMacroExpansion",
readOnly: true }`. The custom request takes normal `textDocument` and UTF-16
`position` fields, with an optional `textDocument.version`. Its result is
`null`, or owned `uri`, `version`, invocation `range`, declaration location,
`languageId: "gti"`, `readOnly: true`, `text` and `truncated` fields. It shares
the existing semantic snapshot queue, dirty dependency overlays, cancellation,
close/reopen and generation rejection. A supplied stale version produces LSP
`Content modified` (`-32801`); no source edits or executable commands are sent.

Neovim's `:GTIExpandMacro` requests this view at the cursor and opens an
unmodifiable, read-only `nofile` scratch split; `q` closes it. The adapter
discards responses when a source/dependency buffer changed while waiting.
There is no automatic replacement of a macro call with its displayed text.
Definition navigation targets the written binder of a macro-local variable;
references and rename join only exact written declaration identities across
retained expansions, without including same-spelled caller or shadowed names.

Concrete static methods on interfaces use the same compiler-owned method
symbols, selected calls and qualified completion as static class methods.
Hover and definition retain the exact declaration identity; semantic tokens
mark the function static rather than treating it as a virtual requirement.
The LSP publishes the frontend's interface/static restrictions, including pure
or virtual static declarations and instance method bodies, without
reconstructing those rules in the protocol layer. Bodyless static declarations
follow the ordinary declaration-snapshot contract rather than becoming abstract
requirements: editor snapshots can retain them, while closed artifact requests
diagnose a selected missing implementation with `GTI-S2106`.

Local `auto&`/`mut auto&` declarations publish the compiler's concrete reference
type and access in inferred-type hover. Uses retain the reference binding's
definition identity. Switching between value/reference spelling, incomplete
initializers and unsaved owner declarations is handled by the existing snapshot
generation and dependency invalidation, not protocol-side inference.

```text
JSON-RPC/LSP
  -> protocol conversion in src/lsp/main.cpp
  -> open-document state and generation checks
  -> exact frontend source snapshot / bounded parsed-unit cache
  -> immutable FrontendResult snapshot
  -> LanguageQueries / SemanticDatabase
```

After a document edit, the worker loads and parses the configured source graph
once. At that boundary the LSP can publish diagnostics for the edited file from
source loading, lexing and parsing. It uses the compiler's actual imports,
conditional branches, error limit and source ranges. The worker then transfers
the same program and source graph to semantic analysis, HIR and MIR. Publication
runs outside the compiler crash guard and checks both the document generation
and the inputs read by the parser. Parser, semantic and isolated body diagnostics carry their compiler repairs
as soon as the producing stage publishes them. Each partial publication binds
its repairs to the root generation and the dependencies that stage checked.
Within a compiler diagnostic batch, primary spans, related locations and fixes
share one immutable copy of each referenced source. The adapter builds a line
index once per source, records UTF-16 ranges, and reuses those ranges for
publication and code actions. The analysis trace reports the number of retained
diagnostic source buffers as `diagnosticSourceBuffers`.
Exact undo rebinds verified repairs to the restored document version.
Definition and reference lookups use the completed snapshot.

On open, clients can request progressive diagnostics with the boolean
`initializationOptions.openFileDiagnostics`. The bundled Neovim configuration
enables it. Standard `textDocument/publishDiagnostics` notifications for the
open URI carry the document version and an extra `gtiDiagnosticStage` field
while verification is pending. A `syntax` notification reports parser or
loader findings. A `declaration` notification reports errors from the first
completed entry-file declaration with reportable errors. If that stage has no
findings, `typeChecking` reports the primary semantic result. An empty list at
this point means primary type checking found no issue in the open file.
Generic instantiation, cross-function effects and MIR borrow and lifetime
verification can still report errors for the same version.

After an edit, the same opt-in lets the compiler query a name in the edited
declaration as soon as it registers the current project's signatures. An
isolated semantic worker checks the enclosing function with its type parameters
and requirements, or uses the conformance validator for a pattern or associated
type. A `nameLookup` notification reports the compiler's error at the edited
identifier. Local spelling repairs can accompany this lookup or the isolated
body check. The body check verifies that the suggested binding still has the
reported spelling in the edited function or its unchanged header. Retyping a
misspelling can replace a verified repair when the compiler produces a new
repair for that same token. Before the lexical walk has established namespace values, the
query admits a missing name only when its spelling occurs nowhere else in the
active input tokens. Compiled inputs without that evidence, source macros and
potentially discarded compile-time paths use the ordinary checks.

A completed local spelling error can also clear before the first verified
snapshot exists. With progressive diagnostics enabled, the edit must apply
the single compiler fix exactly to its original bytes. The isolated worker
checks the current concrete function after declaration registration. It
must have no diagnostics or unmet body demands. The corrected token must
resolve as a reference to the suggested ordinary local or parameter at the
same declaration span. Only the matching finding can be withdrawn at
`nameLookup`. An open generic, a different binding or a failed check leaves
the completed error for the ordinary pass. Full MIR verification continues.

When an edit replaces that identifier and the compiler observes a binding at
the same occurrence, the server can withdraw its own provisional error. Each
retained finding must still have current primary, related and fix-it source
text. An imported declaration edit can also trigger a recheck of a previously
rejected constructor call in an unchanged caller. Once the compiler registers
the new signatures, it checks the enclosing function and looks for a resolved
construction at the original call token. A `callResolution` notification
withdraws that specific overload error when the compiler confirms the call.
Other findings remain until their owning checks run. A corrected name
can therefore disappear from the editor before MIR checks the document and its
callers. Exact restoration of a verified buffer still restores its warnings.

When a previous full check stopped at the primary type check, the editor
records that origin on its errors. A clean `typeChecking` result can retract
the set if the root has a verified baseline with current inputs and every
previous diagnostic belongs to that check and the edited file. This also covers semantic errors from parser recovery. Looking at the
diagnostic phase alone would be insufficient because instantiation and MIR
can issue semantic diagnostics too. A warning or a later finding prevents
this replacement.

The worker performs the ordinary configured analysis and its verification
fallbacks. It hands an owned diagnostic list to a publisher outside crash
recovery and continues checking. On open, once the compiler registers the
project's declarations, it can answer hovers over ordinary function and method
names, enum names and type aliases in the open file. These replies use the
resolved signature, declaration documentation and exact name range. They can
arrive before the first type-check diagnostics. A generic callable can acquire
contracts from its body, and separate declarations and definitions can share
documentation. Those hovers wait for the existing semantic checkpoints.

A completion inside a named import uses the source loader’s module registry
and authored spans as soon as the source graph is available. It skips parsing
and checking the loaded function bodies for that request.

A completed snapshot indexes the raw editor text on its first hover. Further
hovers on that generation share the immutable bytes and line starts for both
the cursor and response range. An edit retires that index along with its
snapshot. Completion lists and document outlines also share a UTF-16 position
index across their items; candidates with the same replacement span share its
converted range.

At a successful primary type check the worker publishes the full set of
declaration hovers while MIR verification continues. A hover over a use and
other semantic queries wait for the completed snapshot. Edits and dependency changes invalidate these results.
Each partial publication checks the root generation and the sources
actually read, preserves other roots’ diagnostics, and finishes before the
completed publication. Clients that omit the option receive the completed
open-file result as before.

The syntax stage can withdraw an earlier syntax diagnostic when a repair
parses successfully. If that publication would hide a semantic diagnostic
from an older version of the file, it waits for the complete result. Other
roots continue to contribute their own diagnostics.

For a warm edit inside one function, the server can publish body-local type
errors as soon as the compiler checks that function. The parser records the
function's braces. The query requires identical source outside those braces,
reparses the body, and uses the original declaration and its lookup environment
in an isolated semantic model. Each retained, verified root with no errors
keeps its body query context and published warnings alongside its frontend.
On an edit, the server transfers that root's context to the single foreground
worker before releasing the old snapshot. Opening or finishing analysis of
another file no longer displaces the edited root's recovery state. Editing a
different verified root transfers ownership to that root. Dependency and
project changes invalidate the baseline. Newer edits cancel earlier queries,
and publication checks the document generation.

The source loader chooses each written procedural invocation's input grammar
(source or tokens) from the import prefix before its brace, and semantic
analysis rejects a choice that disagrees with the resolved signature. The
query keeps no prefix index, so it rescans the document with the loader's
recorded choices (`SourceUnit::proceduralSourceGroups`). A brace before the
first changed byte has the same prefix and keeps its choice. A brace in the
unchanged text after the edit is the same brace moved and keeps its choice,
but the edit may have changed what the call's name resolves to (a local
`using`, for example). If the query then reports a macro error at such a
call, it declines and the complete frontend reports the call. A brace inside
the changed text has no recorded choice, so the query declines.

A completed type environment can also serve local type queries if MIR
rejected only imported code. Every error, related location and repair must
be in a known source outside the edited file. In this case the query cannot
issue a borrow proof or label an undo as verified. The full check still owns
the dependency errors. An undo restores their original locations, while a
different edit cannot resurrect a finding dropped by a later full check.
The server releases this extra type environment once the new root passes
primary checking so it need not coexist with the next program's HIR and MIR.

For a concrete body, the compiler can report overload candidates and field
spelling suggestions using declarations in unchanged dependencies or before
the edited body. The field replacement must match the original declaration
and edit just the failed name. A related declaration after the body could
have moved, so the complete frontend supplies that diagnostic. Consteval
notes at the exact expression just diagnosed are current. A text operand
error in a function returning a string view can appear early, but clearing
it through a body query requires fresh borrow verification.

After a root rejection, returning to the identical text with unchanged
dependencies can restore the failed diagnostic set (`diagnosticRestoration`).
This makes no claim of successful verification. A completed primary check
with an isolated body error can also support a change in a different
function. The worker checks the edited body and rechecks the other body
at its new location. It requires an exact match of the other error after
adjusting its primary location. If a note or suggested fix could have moved
with the edit, the worker declines.
If there was also a failure in the edited function, the old check must
reproduce that failure before replacing it. More complex failures defer
to whole-program analysis. The server can release the failed checker once
the foreground query finishes and the next analysis takes over.

In a generic function or method, the query enters the same type-parameter
and requirement scopes used to check the original definition. It can report
an undefined name in the edited body, including inside a lambda, and a missing
member of an enum whose qualifier resolved. A successful
lookup alone cannot withdraw an error or certify a concrete instantiation.

A clean local result for an eligible concrete body can retract the query's own
errors. Restoring the exact verified source restores the original diagnostic
set, including warning ranges and related information, while dependency and
project inputs remain current. During a partial check, warnings with locations
in the changed document wait for current source. Staged clients see
`bodyChecking` for local type diagnostics and `verifiedRestoration` for undo.
After a parse failure, the server retains the reported diagnostics and the
failed text for that root. If the user repairs the body with different text,
the isolated checker can replay the failed body. It can withdraw the recovery
diagnostics only when it reproduces the complete published set, including the
source ranges and related information, and can check the new body. An error
from another declaration remains the responsibility of the full check.

For an eligible body edit with valid types, the worker lowers that function
and its concrete callees against the retained semantic facts. It runs the
compiler’s MIR borrow and cleanup checks. A rejection owned by the edited
function can publish immediately, together with its local loan locations.
A subsequent repair can withdraw that rejection after the same checks pass.
Clients that enable staged diagnostics see `borrowChecking` on these updates.
Incomplete lowering, nonlocal findings or a changed dependency defer the
answer to project verification.

The complete frontend still checks callers, lifetimes, cleanup and MIR for
every settled edit. Its diagnostics replace the partial result and its snapshot
serves navigation and other requests. A failed lookup of a simple parameter type can appear at
`nameLookup` after registration of the current signatures. It cannot clear
a previous finding. Other declaration edits, compile-time bodies and
functions with inferred reference results generally require full analysis.

Full verification shares compiler-owned dominance and cleanup-path proofs across
revisions. Within one revision the compiler lowers callees first and
iterates within recursive groups. The frontend trace reports body lowerings,
structural proof hits and whether the finished snapshot passed MIR.
These counters describe the complete check separately from early diagnostics.
See [MIR lowering and verification](mir.md#lowering-and-verification).

Missing-definition diagnostics from concrete generic instances retain the
frontend's outer requesting call as primary, including calls through an included
library or a constructor. Related locations still identify the selected internal
call and its bodyless declaration. The LSP performs only source URI and UTF-16
range conversion; it does not infer caller attribution from public type names.

Protected sections use the lexical keyword token and ordinary formatter/Tree-sitter
syntax. Compiler-owned completion filters fields and each selected overload with
the same declaring-class and static receiver rules as source analysis; base and
sibling receivers do not advertise inaccessible protected members. Hover and
navigation retain the original declaration identity, and `GTI-S2007` retains
use/declaration spans through ordinary snapshot and UTF-16 conversion.

## Code Snippet Completions

`LanguageQueries::complete` combines semantic candidates with a small static
syntax-template catalog in `src/compiler/language_snippets.cpp`. The real parser
records the completion marker's declaration, ordinary class/struct member, or
statement boundary and its enclosing type name. The frontend retains this
editor-only value, including on parsed-unit cache hits; it contains no semantic
IDs or AST pointers. The catalog does not infer scopes from text, resolve names,
or add syntax. No additional parse or dependency load is needed for snippets.

Declaration templates cover classes (including a generic skeleton), structs,
interfaces, scoped enums, namespaces, aliases and free functions. Ordinary
class/struct member templates add owner-named constructors and cleanup bodies,
read-only/mutable methods and initialized fields. Statement templates cover
conditionals, indexed/borrowed-range loops, switches and unsafe blocks. Labels
are prefix-filtered, and exact semantic candidates rank ahead of templates.

The lexer recognizes complete keyword triggers only in completion-marker
scans. Ordinary lexing/parsing is unchanged, and completion markers are excluded
from comments, strings and character literals, including unterminated forms.
Expressions, member/qualified-name lookups, inactive code and unresolvable
source configurations do not receive syntax templates. The edit replaces the
whole current word, including a suffix after the cursor; the protocol layer
converts that compiler byte range to UTF-16.

Templates use LSP snippet items (`kind = 15`, `insertTextFormat = 2`) with tab
stops and linked placeholders, and are offered only when the client advertises
`completionItem.snippetSupport`. The compiler query opts into templates only for
these clients, preserving the plain client's full semantic candidate budget and
ranking. Existing semantic-call completions keep their
plain-text fallback. Generation rejection, cancellation, dirty overlays and
close/reopen use the existing completion worker; snippets introduce no separate
cache, worker, edit command or client-specific snippet format.

## Semantic Source Of Truth

Source modules use the same manifest module maps, source graph, export
publication, and re-export traversal as compilation. Symbol completion only presents
the candidates supplied by semantic lookup; hover and definition use resolved
occurrences. An inferred value of a private type can still present its ordinary
public members without exposing that type's name as a namespace candidate.
Dirty interface overlays invalidate consumers through the existing dependency
generation machinery, and closing an overlay restores the on-disk surface.
Registered implementation files are retained source dependencies as well.
The analysis also retains the authored and resolved paths of embedded binary
inputs for file-change notifications. It reads their saved bytes for each
new source analysis and uses the frontend's resolved static byte-span type
for hover. An edited body containing an embed takes the full source-load
path so changes to the argument or its origin cannot reuse an older input.
Project resolution also supplies the default discovered module map. Saved `.gti`
creation, removal and header changes refresh project snapshots even when no
previous import edge named that file. A normal `textDocument/didSave` also
refreshes membership when the compiler's saved leading module declaration has
changed, including a newly saved file; this does not require watcher support.
Body-only saves retain their existing analysis instead of scheduling it again.
Membership is discovered from saved files;
unsaved contents of existing members still use ordinary frontend overlays and
dependency generations. An unsaved new/renamed module identity becomes available
to named imports after saving. Discovery performs no builds or dependency fetches.
Out-of-class bodies, in-class declarations and calls share one semantic method
symbol; definition navigation points at the body, while references include
both declaration and definition. Body parameter names belong to that body and
can be renamed locally. The existing conservative restriction on renaming
public/non-local symbols remains in force. The protocol does not independently
match signatures or load implementation files.
Unrelated semantic errors do not suppress module completion. Named-import
completion uses the source owner’s public module map and direct aliases,
including dotted logical names; it never scans dependency-private files. The
loader retains resolved, unresolved, and incomplete import facts with exact
name spans and a token-derived completion prefix. Hover, definition, and
references consume those facts and registered implementation membership.
Unresolved imports have no invented definition target. Semantic tokens classify
retained module-name segments as namespaces, including incomplete names; only a
resolved compiler-trusted standard target receives the default-library modifier.
Interface header names additionally carry the declaration modifier. These tokens
consume the loader's ranges rather than reparsing module syntax. Authorized lookup paths
and separate authored lookup paths remain notification dependencies even when an
interface is absent. Incomplete recovery retains only the last valid dependency
snapshot for unchanged root text plus current incomplete facts, bounding repeated
invalid retargets without retaining stale semantic output. Opening an unsaved
interface or creating it on disk refreshes consumers. Publication checks their
captured source generations to reject stale creation/deletion results. Protocol ranges convert
retained byte spans to UTF-16, including comments and non-ASCII text before names.
Module rename remains conservative; no textual path-rewrite fallback exists.

`FrontendResult` retains the recovered AST, `SemanticModel`, `SemanticDatabase`,
HIR/MIR, source graph, source text, and diagnostics together. The LSP retains a
`shared_ptr<const FrontendResult>` in each `AnalysisSnapshot`. This keeps AST
pointers and snapshot-scoped symbol IDs valid while a request reads them.
Compatible snapshots may share immutable parsed statement trees through the
frontend cache, and every snapshot constructs a fresh semantic model and
database. The application cache carries closed return facts without
syntax pointers or symbol IDs. The separate instance cache can carry
concrete deltas of compiler-trusted declarations with library-only arguments.
A later snapshot validates every identity they carry before reuse (see
"Reusable frontend work").

`LanguageQueries` is declared in `include/gti/language_queries.h`; reusable
hover, completion, definition, and signature rendering compile in
`src/compiler/language_queries.cpp`. Semantic tokens use compiler symbol and
occurrence facts for identifiers and lexical facts for keywords, literals,
operators, and comments. Line and block comments are split into per-line LSP
tokens with UTF-16 lengths; delimiters inside literals are excluded. Lexical
tokens and comments each advance through source in byte order, accumulating
UTF-16 columns. Their ordered streams are merged for the protocol response. The
protocol layer must not repeat name lookup, overload selection, type rendering,
or declaration parsing.

JSON-RPC admits only valid UTF-8 document text. Compiler byte offsets are
converted to LSP positions at the protocol boundary; Unicode
supplementary scalars count as two UTF-16 code units, CRLF counts as one line
break, and an explicit leading BOM occupies one UTF-16 position before the
first token. The compiler remains the authority for BOM placement, ASCII token
spelling, and `GTI-L0013` through `GTI-L0015`; the LSP publishes those exact
diagnostics and clears them on the next valid generation.

Contiguous `///` blocks are normalized by the lexer as leading trivia on the
following declaration token. The parser transfers that Markdown onto the
declaration, and semantic analysis attaches the same value to the exact
`SymbolRecord`. Hover reads documentation through the occurrence's selected
symbol, so declaration, type, field, constructor, and overload-selected call
sites agree across entry files, included sources, and dirty dependency
overlays. The protocol adapter places the documentation after the canonical GTI
signature and does not search source text for comments.

Completion and signature help publish the same symbol-attached value.
Completion candidates carry each resolved symbol's documentation — a function
overload resolves its own declaration's symbol rather than the shared
overload-set scope entry — and signature help attaches the selected
callable's documentation through the call-site occurrence hover already uses.
The protocol adapter emits LSP `MarkupContent`, following the client's
declared `documentationFormat` for completion items and signature information
exactly as hover follows `contentFormat`; an undocumented symbol omits the
field. No consumer parses comments or stores documentation independently.

Compile-time conditions retain loader-resolved inactive token spans in each
`SourceUnit`. Semantic tokens apply the `inactiveCode` modifier to those spans;
the loader also retains the exact `defined` operator and configuration-flag
name roles it resolved. Flag names receive the LSP `macro` type even in an
inactive condition, while `#define` and `defined` remain owned by the more
precise Tree-sitter captures. Other directive keywords retain their existing
LSP `macro` classification. Other unresolved identifiers in inactive branches
receive lexical variable classification only, so an inactive branch can fade
without being semantically analysed or fabricating hover/definition results.
Clients that do not consume semantic-token modifiers remain unaffected.
Inactive punctuation also receives an operator token carrying `inactiveCode`;
active punctuation remains syntax-owned. The Neovim plugin supplies a
language-specific default `@lsp.mod.inactiveCode.gti` link to `Comment` and
reinstates that default after colorscheme changes without replacing explicit
theme/user styling. Its `LspTokenUpdate` overlay uses the server's modifier at
semantic-token priority + 3, above ordinary type/modifier colors. The native
semantic-token engine removes those overlays when a new result arrives.
The Neovim integration links GTI's language-specific macro token to the
client's generic `@lsp.type.macro` group, matching other LSP languages and
leaving the selected colorscheme in control of its color.

The `sizeof` and `alignof` reserved words use the compiler's operator token
classification, while invalid operands publish the shared `GTI-S2063`
diagnostic. The LSP does not evaluate layout or maintain a second supported-type
list.

Restricted arithmetic, remainder, bitwise, shift, compound-assignment, and
prefix-decrement overloads follow the same boundary. Tree-sitter and the LSP
classify their written punctuation as operators, while declaration contracts,
exact member selection, candidate locations, and no-synthesis diagnostics come
from the compiler snapshot. The protocol layer does not emulate C++ overload
lookup or maintain its own overloadable-operator list.

C++ core keyword spellings likewise use compiler lexical classification. An
invalid identifier use is published as the shared parser diagnostic
`GTI-P0002`, and the spelling remains a semantic `keyword` token while the
document is invalid. The protocol layer does not maintain its own reserved-word
list.

Canonical concept and callable rendering follows the same rule. Compiler
queries format multi-parameter concept applications and a selected function's
resolved trailing requirements from AST/semantic records; hover and completion
must not reconstruct `requires` syntax or capability meaning in the protocol
adapter.

Bounded member requirements render their compiler-owned
`requires(T& value) { { value.method() } -> R; }` signature in concept hover.
An explicitly unsafe compound requirement retains `unsafe { ... } -> R` in
that signature. Ordinary unsafe methods use the existing resolved function
contract for hover and unsafe-call diagnostics; no protocol-owned effect
inference is involved.
The synthetic receiver declaration and use share a `RequirementParameter`
symbol for definition, references, rename, and read-only parameter tokens.
That symbol is source-only: it does not declare runtime parameter storage or
relax the lowered verifier's rules for ordinary parameters. Malformed queries
and failed contracts use the shared parser/semantic diagnostics, and formatting
must preserve their meaning through an edit/reanalysis round trip.

Bounded constraint disjunction follows that same compiler-owned path.
Signatures render canonical `&&`/`||` precedence and only necessary
parentheses, selected calls substitute every application leaf, and a failed
disjunction publishes the shared `GTI-S2029` primary diagnostic plus related
alternative locations. The protocol adapter neither evaluates branches nor
reconstructs their common guarantees.

Class-scoped type aliases also stay on this compiler-owned path. Their
declaration and every resolved type use share one `TypeAlias` symbol identity,
so hover renders `using Owner::Name = Type`, definition targets the member
declaration, semantic tokens classify both declaration and use as a type, and a
hierarchical document outline nests the alias below its owner. Completion in a
type position asks semantic analysis for the accessible direct aliases of the
qualified class; the protocol adapter does not infer class membership from the
written `::` path. Tree-sitter accepts the alias as a class member and supplies
the syntax-level type-definition capture while semantic tokens retain the exact
class-versus-namespace meaning. Specialized owners such as `Box<int>::value_type`
retain their type arguments in the compiler AST. Completion uses that resolved
owner for alias substitution, and hover/definition/references/tokens keep the
alias declaration identity at every qualifier step. Incomplete specialized
paths use the existing completion-marker and parser recovery paths.

Conditional unsafe class capability assertions use the same generic-parameter
symbol as their declaration. Navigation, references and rename therefore cover
the attribute argument without protocol-side name matching. Class hover labels
the policy as conditional instead of suggesting an unconditional assertion;
invalid, misplaced and conflicting policies publish the shared `GTI-S2059`
diagnostic. Neither CLI nor LSP offers a fix that accepts an unsafe promise.

Function-declaration and selected-call signatures retain `[[noreturn]]`,
`[[track_caller]]`, `[[discardable]]`, an explicit result region and `unsafe`
from the resolved `FunctionInfo`; inferred borrow origins do not invent explicit
annotations. Contract
attributes precede the `unsafe` modifier and then `static`/`constexpr`, when
present. Signature printers preserve that canonical order.
The LSP publishes `GTI-S2055` and its
related declaration span from the same frontend; it neither infers safety
requirements nor offers a fix-it accepting an unsafe obligation.
The keyword is highlighted as a keyword, not a decorator. The compiler's
obsolete-spelling migration and `unused-unsafe` diagnostics supply the same
current-version edits to CLI and LSP; the latter removes only a proven-unused
keyword while keeping its lexical scope.

C-style create/join, manual mutexes, conditions, and once initialization use that same public declaration path.
Their `GTI-S2084` profile requirement is derived by semantics from the resolved
private runtime call graph, and `GTI-S2055` retains the ordinary unsafe caller contract. The
editor publishes both without recognizing public `std::thrd_*`, `std::mtx_*`, or `std::cnd_*`
spellings or `std::call_once`; hover and definition select the ordinary wrapper in `std.cthread`.

On the experimental RFC 0023 branch, declaration and call hover also
report each [declared function attribute](function-contracts.md) and the
file and line where it was applied. Marked functions wait for the current
semantic snapshot so that an edit cannot reuse an earlier annotation
position. Ordinary call navigation still resolves to the source function.

Function-declaration and selected-call hover also append compiler-owned
callable-parameter contracts from `FunctionInfo`. Confined notes identify
read-only or mutable access and the deduplicated exact invocation signatures
with their read-callable, mut-callable, or once-callable requirement. Owned
notes instead identify the explicit ownership move and exact generic return or
owner-field destination. All types use the canonical semantic type printer.
Declaration hover retains the symbolic generic
contract, while
selected-call hover applies the compiler-recorded generic type and value
arguments so the same contract is rendered with concrete types and inferred
fixed-array extents. Declaration signatures print generic type/value defaults
from their semantic/AST records, including dependent value expressions;
selected-call signatures print the complete concrete substitution regardless
of whether each argument was written, inferred, or defaulted. Generic
signature-pattern class declarations print their public pattern, such as
`class Callback<R(Args...)>`, rather than flattening its extracted binders.
Binder occurrences retain their own symbol identities even when an outer
alias has the same name. Generic
constructor declaration hover retains its symbolic
local type/value parameters and requirements, while selected construction
hover substitutes the exact inferred arguments, requirements, and parameter
types from `ResolvedConstructionInfo`. Definition, references, and signature
help keep the generic constructor declaration's semantic identity. Method
calls also apply the concrete receiver specialization retained in
`ResolvedCallInfo::dispatchOwner`, including generic class type arguments.
Forwarding-only parameters are identified without inventing a signature. The
protocol adapter only serializes these notes. Hovering the parameter binding
itself remains ordinary binding hover until semantic occurrences retain its
owning function and parameter contract directly.

Checked-reference callable parameters use that same contract rendering: a
selected call retains its concrete `F&`/`mut F&` argument type. Deferred
conditional arm results are resolved by concrete frontend analysis, not the
LSP. An incompatible concrete join publishes `GTI-S2050`, and correcting the
document clears it without retaining a spurious `void` result or backend error.

A namespace name selected contextually as a GTI function item records the
exact function declaration symbol as an ordinary `Function` semantic
occurrence. Hover therefore shows the canonical selected function signature,
definition jumps to that declaration even when it appears later in source, and
semantic tokens classify the name as a function. Ambiguous or inexact item
formation publishes the shared `GTI-S2090` diagnostic. A unique eligible bare
name may also form a retained item without a required signature; an ineligible
function-value use retains `GTI-S2076`. The query and protocol layers do
not infer a function-item type, choose among overloads, or expose the backend's
private nominal tag.

Consuming public callback signatures likewise use ordinary semantic records:
binding hover retains `R(Args...) &&`, and missing explicit moves or reuse after
consumption publish compiler ownership diagnostics. The protocol regression
changes a valid wrapper invocation to each invalid form and back, checking that
the newest valid snapshot clears the errors. No wrapper-specific LSP policy is
needed.

Defaulted default constructors and destructors use those same compiler-owned
declaration identities. Declaration hover and document-symbol detail include
`= default`, selected construction hover presents the callable `Type()`
signature, and definition from the call reaches the written constructor. The
protocol layer does not infer lifecycle policy from punctuation.

Lambda capture targets and sources remain separate semantic symbols. Hover on
an environment binding appends the compiler-owned `immutable copy-snapshot
capture` or `owned move capture` note; definition from the initializer source
returns the enclosing declaration, while definition from the lambda body
returns the capture target. Semantic tokens and formatting consume those same
frontend records and written syntax rather than inferring capture mode from
punctuation in the protocol layer.

References, document highlights, and rename consume the same exact symbol
identity as definition: the occurrence under the cursor resolves to a
`SymbolId`, and `SemanticDatabase` occurrence records for that identity —
never equal spelling — produce the result ranges with their read/write roles.
Rename fails closed in the compiler query: only function-local identities
(locals, parameters, generic type/value parameters, lambda captures) are
renamable, because every reference to them provably lies inside the current
snapshot; copy-snapshot lambda captures rename together with their source
binding through recorded capture links; the new name must lex as a single
non-reserved identifier; a conservative visibility check rejects any new name
already spelled in the touched source units; and every edited range is
verified against the snapshot source before edits are produced. The protocol
layer projects those spans in a batch. References and rename borrow the source
text from the same immutable snapshot and build one position index per file.
Document highlights use the cursor’s position index for every local occurrence.

Document symbols walk the recovered AST for the requested source unit —
namespaces, types, members, enums and enumerators, functions, globals,
aliases, and concepts — using the parser-recorded statement extents for
enclosing ranges and exact name tokens for selection ranges.
Compile-time-conditional declarations contribute the semantically selected
branch.
Each node's detail reuses the hover signature query, so the outline and hover
always present identical compiler-owned renderings.

Signature help reads the semantic database's call occurrences: the analyzer
records each selected call's and construction's byte-exact argument-list
geometry — the `(` and `)` offsets and every argument-separating `,` — from
parser tokens, and the query picks the innermost geometry containing the
offset, prints the compiler-selected signature with per-parameter labels,
and derives the active parameter from the recorded separators. Synthesized
calls carry no geometry and offer no help; a call whose occurrence cannot
be presented in loaded source is skipped fail-closed.

Signature rendering appends ` = <default>` to parameters whose declarations
contain a default expression. The placeholder deliberately avoids reprinting
source expressions while exposing optionality consistently in hover, outline,
and signature help; the protocol layer does not infer defaults from arity.

Built-in array and counted-view members implemented by trusted source
factories preserve one compiler-selected call identity.
`ResolvedCallInfo::argumentReceiver`
normalizes the written receiver into argument zero for semantic effects and
HIR's ordinary ordered source call; it does not duplicate the receiver or
invent a backend member operation. The compiler's shared argument-access
queries fail closed for a foreign AST receiver identity. Hover, completion and
signature help present the public member name and written arguments, omitting
the private source factory's injected receiver. Normalization remains inside
the immutable frontend snapshot; the LSP protocol adapter performs no
name-based dispatch or argument-index repair.

The checked integer functions are ordinary `std.numeric` declarations.
Hover, definition, and completion therefore consume the same selected overload
and source-unit records as other standard-library functions; the protocol layer
does not recognize `checked_add/sub/mul` by spelling.

Out-of-range signed contextual integer operands likewise publish the shared
semantic `GTI-S2004` diagnostic and its numeric-token range. The protocol layer
does not infer signed literal values or repeat integer range policy.

Class-declaration hover also presents the effective transfer/share facts and
labels explicit opt-out, interface-requirement, or unsafe-assertion policy from
`ClassTypeInfo`. The protocol layer only serializes those compiler notes.
Capability attribute identifiers are syntax-owned decorator tokens in both
Tree-sitter and LSP highlighting.

Exact qualified class specializations use their distinct compiler-owned class
and symbol identities. Hover and outline render the canonical primary plus
arguments; definition from a matching application reaches the specialization,
while a nonmatching application reaches the primary. Semantic tokens use the
ordinary nominal type classes, and invalid declarations publish the shared
`GTI-S2078` diagnostic with related primary or duplicate locations. The
protocol adapter performs no specialization matching.

For a valid `[[c_abi]]` declaration, the same compiler query renders the
attribute and reports the selected record size and ABI alignment. `c_abi` is a
decorator token, and invalid declarations publish the shared `GTI-S2064`
diagnostic; the protocol layer neither computes layout nor keeps a second field
allowlist.

`[[link_name("symbol")]]` follows the same boundary for C-linkage functions.
The attribute is a syntax-owned decorator, hover renders it through the
compiler's canonical function signature, and invalid placement, spelling, or
program-global symbol collisions publish `GTI-S2054`. The LSP never substitutes
the link symbol for source lookup or maintains a second native-symbol table.

`mut { ... }` field groups have no document symbol or protocol-owned semantic
rule. The compiler query flattens their enclosed fields into the containing
class/struct outline, hover renders each field's effective mutable binding, and
definition/reference/rename use the ordinary field symbols. Tree-sitter alone
retains the group node for structural highlighting, indentation, folds, and
delimiter pairing.

`static_assert` likewise has no document symbol or protocol-owned evaluator.
The LSP publishes compiler-owned parser, exact-`bool`, constexpr, and failed-
assertion diagnostics; lexically classifies the spelling as a keyword; and
uses ordinary semantic occurrences for hover, definition, and references in
the condition. A newer passing document snapshot clears the prior diagnostic.

`constexpr` constructors and read-only or non-consuming mutable aggregate methods use the same compiler
signature printer as ordinary calls, so declaration and selected-call hover
retain the qualifier and canonical concrete signature. Unsupported aggregate
evaluation publishes compiler-owned `GTI-S2057` detail, hints, and related
locations. The protocol adapter has no aggregate evaluator or diagnostic
allowlist, and a corrected document snapshot clears the stale failure.
Enum-valued mutable constexpr helpers use that same frontend execution path;
the editor does not maintain an older scalar-only eligibility list.

For `[[c_opaque]] struct Name;`, hover renders the incomplete declaration and
the compiler-owned address-only contract instead of value/concurrency
capability notes. Semantic tokens classify the attribute as a decorator.
Invalid bodies, kinds, direct values, and pointee operations publish
compiler-owned `GTI-S2065` ranges without an LSP ownership model or generated
fix-it. Definitions treat the bodyless form as a declaration, not as a source
definition.

`union` uses the compiler keyword and nominal-type facts and Tree-sitter's
type-declaration capture. Payload alternatives remain enum-member semantic
tokens, while hover and completion render their resolved constructor-like
field signatures. Payload field declarations and case bindings consume
compiler-owned symbol/type occurrences; the protocol layer neither recognizes
patterns nor recomputes exhaustiveness. Shared `GTI-S2066`/`GTI-S2067`
diagnostics are published unchanged.

Mutable reference results backed by global or static storage likewise use the
compiler's exact borrow-origin place and loan endpoints. The LSP publishes
overlapping retained-borrow diagnostics and related origin ranges from the
shared semantic model; it does not infer storage duration or temporary-loan
boundaries from call syntax.

Fresh temporary receiver diagnostics and selected read/mutable overloads use
the same compiler records. The LSP publishes `GTI-S2081` unchanged and clears
it only after a newer compiler snapshot accepts the receiver. Regression
coverage checks the reference-escape reason and exact closing-parenthesis
range separately from the read-only named receiver's mutable-call rejection.
Hover and signature help render the exact selected trailing-`mut` overload; the protocol
layer does not infer freshness from constructor-like punctuation.

Fresh temporary arguments use the same compiler snapshot. An ineligible
read-only-reference argument publishes the compiler-owned `GTI-S2017` reason
and related declaration; a newer valid snapshot clears it. Signature help
renders the exact selected borrowed overload when the fallback tier is active
and the exact by-value overload when the ordinary tier wins. The protocol
layer does not classify producers, rank candidates, or extend lifetimes.

Ordered-call borrow conflicts likewise publish the compiler's later-mutation
primary span and earlier-borrow related span, including UTF-16 conversion of
non-ASCII prefixes. Reordering to a valid mutation-before-lookup expression
clears the error on the next snapshot. The LSP does not reorder operands or
offer a fix-it that could change observable effects.

Moving an owner-dependent text view retains its compiler-owned dependency.
The LSP therefore publishes `GTI-S2045` when that moved expression is stored
in an unsupported field, with the same source token and non-mechanical hint
as compilation. A local view transfer remains valid. The borrowing-composition
protocol regression checks the UTF-16 range after a supplementary Unicode
comment, structured hints, and clearing after valid or repaired edits.
It also checks `GTI-S2019` for a borrowed payload in optional storage. When
concrete instantiation diagnoses the library's private storage declaration,
the published related information retains the exact requesting user binding.
Replacing that payload with an eligible value clears the dependency diagnostic
as well as publishing the new valid document generation.

Mixed shared/exclusive stored-reference aggregates use those same snapshots.
The composition regression covers four independent fields, selected mutable
accessor hover/definition, an overlapping owner mutation after a supplementary
Unicode comment, diagnostic clearing and incomplete-source recovery. Neither
the LSP nor its fixes reconstructs field permissions or return origins; those
remain compiler-owned dependency facts.

Range-for diagnostics follow the same boundary. An immutable owner for a
mutable element reference, a missing exact `begin_mut()`/mutable-dereference
path, or an unsupported range publishes compiler-owned `GTI-S2083`; changing
to a valid read-only or mutable fixed-array/structural range clears it on the
next document version. Incomplete range syntax publishes recovered parser
diagnostics without retaining stale semantic range errors. The protocol layer
does not infer a range protocol, access mode, parent/child loan lifetime,
array strategy, invalidation rule, or temporary ownership from punctuation.
The bounded Expected-payload range follows the same snapshot rule: an owner
mutation publishes the compiler-owned `GTI-S2017`, and replacing the document
with an exact named read-only `value()` range clears it. The LSP does not
recognize `value()`, infer an active alternative, or extend the receiver
lifetime independently.

Stored-carrier return diagnostics remain compiler authority as well. A
by-value carrier return that selects a shell projection, a non-exact referent,
or an incompatible dependency type publishes `GTI-S2085` with its exact return
range and related carrier parameter; replacing it with the exact stored
referent clears the diagnostic on the next document version. Hover continues
to render `std::copyable` and `std::copy_constructible` as distinct declared
concepts. The protocol layer does not infer owner provenance from member names
or lifecycle capability from spelling.

Managed-thread, atomic, and mutex diagnostics also remain shared frontend
authority. An invalid task transfer, single-threaded profile, or target without
thread support publishes `GTI-S2084`; an escaped protected loan or overlapping
live guard publishes the ordinary ownership diagnostic `GTI-S2017`. Both
retain their semantic related spans and hints. Typed-result diagnostics use the
same compiler fact, including exact result matching and transfer denials. The
LSP reads the selected project profile as described below and exposes only the
source-defined `std::thread`, `std::thread_result<Result>`, `std::atomic<T>`
(including integer fetch operations), `std::mutex<T>`, and
`std::mutex_guard<T>` declarations in hover/definition/completion. It filters
the identity-bound `gti_internal` thread handles, atomic/mutex storage,
lock tokens, and operations. It does not derive task transfer, callable entry
selection, result ownership, atomic order legality, protected-value provenance,
lock lifetime, or concurrency from public spelling.

Lifetimes are erased before semantic types (RFC 0004), so their names are
resolved where their scopes live: the parser records, per source unit, each
binder (`lifetime a` in function, class, alias, concept and conformance lists,
`for<lifetime a>` quantified signatures, and regions bound by class argument
patterns or requirement parameters) and the binder each written region name
denotes (`gti/lifetime_names.h`). A binder is visible throughout its
declaration, including a result type written before the binder list. Semantics
reports an unresolved name as `GTI-S2128` and, with tooling occurrences, records
each binder as a `LifetimeParameter` symbol whose uses are its occurrences, so
semantic tokens, hover (`lifetime a`), definition, references, rename and
completion after `&<` follow the parser's resolution rather than spelling.
Signature hovers print written binders and region arguments from the
declaration syntax (`identity<lifetime a>(int32_t&<a> value)`).

## Document State

`LanguageServer` still owns protocol handling, open overlays, client versions,
analysis and content generations, dependency relationships, immutable result snapshots,
diagnostic sets, and semantic-token caches. Exact reusable-frontend input state
is extracted behind `FrontendSnapshotState` in `src/lsp/`. That component owns
the shared `FrontendCache`, per-canonical-source generations, and exact digests
learned from successfully published analyses. Workers receive a value snapshot
of those identities; the JSON-RPC adapter does not expose its mutable maps to
compiler work.

- `didOpen`/`didChange` replace the full synchronized source, advance the
  document and canonical-source generations, erase the prior learned digest,
  invalidate affected dependants, and schedule analysis over all open-buffer
  overlays. They publish nothing themselves: the client keeps the diagnostics
  and semantic tokens it holds until a newer result replaces them, exactly as
  clangd clients do while a rebuild runs. Publishing an edit-time subset made
  every diagnostic in the edited file vanish on each keystroke and return
  with the next result. Generation checks make a stale result snapshot
  inaccessible to requests, so advancing a root's analysis generation also
  releases that snapshot's frontend result instead of keeping it until the
  replacement publishes. A dedicated reclamation worker destroys released results, so
  neither the protocol thread nor `stateMutex` pays for tearing down a large
  frontend graph, and a request that already holds a result keeps it alive.
  The snapshot keeps its generation and include-discovery flag for
  diagnostic aggregation and dependency invalidation. Before this, a
  shared-dependency edit held a stale and a new whole-program result for
  every dependant at once.
- A project-wide recheck captures open-buffer text, document generations and
  frontend source identities once under the state lock. All roots in that batch
  share the immutable inputs. Each root has its own cancellation token and
  publication checks. Later edits capture fresh inputs.
- Once analysis workers finish, the server retains full query snapshots for
  the two most recently used documents. It keeps diagnostics, their source
  identities, and cached semantic tokens for the other open documents. A
  query needing an evicted graph schedules analysis against the current
  overlays. Eviction also drops that snapshot's body query context. The
  active edit can keep one prior verified baseline through an error and
  repair. In-flight work and shared compiler caches have independent lifetimes.
- Each published analysis records, for every dependency it loaded, the
  digest of the exact text it read (`lang::sourceTextDigest`, the identity the
  frontend cache already uses for loaded text). Opening a document is not a
  change for a dependant that read exactly the opened text from disk, so that
  dependant keeps its result; going to a definition in another project file
  then costs one analysis, not one per open dependant. A dependant that read
  different text is reanalysed as before.
- `didClose` removes the overlay and snapshot, clears diagnostics, invalidates
  the overlay source identity and pending work, and reanalyzes dependants whose
  view changes. The next analysis must read the disk source before learning its
  new digest.
- Each open document has two generations. Its analysis generation advances
  whenever its own analysis is rescheduled, including when only a dependency
  changed, and identifies the result a request may use. Its content generation
  advances only when its own overlay text or presence changes (`didOpen`,
  `didChange`, `didClose`). A request captures the content generations of
  every open document.
- Completed analysis is published only if the root's analysis generation and
  the content generation of each open dependency still match. A dependency
  that opened after the request was made is also current when its overlay has
  the digest of the text the analysis read. Only then may its
  source digests be learned. Stale semantic requests and stale digest
  publications are rejected. Dependency staleness never compares analysis
  generations: re-analysing an unchanged dependant then invalidated every
  dependant above it in an include chain, so one shared-file edit re-analysed
  a five-file chain up to eleven times instead of five.
- A root's published diagnostics stay in force until its next result replaces
  them, including while a dependency edit has queued its re-analysis. When a
  publication for an open file is assembled, each diagnostic is included only
  if the text it was computed from is exactly that file's current text, so a
  publication labelled with the file's current version never carries a range
  from a superseded version. A dependant's diagnostics located in an edited
  file therefore disappear with the edit and return with the dependant's new
  result; its diagnostics in unchanged files stay visible throughout.
- A watched-file batch invalidates source identities before capturing any analysis request. Each affected open root advances once per batch. A project refresh covers dependency changes in the same notification.
- The dynamic file watcher covers `**/*.gti`, `**/gti.toml`, `**/gti.lock`,
  and `**/module-map.json`, plus the installed standard-library map’s absolute
  path. A manifest, lockfile, or public module map change invalidates snapshots and
  reanalyses every open document, so configuration, package aliases, and
  materialized locked dependencies cannot leave a stale project snapshot.

Entry-point validation follows the uniquely selected manifest target at its
actual root. Executables require a hosted `main`; `kind = "test"` passes the
compiler's test-suite request, accepting validated `[[test]]` functions or a
legacy `main` and rejecting empty suites and conflicting entries. Other source
files and ambiguous target roots remain fragments; the server does not invent
an executable target from a filename. Watched target-kind changes reanalyse
open roots. Editor requests disable `FrontendOptions::synthesizeTestEntry`:
the compiler still validates and discovers tests, but does not append the
artifact-only dispatcher to the document or expose it through editor queries.
Written source digests, ranges, diagnostics and generations remain unchanged.

### Reusable frontend work

Semantic snapshots share occurrence tables by source unit. Recording or
finalizing occurrences first detaches a shared table, so readers keep the
original positions and call selections. Large optional details such as the
selected call, constructor, HIR call plan and MIR receiver occupy separate
storage only when present. They still copy by value. Once instance discovery
finishes, the analyzer releases its constant evaluation worker before MIR
verification. A later evaluation can rebuild the worker from the current
model. These storage changes preserve the same diagnostic and verification
passes.

On a parsed open whose source bytes exceed the analysis budget and whose
imports include an application module, the server builds a missing preamble
inline. This avoids checking the same imports concurrently in the preamble
worker and the first edit. Prefix construction can delay the first type
diagnostics on open. Edits keep the ordinary deferred policy. The large open
also starts the eight-check window for complete library lowering. A
diagnostic still triggers the ordinary scoped retry after HIR. Completed
function bodies release spare HIR value capacity, and a cleanup retry
releases the rejected MIR before constructing the next program.

The shared frontend can [reuse a checked integer return](semantic-analysis.md#application-return-reuse)
while checking an unrelated broken body. Trace fields `applicationBodyHits`
and `applicationInstanceBodyHits` count ordinary and concrete return trees
restored in that analysis. Diagnostics, references and definitions are
published from the current snapshot under the usual generation checks.

A complete imported-module preamble also identifies the definitions
available to procedural macros. A clean, verified application generation
can retain portable expansions under that preamble identity in the
bounded frontend cache. A new preamble or different written arguments
require fresh evaluation. Replay rebinds syntax locations and hygiene,
charges the original evaluation and syntax budgets, and checks the result
in the current caller. A shorter fallback preamble cannot supply this
identity. The frontend trace counts executions in `proceduralExecutions`,
replayed expansions in `proceduralExpansionReuses` and executions with a
reused program in `proceduralClosureReuses`.

A changed invocation still executes the macro. The editor shares up to
64 verified staged programs (64 MiB of keys and encoded payloads) across
snapshots under the compiler's exact staged program keys. Restoration
rebinds to current HIR. The store is process-local, synchronized and
discards incomplete-program hints. It holds no caller analysis results.

The process-local frontend cache is a thread-safe LRU. The compiler's generic
bound is 256 rows and 64 MiB of conservatively estimated input/tree storage;
the editor's `FrontendSnapshotState` uses 1,024 rows and 512 MiB
(`editorFrontendCacheLimits`), because the lexical and parsed rows of one
eight-module standard-library graph already exceed 64 MiB by that estimate.
With the generic bound such a file evicted its own rows on every edit, reloaded,
re-lexed and re-parsed the whole library, and could reuse no instance
analysis. Lexical rows retain
exact source text, tokens, and lexer diagnostics. Parsed rows retain immutable
statement trees and parser diagnostics. Under byte pressure, a clean
parse shared with a snapshot or preamble can release its trees and keep
weak references in the same bounded cache. The row still counts against
the entry and byte limits. Reuse requires every declaration and any
lifetime names to be alive under the original key. An expired reference,
invalidation or eviction causes a normal parse. A key includes canonical source path,
that source's generation, stable exact-content digest, exact post-directive
token-stream digest, a transitive dependency-input digest, normalized target
data layout and configuration flags, and the completion offset where
applicable. The dependency identity includes each visible input's canonical
path, generation, exact source digest, and processed token digest. A
dependency-provided flag that selects different syntax therefore invalidates
an otherwise unchanged dependant parse. Dirty overlays additionally compare
their exact bytes after lexical lookup, so they override disk state and a
digest collision cannot select different text there.
Entry-point requirements, test-entry synthesis and library export policy do not
partition lexical or parsed rows: opening an executable and then a library
file can reuse their common standard-library syntax. These options remain part
of semantic cache identity.

A generation change makes old rows unreachable immediately. Physical removal
is left to the LRU, avoiding large AST destruction while the protocol thread is
processing a change. A root-only edit can therefore reload, lex, and parse the
root while reusing unchanged dependency and standard-library inputs. A dirty
dependency advances only that source identity; existing dependency tracking
reanalyzes its open dependants, whose affected parsed rows miss through the
dependency digest, without advancing or invalidating unrelated source
identities.

This is deliberately not a semantic snapshot cache. Semantic analysis runs over
the compatible loaded declarations; HIR performs the root/entry-scoped concrete
discovery described below. Both produce fresh snapshot-local identities and
records, except that `FrontendSnapshotState` also owns a process-wide
`InstanceAnalysisCache` passed as `FrontendOptions::instanceCache`. Concrete
instance analyses of compiler-trusted declarations whose arguments name only
compiler-trusted types are stored once HIR is final and reused by later
snapshots of the same library generation: the same trusted parsed syntax,
analysis configuration and trusted registration identities. A reused delta's
journaled base identities, consulted functions and identity range are
validated first, and a failure simply analyses the instance again (see
"Instance Reuse Across Snapshots" in
[semantic-analysis.md](semantic-analysis.md)). Editing a library unit, or
reparsing it, selects another generation, which supersedes the old one. The
cache is bounded by 8,192 entries, 192 MiB of estimated delta storage and four
generations. Completion supplies the same cache context but stops before HIR,
so it does not perform HIR instance discovery or store new instance deltas.
A separate analysis-local cache carries eligible application instances from
initialization and cleanup checking into HIR. See [instance reuse within one
analysis](semantic-analysis.md#instance-reuse-within-one-analysis).
Traces include `instanceEffectRequests`, `instanceProviderRequests`,
`instanceUniqueRequests`, `instanceRepeatedRequests`, `instanceUntrackedRequests`,
`instanceFunctionAnalyses`, `instanceLocalHits` and `instanceSessionHits`.
The [work census](build-and-driver.md#work-census) defines their scope.
The existing `cancelled` records and library confirmation flag identify
interrupted and repeated work. The benchmark also runs an isolated progressive
session with a generic initializer, an undefined name and a novel repair.
It measures first correct publication and completion separately for each edit,
and checks that the repair reuses the initializer during HIR discovery.

The benchmark exposes exact loaded,
lexed, parsed, semantically analysed, and cache-hit unit lists plus phase times
through the opt-in `GTI_LSP_FRONTEND_TRACE` stream. Each record also carries a
monotonic `finishedMicroseconds` time since server start, so concurrent work
can be ordered, and analysis records carry `retainedFrontends`, the number of
published snapshots still holding a whole-program result. The same report records the configured cache limits and
observed estimated occupancy. Analysis records also carry
`hirFunctionInstances` (including restored functions), `hirBodyReuses`
(restored scalar bodies across lowering attempts), `mirRoundBodyLowerings`
and `mirRoundBodyReuses` (fresh and restored bodies in the MIR schedule),
`mirMicroseconds` (failure metadata, MIR lowering
and verification, zero when analysis stopped earlier), the instance-reuse counts (`instanceReuseHits`,
`instanceReuseMisses`, `instanceReuseRejected`, `instanceReuseIneligible`,
`instanceReuseStores`), `instanceReuseMicroseconds`, and the instance cache's
occupancy (`instanceCache`).

Analysis and completion have separate bounded worker queues. This keeps the
JSON loop responsive and lets newer completion/analysis work supersede older
requests without adopting clangd's per-translation-unit scheduler complexity.
The analysis queue is first-in first-out, except that a root with a queued
semantic request (hover, definition, references, and similar) runs before
dependants queued ahead of it, so the document under the cursor is not
answered last after a shared-dependency edit.

For progressive clients, a single-line first edit replacing a queued open
takes its immediate slot. Multiline replacements keep the ordinary delay
to allow an incoming formatting request to run first. If the open
is already running, that first edit can run as soon as cancellation frees the
slot. A request cancelled during project resolution skips source loading and
parsing. The scheduler still enforces the same memory budget, one active
analysis per document and any explicitly pinned update delay.

After a completed analysis, the first single-line edit from a progressive
client can start immediately if no foreground body query is available.
If the query declines, it wakes the matching pending analysis. Further edits
before completion coalesce normally. A successful foreground query leaves
the background delay intact.

Ordinarily an edit-triggered analysis waits for the document's median recent analysis
time, bounded to 50-150 ms, and every further edit restarts the wait, so a
typing burst is analysed once from its final text. When the edit exactly
applies a compiler fix to the bytes on which it was issued, the edited
root can be checked immediately. Its dependants retain their normal debounce,
and diagnostic removal still waits for current compiler evidence. A semantic request waiting
on the document, opening a document, and project invalidation
(manifest, lockfile, profile) run immediately. This is clangd's
update-debounce policy, adopted after measuring that every keystroke re-runs
semantic analysis and concrete HIR discovery; the old timings are not current
performance guarantees. `GTI_LSP_UPDATE_DEBOUNCE_MS` pins a fixed wait, and
`0` disables it, for benchmarks and tests.

An edit that arrives while its document is being analysed also cancels that
analysis (`FrontendOptions::cancellation`), so the wait can stay short: the
newest text never queues behind an obsolete analysis. Semantic analysis checks
the flag at safe points (after registration, before finalization, at each
top-level statement and each concrete-effect owner) and stops by unwinding to
`SemanticVisitor::check`; the frontend then returns a result marked
`cancelled` before HIR, so the instance cache receives nothing from it. The
frontend checks the flag once more between HIR and MIR; a stop there keeps the
completed HIR instance analyses it already published. A
preamble built before the stop is complete and stays cached. Cold preamble
construction runs on the preamble worker rather than in a request; it uses the
same cancellation boundary with the worker's own shutdown flag, an interrupted
prefix is discarded before publication, and a completed prefix retains no
request token.
The stopped run
is not published, does not count toward the debounce median, and is traced as
`kind: "cancelled"` under `GTI_LSP_FRONTEND_TRACE`. Raw-pointer audits are not
cancelled; they run only when the pool is idle.

`workspace/semanticTokens/refresh` is not sent per publication. A client
re-requests tokens for a document it edited or opened itself. Only an analysis
the document did not ask for (a dependency or project change) can change
tokens the client holds, so after such a publication the server recomputes the
document's tokens off the protocol thread, compares them with the ones last
answered, and requests one refresh for the whole wave of dependant
re-analyses once the pool is idle, and only if some document's tokens actually
differ. Neovim answers a refresh by clearing and re-requesting the tokens of
every attached buffer, so a refresh per result blanked all highlighting
several times per keystroke.

Every open document is its own whole-program root, so opening a project or
editing a shared dependency queues one independent analysis per affected
document. A small pool of interchangeable analysis workers runs those
concurrently: half the host's hardware threads, at most four, or 1-16 through
`GTI_LSP_ANALYSIS_WORKERS`. The bound exists because each in-flight analysis
holds a complete frontend result until it is published. Dependency and project
refreshes also share a 1 MiB scheduling budget based on the transitive source
bytes loaded by the root's last analysis. An oversized root can always run
alone. Ready edits, opens and requests waiting for a semantic answer take priority.
If one needs the capacity of a background refresh, the refresh stops at a
compiler cancellation point. Its worker requeues the same generation if it is
still current. A refresh already serving a waiting reader can finish.
This budget controls overlapping work. Individual roots can use substantially
more memory during verification. A document is never
analysed on two workers at once. Its newer request waits for the running
analysis to finish, so rapid edits to one file cannot fill the pool with
results that generation checks would discard. The workers share no
compiler state beyond the thread-safe frontend cache; publication still
happens under `stateMutex`, after the guarded compiler work.

Completion keeps one worker. Every worker is a long-lived LLVM thread with an
explicit 8 MiB stack. That avoids Darwin's 512 KiB secondary-thread default
and ensures the compiler's bounded-depth recovery runs before native stack
exhaustion in debug builds, without creating a new thread for every edit or
completion request. Compile-time evaluation and macro expansion are not
limited by that stack: like the compiler, a worker continues them on fresh
stack segments of the same thread (see the frontend architecture), so editor
analysis reaches exactly the configured compile-time limits.

Completion adopts compatible trusted and imported-module preambles instead of
registering and checking the same dependencies again for each request. It uses
the diagnostic snapshot's entry-point and test-program policy and the same
import-prefix eligibility rules; those settings participate in semantic cache
identity. Current entry text still receives completion-marker analysis, and
changed dependency contents invalidate reuse. Like analysis, it never
builds a missing preamble itself. For a directly authored member marker in a concrete
entry-file function or constructor, semantic
analysis collects the receiver's candidates through the ordinary lexical
body pass, including visibility, overloads, substituted types and declaration
documentation. Once those facts are available the query can return a partial
semantic model without checking unrelated deferred bodies or finalizing
whole-program contracts. This query-only model never enters lowering.
Its request-owned
cancellation flag reaches the same compiler safe points as diagnostic analysis.
For a directly authored member or qualified name, the completion worker retains
one complete compiler result. Extending its identifier with all surrounding
source bytes unchanged reuses the same candidates, applies the compiler's
prefix ranking again, and updates the replacement range. An identical
retrigger can share the same computation. The protocol publishes at most 100
items. The worker can retain the complete matching set up to 1,024 candidates
and 2 MiB of candidate data, so narrowing can surface an item outside the
first 100. Larger sets, other source edits, changed saved embedded bytes,
and changed project inputs require a fresh query. Retained lookups can
revalidate up to 64 embedded inputs totalling at most 4 MiB per request. While a
marker is still running, successive identifier extensions can share that
computation. Its original request still receives the stale-version error and
only the latest matching request receives candidates. Editing the receiver,
close/reopen, a different completion on the same document, explicit
`$/cancelRequest`, or shutdown stops obsolete work. Other documents' requests
do not supersede it. Explicit cancellation returns `-32800`; a changed document
or loaded dependency returns `-32801`; a newer completion on unchanged text
returns `-32802`. Before replying, the worker validates the compiler's actual
loaded-source digests and generations, plus missing and authored import lookup
paths, even when the previous diagnostic snapshot has not discovered an import
yet. Opening an overlay with exactly the disk bytes preserves a current result.
The opt-in frontend trace records `completion-started`, `completion`, and
`completion-cancelled`, with `requestId` linking their work records. Shutdown
cancels active compiler work and rejects queued requests before joining workers;
later requests are rejected until the client's `exit` notification.

Editor analysis requests `FrontendOptions::stopAfter = Mir`, the same final
analysis phase as `gti check`. HIR is the compiler-owned discovery point for
concrete generic instances, and MIR is the single owner of body-local borrow
and lifetime checking (see [mir.md](mir.md)): stopping earlier would make valid
editor snapshots omit diagnostics that `gti check` reports for instantiated
generic bodies, dependent `static_assert` declarations, and borrow or
lifetime rejections in function bodies. It also sets `lowerEntryUnitOnly`:
lowering seeds the program roots and the open file's own declarations and
discovers only what they reach, instead of every declaration in every loaded
unit, and MIR lowers and checks exactly that HIR. Instance and body
diagnostics for the open file's code, including the library instances it
requests, are therefore identical to `gti check`; an instance that only
unreached library code requests is not reported in the editor, because it is
that library's own `gti check` concern and the complete lowering cost about a
third of every keystroke.

A snapshot with a syntax error is analysed only through HIR. The editor
analyses the parser's recovered program (`analyzeRecoveredProgram`), and
semantics deliberately reports nothing about recovered nodes, so a recovered
body can be incomplete without any semantic error. MIR checks only programs
that parsed: borrow and lifetime diagnostics return once the parse error is
fixed, and the parse error is never joined by an internal MIR error.

The LSP normally clears `lowerLibraryOnlyInstanceBodies`. A library-only
instance (a compiler-trusted declaration whose arguments name only
compiler-trusted types) is analysed and its own diagnostics are reported; its
callers depend only on its signature contract, so the editor does not need
its body. HIR omits that body, and instances that only such a body would
request, such as a library class instantiated inside a library-only function,
are left to the library's check by the same rule (see "Library-only instance
bodies" in [hir.md](hir.md)). MIR lowers the instance as a signature-only
declaration and checks the open file's calls against it (see "Signature-only
declarations" in [mir.md](mir.md)). Some MIR rules still verify a call or a
summary only against a lowered body, so a signature-only analysis can be
rejected where complete lowering is accepted, never the reverse. The LSP
therefore publishes a signature-only analysis that MIR accepts, and when MIR
rejects one it retains the parsed program and its live semantic environment.
HIR discovers and lowers the required library bodies in that environment, and
MIR verifies the resulting program, including borrow, lifetime, cleanup and
persistent-storage checks. Only the confirmation's diagnostics are published.
A previously unmet semantic demand still takes the ordinary bounded demand
path. This reuse is confined to the current source snapshot. After a clean confirmation, up to eight subsequent
successful edits in the same open document start with complete library bodies.
An error before HIR preserves this preference. Closing the file, analysing a
dependency or project change, or exhausting the window restores the ordinary
order. When a complete-first pass produces diagnostics after entering HIR,
the editor checks the scoped result to preserve which diagnostics it exposes.
The trace records the number of frontend passes as `frontendPasses`, alongside
`hirOmittedInstanceBodies` and `mirSignatureOnlyFallback`. An instance of the
open file's own types is lowered completely and reaches what `gti check`
reaches.
The LSP releases HIR, failure metadata and MIR as soon as the analysis
returns, once their diagnostics are in the result, so retained snapshots hold
syntax, semantics, and source identity only. Code generation remains
disabled.

MIR diagnostics need no editor-specific path. The contract is:

- Every user-facing rejection a phase reports, including MIR's borrow and
  lifetime rejections (`GTI-S2017` and the other body-local codes), is an
  ordinary `Diagnostic` in `FrontendResult::diagnostics` with its source span
  and related spans. MIR internal failures remain `GTI-B0001`, located at the
  failing body's source when MIR knows it.
- The LSP converts every diagnostic in that list through the same path as
  semantic diagnostics: UTF-16 ranges from the retained source text, related
  information, profile and package warning suppression, and per-URI grouping
  for diagnostics located in a dependency. It filters nothing by phase or
  code, so a new MIR diagnostic is published as soon as the frontend reports
  it.
- MIR diagnostics have the same scope as instance diagnostics: the open
  file's bodies and the instances they reach. A rejection inside a library
  instance is reported where HIR relocates library-instance diagnostics, at
  the first request from other code.
- An edit that supersedes the analysis before MIR starts stops it there:
  the frontend checks `FrontendOptions::cancellation` once more after HIR, and
  the stopped result is traced as `cancelled` and not published. MIR itself
  has no safe points, so an analysis already in MIR completes and its result
  is discarded by the generation check.

`editor_mir_diagnostics_lsp` checks the contract: the frontend trace records
MIR time for an editor analysis, a valid program whose standard-library
instances name a user type publishes no `GTI-B0001`, and a body-local borrow
rejection is published with the compiler's code, primary position and related
positions.

Editor analysis and completion also set `trustedBodies = Reachable`:
standard-library (compiler-trusted) function bodies are analysed only when
something analysed demands them. A body that only concrete generic discovery
selects is completed during HIR lowering by late demand, inside the same
analysis, so an edit runs registration, body analysis and HIR once (see "Body
Order And Demand" in [semantic-analysis.md](semantic-analysis.md)). The
bounded repeated analysis remains only for the cases late demand refuses. The
frontend trace reports `semanticLateDemandBodies`,
`semanticLateDemandMicroseconds`, `semanticDemandRounds` and
`semanticDemandFallbacks` for every analysis.

The LSP also owns a `SemanticPreambleCache` beside its parse and instance
caches and passes it through `FrontendOptions::preambleCache`: the open
file can reuse checked bodies from imported project and package modules as
well as the standard library. This applies when the compiler can establish
that every imported module can be checked independently of the open file.
The frontend still checks every body in the open file, including callers of
an edited function. Changing an imported body selects a new preamble for
dependent files. See "Trusted Prefix Preamble" in
[semantic-analysis.md](semantic-analysis.md). Except on the large module opens
described above, analysis and
completion set `FrontendOptions::deferPreambleBuild`, so a snapshot whose
import graph has no cached preamble is analysed without one (bounded
analysis, which reports the same diagnostics) and hands the build to a
dedicated preamble worker. On open, registration can hand off the deferred
build while the foreground worker checks bodies if the prefix includes
application imports and the loaded graph fits within the scheduling budget.
Trusted-only prefixes keep the normal handoff to preserve first-edit
library instance reuse. Larger graphs wait until the foreground check
finishes to avoid overlapping their peak memory.
The trace field `preambleAtRegistration` records this early handoff.
A cold prefix analysed completely costs several
times a bounded analysis of the file: for `import std` about 9 s against
about 3 s, so the first diagnostics after opening a file or adding an import
no longer wait for it. The worker runs one build at a time, newest first; it
drops a request for a prefix that is queued or building, keeps at most four
queued builds, and is cancelled at shutdown. Snapshots after the build is
stored adopt it. Each build is traced as `kind: "preamble"` (or
`"preamble-cancelled"`) under the document that requested it, and an analysis
that deferred one reports `preambleDeferrals`. The trace reports `preambleBuilds`,
`preambleBuildMicroseconds`, `preambleAdoptions`,
`preambleAdoptMicroseconds`, `preambleBodies`, `preambleReachedBodies`, the
cache's occupancy, `conceptProofReuses` and `conceptProofRecords` (concept
proofs the preamble shares across snapshots; see "Shared concept proofs"),
`effectQueryReuses` and `effectQueryRecords` (initializer-effect results it
shares; see "Shared initializer-effect results") and,
for every analysis, `includeSuggestionsRequested`. The background raw-pointer audit never uses a
preamble.

Before analysis and completion, the LSP asks the driver for immutable
`ProjectFacts` for the package containing the entry document. The facts select
the nearest workspace member/package, the selected profile's analysis
configuration, and the exact `PackageSourceRoot` closure used by `gti check`.
The profile defaults to the driver's normal default (normally `dev`). Clients
may select a named project profile with `initializationOptions.profile` or
`workspace/didChangeConfiguration` settings `{ "gti": { "profile": "release" } }`.
A null/omitted `profile` in a GTI settings object restores the project default;
notifications without a `gti` object leave the choice unchanged. Selection is
per server instance, not a build invocation or a process-global environment
variable. Neovim sends its configured `settings.gti.profile` after startup;
`:GTIProfile <name>` changes it for servers attached to the current buffer,
`:GTIProfile!` resets it, and `:GTIProfile`/`:GTIInfo` report the requested choice.

For experimental RFC 0022 projects, select a preset with
`initializationOptions.environment` or send the full configuration
`{"gti":{"profile":"dev","environment":"desktop"}}` through
`workspace/didChangeConfiguration`. The preset selects one target even when
several targets share a source root. A null or absent environment returns to
source-based target inference. Switching presets invalidates diagnostics and
completion snapshots. Hover includes applicable role names. Definition follows
a reference to the active declaration and a restricted declaration name to
its annotation. Target identity is independent of conditional flags.

The configuration includes the effective profile name, optimization level,
debug information setting, test target status, and package and selected-profile
defines. An ambiguous target defaults to a false `build.test` condition. Driver facts
infer target defines for a unique matching entry root, or any document in a
single-target package. Shared files and ambiguous entry roots in multi-target
packages receive no target defines: unrelated target sets are never combined.
Inactive consumer target/profile flag names remain known for typo diagnostics,
and both active and declared sets enter the frontend cache context. The facts
also carry the root package's `[limits]` table resolved over the defaults
(`ProjectFacts::compileLimits()`), which analysis and completion pass as
`FrontendOptions::limits`, so an editor reports the same compile-limit
exhaustion as `gti check`; standalone files use the defaults. The limits enter
the semantic cache context, so a preamble or instance analysis is never reused
across a limit change. Watching a manifest refreshes these facts for
diagnostics and completion together.
Profile changes also advance every open document's analysis generation,
invalidate token caches and queued semantic requests, and capture the exact
profile into each analysis/completion request. In-flight old-profile results
cannot publish under the new generation. Dirty source overlays remain
authoritative, and compatible frontend-cache rows retain the ordinary bounded
configuration/content identity rules.

Invalid setting types or non-portable profile names produce a
`window/showMessage` error and preserve the previous choice. An undeclared
profile produces the driver's existing `GTI-B1202` meaning at the entry
document's first source position, with available-profile guidance. That
generation has only lexical/empty query recovery, not fabricated default-profile
semantics or inactive spans. Selecting a valid/default profile clears it.
Standalone documents retain their prior analysis defaults; named project
profiles do not invent a manifest for them.
Named package imports therefore use only declared direct aliases, including
already-materialized checksum-verified Git dependencies. Resolution runs no
process, performs no fetch or build, and creates no project state. Registry
dependencies use the same verified cached closure, logical source identities
and exact lock edges; no version-discovery or archive request is made by editor
analysis. A missing
manifest preserves standalone analysis; a malformed, unlocked, unmaterialized,
or checksum-mismatched project publishes the driver's structured diagnostics
and never invents a partial package graph.

The selected profile also supplies warning-group and dependency-warning policy.
It also supplies `raw-pointer-audit = "off"|"warn"|"strict"`. A process option
`gti_lsp --raw-pointer-audit=off|warn|strict` explicitly overrides that profile;
without either selection standalone documents use `off`. Duplicate, missing,
or unknown process values are rejected. Mandatory type/unsafe/checked-borrow
errors remain errors in every mode. Audit warning/error severity comes from
the same frontend boundary as CLI compilation; the LSP does not promote
findings or infer safety itself. Watched manifest changes invalidate these
snapshots even when source bytes are unchanged. No independent dynamic editor
policy is introduced.

The audit never runs on the edit path. It is whole-program provenance
analysis the compiler cannot interrupt, and it made one analysis of an
eight-include file take 41 s instead of 0.6 s, so with it on the edit path
every keystroke stalled the editor for the audit's duration. Edit-path
analysis and completion always pass `Off`. When the selected mode is `warn`
or `strict`, each published generation additionally schedules a background
audit: the same analysis of the same text with the profile's mode, on one
dedicated worker that starts only when no analysis or completion is pending
and the document has been quiet for two seconds (`GTI_LSP_AUDIT_QUIET_MS`
pins the period for tests), or at once on `didSave`. A newer generation
replaces a waiting audit; a finished audit publishes only if its generation
is still current. Its findings are the diagnostics the ordinary result did
not already contain, stored per root and published as additions to that
generation's set, so a document with the audit enabled publishes twice per
settled version: the edit-path result, then the audit's additions. Findings
belong to their generation: a dependency or project change retires them
until the next audit, even when the file's text is unchanged. Among several
waiting audits the most recently scheduled runs first. The protocol layer
holds no list of audit codes; the audit result is diffed against the ordinary
result. The frontend has already applied the profile's
`raw-pointer-audit-library-findings` policy, so by default the editor never
shows standard-library implementation findings for an application file. Because a running audit cannot be cancelled, `exit` ends the process
without waiting for it.

The protocol adapter applies the shared driver's primary-source package
classifier when publishing diagnostics, not a directory-name heuristic.
`dependency-warnings = false` removes dependency warnings without hiding
errors, consumer warnings or their related dependency notes. Filtering does
not discard the analyzed semantic snapshot: hover, completion and other queries
remain available. A dependency opened as its own project becomes the selected
package and retains its own warnings. Watched manifest changes invalidate
diagnostic snapshots through the existing project-input generation path.

An open document whose canonical path is a declared executable or test root
also requests the frontend's missing-entry check (`GTI-S2094`). Ordinary
included files, source-only packages, and standalone documents do not acquire
executable intent. Completion-marker recovery suppresses this check; normal
document analysis clears or replaces it through the existing versioned
diagnostic publication path. The LSP does not scan for `main` itself.

Every open GTI document is still passed to the frontend as a canonical-path
source override. An unsaved dependency buffer is therefore authoritative over
the verified on-disk package root for diagnostics, hover, completion,
definition, and semantic tokens, while generation checks prevent an analysis
captured before that edit from publishing. The protocol adapter does not parse
TOML, reconstruct workspace membership, or resolve dependency aliases itself.

The selected project configuration seeds package, selected-profile and resolved
target flags, uses that profile's execution model, and derives runtime capabilities from the installed
hosted runtime profile. A startup
`--execution-profile single-threaded|concurrent` option overrides the manifest
profile and also configures standalone documents. Omission selects the
selected project profile when present and otherwise remains
single-threaded.

This keeps standalone and concurrent-project diagnostics and the public
`std.thread`, `std.atomic`, and `std.mutex` surfaces aligned with
compiler-driver workflows. Analysis work
additionally runs inside `lang::runGuarded`, and that boundary is deliberately
narrow. Only compiler work runs under the guard: `runIsolatedAnalysis` builds
an isolated `DocumentAnalysis` and its immutable frontend snapshot, and
`publishAnalysis` writes to shared LSP state afterwards, on the normal path.

The boundary isolates protocol publication and exception unwinding:

- **No exception crosses LLVM.** LLVM's `CrashRecoveryContext` is built
  without C++ exception support, so the guarded callback catches its own
  exceptions and returns the outcome as data (`GuardedAnalysis`). The worker
  inspects that status instead of relying on an exception unwinding through
  an LLVM frame.
- **The protocol-state lock is outside the guard.** `stateMutex` protects
  publication on the normally unwound path, not the guarded compiler callback.
  This prevents a skipped publication destructor from stranding that mutex;
  it does not mean the entire frontend operation is lock-free.

**Remaining fault-state gap (2026-10-11 audit):** `analyzeDocument` supplies the
shared `FrontendCache` inside `runIsolatedAnalysis`, and its lookup/store methods
acquire their own mutex. A fatal signal during one of those critical sections
can skip the lock destructor or interrupt a cache update. In-process recovery
therefore cannot guarantee that the cache or future workers remain usable.
`test_worker_survives_failed_analysis` covers missing-dependency failures followed
by healthy analysis/hover; it does not inject a crash under a cache lock. The
parser-depth regression proves bounded diagnostic recovery, not arbitrary fault
recovery. A stronger promise needs a state/lock-safe recovery design and
dedicated fault-injection evidence, or process isolation.

After a contained crash the partially built analysis is deliberately leaked
rather than destroyed, because running destructors over an abandoned frame
risks a second fault. The document is skipped and its pending semantic
requests are rejected.

This is crash containment, not process isolation. In-process recovery cannot
undo heap corruption that occurred before a fault, so a sufficiently damaging
crash may still leave the server unhealthy even though the worker survives.
A crash inside a native macro request gives back what the request held of the
engine's shared state, under that state's mutex. If the fault struck while the
thread already held that mutex, the server deadlocks there. Little code runs
under it, and none that compiles or runs a macro.
Process isolation remains the stronger option if that guarantee is ever
required.

### Procedural macros in the editor

`gti_lsp` selects its macro engine as `gti` does, native by default, and is the
executable its workers are started from, so a worker invocation is answered
before any server option. [Native procedural macro worker](backend.md#native-procedural-macro-worker)
describes the engine and `GTI_MACRO_ENGINE`.

A macro the native engine does not support, or could not run, is an ordinary
diagnostic of that document version. The server goes on and the next analysis
runs the macro again. The compiler's cancellation reaches the engine: a newer
edit ends a wait for another request's library or worker, and ends a running
request by killing its worker. Nothing a cancelled request made is published to
the client or saved. Saved libraries, producer proofs and expansions are keyed
on the executable, so the server and `gti` each keep their own.

Successive snapshots share a private, bounded producer store (128 MiB)
beside the editor's staged program store. It uses the
[same producer validation](semantic-analysis.md#reusing-a-verified-producer)
as a command-line build. Speculative foreground body checks have read-only
access. Each new invocation still checks the current argument and observations.

The server writes disk records only while every open document holds the text of
its file. With any unsaved document, whichever it is, it reads saved records
and writes none: otherwise each pause while typing in a large macro would leave
some 50 MB that nothing reads again. A save starts no analysis. What the unsaved
text compiled stays in the server's memory, and its library is saved only if a
later analysis runs it. So a macro edited in one session can be compiled once
more in the next.

Workers belong to the server. They end when it exits, and a killed server's
end by themselves.

## Protocol Boundary

The Neovim plugin honors explicit `GTI_PATH`, `GTI_LSP_PATH` and
`GTI_TREE_SITTER_PATH` overrides. In legacy mode, an explicit compiler/server
path's sibling parser takes precedence over the plugin's bundled parser; an explicit
parser path remains first. Rolling channel version differences between plugin
and toolchain are allowed, while the compiler and server must agree on version
and on build identity when both identities are available. Grammar compatibility
is checked independently. Managed `gtiup` selections follow each project's
toolchain independently of the plugin version. Attachment does not spawn
version probes or repeat a managed selection; it uses the launch record.
`:GTIInfo` probes on demand and reports selected paths alongside the actual
attached server command and its build/preview identity captured at launch
(attachment fallback for custom command tables),
so changing `PATH` does not misidentify a server that is already running.

Editor snapshots publish the compiler-owned `GTI-I0014` error for removed GTI
include syntax using the same source-loading rule as build/check requests. The
former optional `legacy-include` migration warning is removed. Module conversion
has no automatic fix because dependencies require explicit interfaces and
exports and conversion can change visibility.

`src/lsp/main.cpp` owns JSON-RPC IDs, capabilities, URIs, UTF-8 byte to LSP
position conversion, request/result serialization, diagnostic publication,
workspace edits, cancellation, and semantic-token wire encoding. It advertises
full document sync, formatting, semantic tokens, hover, completion,
definition, signature help, references, document highlights, document symbols, and rename
with prepare support. It advertises quick-fix code actions when the client
supports code action literals. Document symbols are hierarchical when the
client negotiates `hierarchicalDocumentSymbolSupport` and flatten to
`SymbolInformation` with container names otherwise; rename responses use
versioned document changes when the client supports them.

The protocol translation unit uses `llvm::json` as private parsing and encoding
machinery. Incoming payloads are parsed into RAII value objects and invalid
UTF-8 is rejected as a JSON-RPC parse error. IDs and params retained by queued
or superseded requests are ordinary value copies, so asynchronous request
lifetime does not depend on protocol-library retain/release calls. GTI still
owns the JSON-RPC/LSP object schema and validation; no LLVM JSON type crosses a
public header or enters compiler snapshots.

The shared compiler token contract classifies `double` as a built-in type and
the complete `d`/`D`-suffixed decimal as one numeric semantic token. The LSP
does not rescan the suffix or infer float width independently.

Diagnostic serialization preserves compiler codes, severities, groups, phases,
hints, related locations, and fix-its while respecting the client's
`publishDiagnostics` capabilities. Hints stay in the plain-text message for
universal display and are also exposed as structured data when supported.
An empty diagnostic list in a code-action request discovers current repairs
intersecting the requested range. When a client supplies diagnostics, the
server checks their identity against the current publication.
Ownership explanations use this same serialization: move-site notes,
borrow-origin/later-statement notes, and read-only declaration notes remain
compiler-owned half-open byte spans until protocol conversion. Their intentional
repair options are plain hints, not automatic moves, clones, mutability changes,
or effect reorders. Correcting an overlay clears the former explanation on the
next document generation; a diagnostic from the prior version cannot authorize
an action on the replacement source. Terminal display-cell expansion never
enters LSP messages or UTF-16 ranges.
Compiler diagnostic tags are published only when the client's negotiated
`tagSupport.valueSet` admits that exact LSP tag; the current unreachable-code,
unnecessary-`mut` and unused-unsafe warnings use `Unnecessary`. Quick-fix
applicability is compiler-owned and distinct from preference. Unannotated fixes,
including unused-`mut` removal and `[[discard]]` insertion, require review:
they remain discoverable and manually invocable but are not preferred.
An LSP `Automatic` trigger requests action discovery (for example, a lightbulb
after a selection change), not automatic application, so it does not hide
review-required alternatives. Only a producer-proven `MachineApplicable` group
may retain preference. See the [LSP code-action contract](https://github.com/microsoft/language-server-protocol/blob/gh-pages/_specifications/lsp/3.18/language/codeAction.md).
Selected mutable-reference constructor arguments count as mutable uses in the
compiler. Changing a constructor from read-only to mutable-reference removes
the obsolete warning and its quick fix; an old diagnostic cannot remove a
now-required `mut` in the new document generation.
When the client supports literal quick-fix actions, a diagnostic carrying at
least one structurally valid repair group appends `(fix available)` to its LSP-facing
message. The compiler diagnostic text remains unchanged, and clients without
that action capability are not promised an unavailable editor operation.

Non-exhaustive payload-enum switches expose the compiler's `Insert missing
switch cases` repair. It inserts missing tag-only arms with TODO comments and
`break`, preserving existing arms. It requires review and is not preferred:
the action supplies scaffolding, while payload access and case behavior remain
author decisions. The existing version/source checks also protect these edits;
the adapter neither computes enum coverage nor parses diagnostic text.

For ordinary enums, the editor requests a hint on a switch that omits named
values. The same reviewed edit works for variables, fields and call results.
On an empty switch, placing the cursor between the braces selects the hint.
Completing the named cases or adding a default removes it.

Equal nonempty repair IDs group edits atomically; different IDs and legacy
singletons remain alternatives. This first profile supports one open target
document per group. It rejects unknown or inconsistent source text, cross-file
groups, invalid/reversed ranges, UTF-8/CRLF splits, overlaps, ambiguous touching
insertions, no-op members, incomplete suggestions and mixed applicability.
No fix-all operation is offered. Full captured text must match the target's
current overlay; versioned `documentChanges` carry the live document version.
A repair published by the open file can use its producing stage's current
inputs. Repairs reported by another root require current completed snapshots
for both the originating root and the requested document.

For clients negotiating diagnostic `dataSupport`, repair-bearing diagnostics
carry `repairSnapshot` (root URI plus analysis generation), `repairId` and
applicability. Echoed stale generations cannot authorize an edit, even if the
text changed back to identical bytes. Clients without diagnostic data retain
the current-source manual path; clients without `documentChanges` cannot enforce
a version at application time. Neither fallback promises closed-file or
cross-document transactions. Structural group validity is not a proof that an
intent-changing suggestion should be applied automatically.
When several open roots diagnose the same dependency span, publication merges
their related information instead of selecting one root arbitrarily; distinct
include and instantiation locations therefore remain visible on the one
deduplicated diagnostic. Diagnostics with different hints or fixes remain
distinct. The same grouping applies to identical primary errors from multiple
concrete instantiations in one root; every substitution note and requesting
location is retained. This presentation grouping does not deduplicate the
compiler's instance-owned diagnostic records.
Quick fixes come only from compiler `Diagnostic::fixes` associated with the
current source/generation, an intersecting request range, and an exact
client-provided diagnostic. Position conversion is tested at the protocol
edge; compiler source spans remain half-open UTF-8 byte ranges.
Unresolved declarations publish compiler-validated missing-import fixes through
this same path. This covers project functions such as `example::test()`, types,
aliases, values, scoped enumerators, static members, and concepts, not a catalog
of standard-library type spellings. Semantics marks the unresolved lookup on
the diagnostic; the protocol adapter never extracts names from its message.

The driver supplies search roots for the selected package and its declared
direct dependency aliases. Standalone files search their parent directory;
dependency and standard-library candidates come only from explicit public
module maps. Same-owner discovery recurses through `.gti` files, excluding hidden/build directories, nested
packages without their own search authority, and symlink escapes. Unsaved
files and dirty overlays participate. Candidates must be explicit module
interfaces. Dependency fixes use the direct alias and declared module name;
standard fixes use `std.name`; same-package fixes use a relative quoted import.
Public facades contribute their explicit re-export closure, including declarations
whose bodies live in registered implementations. Candidate discovery remains a
syntax filter; a speculative compile validates the selected canonical exported
symbol and the actual requesting program before offering an edit.

Optional discovery has per-invocation caps of sixteen candidate scans and eight
speculative analyses, plus a 250 ms cooperative time budget, configurable through
`FrontendOptions::includeDiscoveryLimits`. Within the scan cap, one confirmation
may finish before elapsed time prevents additional work. Elapsed preparation
time alone therefore cannot suppress the first confirmation, including one for
a declaration exposed through re-exports. A zero allowance disables work. The budget is checked between
operations; preparation and an in-flight analysis can exceed it. Exhaustion
preserves ordinary diagnostics and finalizes already-proved fixes; it does not
cancel or invalidate the original snapshot. This bounds repeated speculation,
not the latency of one analysis. Direct modules take precedence over facades,
and a filename matching a requested name gets priority within that ordering.
Lexical type-declaration spellings rank before mere uses of a name. These are
search heuristics, never semantic evidence or reasons to exclude a candidate.

Trials reuse matching cached preambles but defer construction on a miss, since
an inserted import changes the graph used in the preamble key. Discovery never
schedules these throwaway deferred builds. Candidate-cache statistics expose trial wall time. With
`includeDiscoveryLimits.collectTimings`, they also expose semantic/HIR and
preamble build/adoption time. The owning test executable accepts
`--profile <repository-root> [plain|preamble] [unlimited|bounded] [name]`
to compare cold and repeated discovery, optionally for one requested name.
`bounded` exercises the production defaults; the default probe removes the
time limit and raises the trial allowance to measure the underlying work.

`include_suggestions.cpp` uses the lexer as a cheap candidate filter and the
existing source loader/parser to discover declaration names. `FrontendPhase::Parsing`
stops the canonical frontend before semantic analysis; it is not another
declaration parser or semantic index. A candidate edit is then checked in a
separate frontend snapshot of the actual requesting program. The existing
definition query must resolve the original occurrence to that candidate file,
and the edit must introduce no new errors. Wrong namespace, access, overload,
configuration, package, and module guesses therefore fail closed. Existing
unrelated errors may remain; a candidate that reveals additional errors is
conservatively withheld until those errors are addressed. No discovery runs
for a snapshot without unresolved-name requests, with source-loading or parser
errors, or for completion-marker analysis. Parser recovery still supplies its
ordinary diagnostics and semantic queries, but an import edit cannot repair
syntax in the frozen source graph. Skipping discovery in that case avoids a
workspace-wide scan whose speculative edits would all be rejected; fixing the
syntax restores import suggestions on the next snapshot.

The editor publishes the ordinary diagnostic and semantic snapshot before doing
missing-import discovery. The compiler exposes immutable discovery: it reads that
snapshot and returns diagnostic enrichment, without copying the semantic model
or changing any published identities. The analysis worker performs this optional
work after serving pending semantic requests. A newer edit cancels the candidate
scan and speculative trials; publication also requires the same root generation,
frontend pointer and discovery generation. Repairs, including negative searches,
remain conservatively invalidated by source changes. Enrichment replaces only
diagnostics, never the semantic snapshot or its tokens. Its cost is excluded from
the edit-debounce median. The opt-in frontend trace reports `includeSuggestions`
and `includeSuggestionsCancelled` separately from ordinary analysis.

This separation addresses the error-recovery path where searching broad public
facades for an unresolved type took seconds after the ordinary error was already
known. CLI compilation still enriches its final diagnostics synchronously using
the same discovery implementation and proof requirements.

The service shares the bounded parsed-unit cache but retains no semantic IDs
across snapshots. Edits preserve BOM/CRLF and follow a module header when the
requesting file has one. Within the search budget, multiple proved files produce separate,
deterministic, non-preferred alternatives rather than silently choosing a
declaration.

The editor also shares an `IncludeDiscoveryCache` across snapshots. It keeps
only syntax-level facts derived from source text: each candidate text's token
spellings, and each candidate interface's parse-only scan (export-surface
declaration names, surface units and every unit the load read). A scan is
reused only when its context is unchanged and every unit it read still has
the same text. The context covers the frontend cache context (target and
configuration), the prelude and library roots, and the source-owner
resolution identity with its roots. Discovery reads the current text of each
input from the frozen snapshot, an unsaved buffer or disk, and compares it.
Rows from loads with unresolved imports are never stored. Explicit
invalidation is therefore reclamation rather than the correctness mechanism.
A source invalidation drops rows that read the path, and a project-model
change clears the cache. The speculative analysis that proves each fix always
runs again, so reuse cannot change a suggestion.

Discovery also skips speculative analyses that provably cannot succeed. A
missing name `a::b::name` resolves after an import only if every written
qualifier resolves. A qualifier that no unit of the analysed program spells,
other than as a qualifier of a use being repaired, can only gain a meaning
from the imported export surface. That surface must then spell it. A
candidate whose surface never spells such a qualifier is not analysed for
that use. For example, standard-library interfaces that declare a `value`
member are no longer analysed for `api::value`. A qualifier the program spells
elsewhere imposes nothing: a namespace alias, a reopened namespace or a local
declaration may already give it a meaning. Unqualified names keep the
declaration-name filter alone.

Open/change/close and watched-file events refresh snapshots that requested
discovery, including negative searches and newly created files outside the
loaded graph. A discovery-generation check rejects an in-flight result after
any source change; ordinary loaded-source generation checks remain unchanged.
Code actions still require the current source and diagnostic. This deliberately
uses conservative invalidation for unresolved snapshots rather than adding a
persistent background project index.

## Incomplete Source

Editor analysis opts into source-graph recovery as well as parser recovery and
semantic analysis of recovered declarations. A missing import retains the
available units for independent diagnostics and queries; it does not make the
source graph valid. Such snapshots never produce HIR/MIR, cache semantic
preambles/instances, or synthesize a test entry. Ordinary compilation remains
fail-closed at source loading. Completion runs a dedicated frontend analysis with a cursor
marker so the parser/analyzer can capture real scope, receiver, visibility, and
overload candidates in fragments such as `object.` or `foo(`. A variable
initializer that consumes this marker remains available to semantic completion
even when the user has not yet typed its trailing semicolon; ordinary compiler
snapshots continue to reject that source. Published diagnostics do not gate
completion when the marker's scope and receiver remain recoverable: an
unrelated error such as a missing return in the enclosing function remains
visible while candidates are returned. Features may return partial or no
semantic results; they must not confidently invent missing meaning from
punctuation.

## Current Limits

- Retained documentation is consumed by hover, completion, signature help and
  the compiler-owned documentation index used by the separate reference site.
  Website projection/publishing has its own [reference-documentation contract](reference-documentation.md).
- Definition, references, document highlights, and rename are implemented
  from exact resolved symbols. Rename is deliberately limited to
function-local names: identities visible outside the entry document's
  source graph may have references in unopened dependants the snapshot cannot
  see, so the compiler query rejects them instead of producing an incomplete
  edit. A project symbol index is not implemented.
- `SymbolId` is snapshot-local. There is no durable cross-analysis identity.
- Document overlays, dependency scheduling, diagnostic aggregation, and most
  request freshness rules remain in the protocol class. The exact reusable
  frontend-input identity/cache seam is extracted; broader state extraction
  should follow a concrete testability or feature need.
- An edit can repeat registration, body checking and HIR discovery.
  [Reusable frontend work](#reusable-frontend-work) describes each cache's
  admission rules. Trace the work that still runs on ordinary edits before
  choosing a reuse strategy.
- Editor MIR checks callers of library-only instances against signature-only
  declarations, but MIR does not yet accept every call to a declaration as it
  accepts the call to the lowered body (see "Signature-only declarations" in
  [mir.md](mir.md)). A snapshot MIR rejects is analysed a second time with
  library-only bodies (`mirSignatureOnlyFallback` in the trace), so such a
  snapshot costs both analyses on the first confirmation. Compare current
  editor diagnostics with a fresh check, including errors reachable only
  through omitted instances. Measure how often this fallback occurs and its
  impact on time to a usable result. [Earlier measurements](archive/engineering-history.md#editor-reanalysis)
  describe a different container implementation.
- Project analysis follows the package containing the opened document and the
  driver's default or explicitly selected profile on the host platform. Unique entry roots and
  single-target packages infer their target defines; shared/ambiguous sources
  in multi-target packages receive only package/profile flags. The protocol has no explicit
  workspace-package, target, or cross-target selection
  request yet; adding one requires a client-facing configuration contract,
  not another manifest parser.
- Crash containment is best-effort and in-process. Protocol publication stays
  outside the guard, but the shared cache's lock/update recovery gap and heap
  damage prevent a general post-fault worker/state usability guarantee.

[ADR 005](../decisions/005-lsp-compiler-semantics.md) records why language
features share compiler semantics.

## Interactive analysis

The pool uses interchangeable workers. Parsed units, checked returns and
library instance deltas have distinct reuse rules. Evaluate alternative
indexing and caching designs against the current dependency graph, freshness,
memory use and interactive latency.

For responsiveness work, replay a normal editing sequence over the protocol,
including partial member names and a dependency edit. Check the expected
suggestion for each current version. Compare time to the first useful result,
typical and slow responses, and missing or stale results. Count empty replies
separately so faster failures cannot improve the apparent latency. Use traces
to attribute repeated work and distinguish background diagnostic publication
from foreground completion.

### Foreign storage queries

Foreign-variable hover uses the compiler's resolved external-storage identity
to display C linkage, source access, exact renamed native symbol and unsafe
load/store obligations at both declaration and use sites. Definition, references
and semantic tokens retain the ordinary global symbol identity. The protocol
does not infer ownership from an external declaration or add a fix accepting an
unsafe access. Incremental diagnostic and hover tests cover edited link names,
UTF-16 positions and clearing stale unsafe-access errors.

Macro completion uses the resolved declaration identity to insert `!` and typed
argument placeholders (or a braced input placeholder for procedural macros).
An existing marker, generic clause or argument list suppresses duplicate call
syntax. The missing-marker diagnostic publishes a machine-applicable insertion
fix through the normal versioned repair contract.

### Analysis error limit

`gti_lsp --error-limit N` overrides the root package's `[limits].error-limit`
setting for editor requests. The default is 20; zero is unlimited. See the
[shared analysis budget](diagnostics.md#analysis-error-budget). The terminal
`GTI-D0002` diagnostic is published with the errors, and a subsequent corrected
snapshot replaces it normally.

### Generated declarations

[Registered generators](declaration-generation.md) participate in project
analysis and completion under the selected target. The language queries
join a checked definition span to the generation record for that exact
overload. Hover, definition and the existing `gti/inspectMacroExpansion`
request use this record. A preview is read-only. Generator files, selected
interfaces and tracked data inputs invalidate dependent snapshots.

### Tracked output diagnostics

[Output producers](tracked-outputs.md) run in read-only project analysis.
The selected target supplies the checked records. Diagnostics identify the
manifest registration and producer source. Clients advertising related
diagnostic information receive both locations. Changes to tracked files
invalidate the associated analysis. The server never publishes a generation.
