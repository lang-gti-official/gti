# Frontend: Sources, Lexing, Parsing, And AST

Status: Current implementation.

The procedural macro frontend recognizes `#macro(proc)` and the explicit
`name! {...}` and `name!({...})` invocations. All macro invocations require
the marker. Typed generic calls spell `name<T>!(...)`, while ordinary functions
keep `name(...)`.
`SyntaxCapture` retains immutable tokens, exact input text, source spans and
text-relative token ranges. Token inputs and embedded GTI groups balance
delimiters using GTI lexical rules. Libraries own the surrounding markup.
Procedural string reads use the decoded token payload. The syntax arena
maps substrings lazily using escape boundaries from the ordinary lexer decoder
and the captured token's written source origin. Generated tokens carry only an
attached origin and have no substring mapping. The existing diagnostic pipeline
carries the resulting source byte range to the editor.

Before directive processing or processed-unit replay, the source loader rejects
directives/imports inside any explicit macro invocation (`GTI-I0015`). A
rejected unit publishes no directive effects or dependency edges. Ordinary
braced calls and ordinary configuration directives keep their existing behavior.
The parser retains capture ownership in `Call`, and AST cloning remaps token
expansion identities without losing source/trivia. The formatter preserves
opaque groups, including incomplete editor input. Semantics executes completed
imported bodies through verified MIR and checks their sealed expression output.
The external HTML package exercises this path with transitive helper imports.
Processed-unit reuse preserves exact source/configuration identity; semantic
expansion reuse never crosses a new target/configuration snapshot. The project
cache includes the library and transitive helper source graph, so body, input,
trivia and helper edits cannot reuse a stale executable. See
[RFC 0001](https://github.com/lang-gti-official/rfcs/pull/1).

The compiler also has a bounded lexical operation for one already selected
braced group, `Lexer::scanProceduralGroup`. It accepts an input kind and
opening byte offset and returns the exact group, its end and half-open token
ranges for interpolations. The token mode uses ordinary GTI throughout. The
source mode treats unescaped braces outside double quotes as delimiters.
Backslashes protect braces, double quotes and backslashes without changing the
bytes. Inside interpolations the ordinary lexer owns comments, strings,
characters and nested delimiters. A failed scan returns a problem and offset
without a partial capture. Both modes check syntax byte, token and depth
limits and reject directive tokens. Literal text has no loader effects.

The loader and the standalone lexical operation share the group scanner.
For a marked braced invocation, the loader advances a `ProceduralPrefix`
through the tokens preceding the opening brace. It resolves earlier imports
once, following their re-exports. A per-load `ProceduralInputs` index reads
the providers’ declaration syntax, including inactive branches. Only
compiler-bound types from the trusted syntax module establish a grammar.
Aliases, namespace scopes and earlier using declarations contribute possible
bindings. The prefix scanner records a grouped selection only after the
closing brace and semicolon, with one binding per member. Ordinary
declarations take precedence. Selective and whole-namespace bindings
contribute together at the innermost matching scope. A conditional binding
leaves its fallback in consideration.
Conflicting grammars produce GTI-S2124 before the suffix can supply imports.
An unavailable grammar leaves ordinary token scanning in force.

For split modules the loader stages private signatures from each proven
prefix before loading the other registered members. The temporary parser
can close an unfinished body to extract its header. It never publishes a
body. When another member supplies a grammar, discovery can advance past
that call and expose later declarations. An unresolved call with a common
closing byte under both grammars can be crossed without choosing either
interpretation for execution. A circular dependency on divergent boundaries
requires a declaration before the calls. These scans use only the proven
imports of the file being scanned. Module membership does not import a
sibling's private dependencies. The registration pass retains authority
over runtime initialization order.

The opening brace records the selected grammar. A source group contains
delimiter tokens and the GTI islands. The unit retains the complementary
prose byte intervals for tooling. Semantic analysis checks the active
binding and its parameter again before admitting an expansion. See
[the language contract](../language/execution.md#procedural-expression-macros)
and [draft RFC 0016](https://github.com/lang-gti-official/rfcs/pull/19).

The lexical cache retains the original independent scan of marked callers.
Each load reselects their groups with the current imports before accepting
diagnostics or processing directives. Their processed tokens cannot replace
that independent row. Parsed-unit, body and expansion keys distinguish the
selected grammar, even for identical empty groups. Portable body records
use a zero line tag followed by the source opening offset and the real
line for source captures. Restoration validates the group and wrapper and
reconstructs the original token locations. Existing token records keep
their encoding.

The frontend converts one entry source and its dependency graph into a
syntax-preserving `Program`, then hands that owned tree to semantic analysis.

Typed `#macro` declarations remain parser-owned structured syntax, with an
implicit void or explicit typed result and a retained macro declaration identity. They are not
text replacement directives consumed by `SourceLoader`. Names, generic
parameters, exact typed value parameters, defaults, constraints, attributes and
braced bodies use the ordinary parsed syntax; semantics owns eligibility and
expansion. A marked `Call` retains the `!` token and its raw capture with
the written opening and closing delimiters. A bare brace group has no typed
alternative. Its tokens go directly to procedural execution after declaration
lookup, and compiled bodies retain the braces and their original locations.
A parenthesized invocation can also carry parsed expression arguments. The
parser attempts the typed argument grammar under its existing nesting budget,
retaining any errors on that alternative. Semantic name
resolution selects typed arguments or opaque procedural input before argument
analysis; raw input never executes parser or loader directives. This keeps typed
macro substitution structural even when macros invoke other macros, without
requiring parser knowledge of imported declaration kinds. An unmarked call to a
resolved macro is rejected with a targeted marker-insertion fix.

Expression parsing also retains a half-open byte extent for each complete
written assignment-expression and full comma-expression. This syntax-owned
`Expr::writtenOrigin` shares one immutable extent across ordinary clones and
includes interior trivia and closing syntax even when an AST node does not
otherwise need those tokens. Ordinary clones preserve that
origin. Whole-expression substitution preserves the replacement's origin;
cloning a parent whose children are substituted invalidates the parent's
origin, because the resulting composition was never written as one expression.
Synthetic syntax starts without an origin. Consumers require an available
matching `SourceManager` buffer instead of reconstructing source from AST names.

## Source Loading

`SourceLoader` is declared in `include/gti/source_loader.h`; its canonical path,
import-resolution, cycle, provenance, package, graph-recursion, and
source-manager algorithms are compiled into `gti_compiler` from
`src/compiler/source_loader.cpp`. The private `LoadedLexicalUnitLoader` owns
one unit's file/overlay byte acquisition, stable digest, lexical cache lookup
and publication, completion lexing, tokens, and exact lexical diagnostics. It
has no import or graph authority. The private incremental
`ConfigurationDirectiveProcessor` owns conditional frames, target/flag
selection, `#define`/`#undef`, inactive spans, configuration tokens, and their
existing diagnostics.
`SourceGraph` traversal/mutation and `SourceManager` location work compile in
`src/compiler/source_graph.cpp` and `src/compiler/diagnostic.cpp`. The loader
canonicalizes source identity, lexes each unit, rejects GTI `#include` with
`GTI-I0014`, resolves imports and target/configuration conditions in source
order, and builds `SourceGraph`. Rejected include directives do not load their
target. `SourceLoader` advances the directive processor one lexical step at a
time, retaining graph ownership. The initial valueless flag set comes from
`FrontendOptions`; active source-local `#define`/`#undef` directives update it
and are removed before parsing, without substituting tokens. Imported modules
start from compiler-supplied flags and restore the importer's flag state on
return. Definitions in an inactive branch do not leak. The loader records the
source-ordered value on each `defined(NAME)` token while retaining every branch
for the parser; semantic selection owns target and build comparisons and
composition. The loader evaluates build conditions against the same immutable
build facts as the parser's condition tree. Selection contributes to unit syntax
digests and the build facts are part of the frontend cache context.

Quoted imports select relative GTI interfaces within the owning package.
Named package imports resolve only through the driver's immutable package graph
and direct dependency aliases. Package units retain stable identity and path
provenance but remain ordinary untrusted GTI source. Direct mode does not
discover manifests or synthesize package roots. Imports are load-once edges,
not textual substitution. The implicit prelude is an edge to every ordinary
unit. Source-written dependency edges retain their exact spelling and lexical
occurrence for deterministic, host-path-free failure metadata; these facts do
not provide an alternative resolution mechanism.

`embed_bytes` adds a binary input at an authored literal call site. The
source loader authorizes the source-relative path using the source owner, then
reads a bounded snapshot of a regular file. Binary inputs are separate from
GTI source units, so they share neither the UTF-8 source contract nor module
visibility. The graph retains the literal's origin, canonical bytes, and any
resolution failure. Source analysis reports a failure when it checks the
expression. The source graph is also the authority for macro-expanded copies
of the expression. Generated syntax alone cannot request another file.

Ordinary `Frontend::analyze()` in `src/compiler/frontend.cpp` performs this load
itself. The compiled driver also exposes `loadCompilationInputs` for
project-cache orchestration. It still
uses `SourceLoader`, retains the resulting `SourceGraph`, `SourceManager`, and
source diagnostics as one snapshot, and either hashes that snapshot for a
verified cache hit or moves it into `Frontend::analyzeLoaded` on a miss. The
loaded entry point resumes the same parser/semantic/HIR/MIR pipeline; it is not
a second import resolver or frontend representation.

Source files are opened in binary mode. Before tokenization, the lexer validates
the complete source as strict UTF-8 and rejects a lone CR; this makes file,
overlay, direct-compilation, and LSP snapshots share one byte contract on every
host. An optional UTF-8 BOM is skipped only at byte zero. The source manager,
cache digest, token positions, and diagnostics still retain the exact written
bytes. LF and CRLF both advance one logical line, and display-line extraction
removes both bytes of a CRLF terminator. Invalid UTF-8 (`GTI-L0013`) or newline
spelling (`GTI-L0014`) produces one lexical diagnostic and an EOF-only token
stream so later phases cannot cascade. ASCII remains the complete identifier
and token alphabet; a valid non-ASCII scalar outside a comment or string is
grouped into one `GTI-L0015` span.

Each `SourceUnit` retains its path, stable exact-source digest, logical import
where applicable, tokens, token-granular inactive spans for editor
presentation, dependency edges, and final declaration range in the combined
transitional `Program`. Semantic
visibility uses the graph: a unit sees itself, the exported surface of its
imports and explicit re-exports, and the prelude, not arbitrary declarations in
the combined AST.

Explicit `export module net.http;` interfaces retain a canonical dotted module
name and an exact source name span. The loader consumes the header and resolves
unconditional imports, retaining `Import` and `ExportImport` dependency kinds.
Import tokens remain in the parser input so an import inside an unfinished
parameter or initializer cannot disappear into valid source. `SourceImport`
records preserve the written declaration/name spans, lexical segments, resolved
target, re-export flag, and unresolved or incomplete status for editor queries.

The immutable `SourceOwnerRegistry` separates public resolution and containment
from trusted compiler provenance. Packages, generated bindings, and configured
toolchain roots use the same owner-local public module maps and direct alias
edges. Quoted imports stay inside the same canonical owner, including private
helper modules; a path escape cannot bypass a dependency's public map. Direct
compilation remains manifest-independent and receives a direct source owner.
Exact local dotted names take precedence only when there is no competing direct
alias prefix; a collision is diagnosed rather than guessed.

Resolved package descriptors also carry the manifest version. Together with
the owner's manifest name this supplies `std.package`. The source loader creates
one private generated module per package and resolves that contextual import to
ordinary `constexpr std::string_view` declarations. Their declaration owners
keep identically spelled constants separate across dependencies. Generated text
is authoritative over disk/overlay bytes, participates in source hashing, and
name/version join the owner resolution identity for semantic cache invalidation.
No backend or LSP-specific metadata lookup is involved.

The configured standard owner exposes the reserved implicit alias `std`. Its
installed `module-map.json` contains a `modules` name-to-relative-path object and
a `default` module name for `import std;`. Invalid names, absolute paths, and
canonical containment escapes are rejected; absent maps expose no public
modules. Embedding callers can supply a descriptor explicitly. Public names do
not confer compiler trust: canonical trusted standard paths still establish
`StandardLibrary` provenance independently. Logical owner identities and module
maps join build cache identity without embedding relocatable checkout roots.

Canonical interface paths remain the owner registry's authorization and identity
facts. Separate authored lookup paths retain the declared spelling through
symlinks. Import records expose both paths: the authored path is only a filesystem
notification key, including when a target is missing or rejected. Loading always
revalidates canonical ownership; notification metadata grants no source access.
Editors retain prior observed dependency keys only for unchanged root text during
incomplete recovery, so deleting and recreating a registered interface refreshes
diagnostics without retaining stale semantic output.

An import target must declare an explicit module interface. The former
`ExportInclude` republication and per-module include-configuration replay paths
are removed; `#include` is recognized only to emit the removal diagnostic.

The parser retains an optional export token on declarations. Frontend assembly
collects their exact ranges, including inherited namespace exports in selected
configuration branches, from the fresh or cached AST. These are syntax requests,
not a separate symbol catalog.
Semantic analysis validates export eligibility and publishes each declaration
and overload through `SourceGraph::isDeclarationVisible`. Ordinary source
imports remain non-transitive; explicit re-export edges publish their imported
surface. There is no legacy unit republication path.
Definition-site generic context preserves private implementation lookup. A
public result can retain an inferred private nominal type without exposing its
name. Tooling consumes resolved semantic scope/occurrence facts rather than
filtering reachable members by module name. Initialization, failure provenance
and caches retain the ordered source graph, including import and re-export edge
kinds.
HIR/MIR and C++ emission use existing executable contracts; this is not binary
or separate compilation.

Registered `PackageSourceRoot::moduleImplementations` extend that closure after
ordinary imports finish. Each implementation must start with a matching
`module net.http;` header and be registered with that interface. It shares the
interface's canonical `ModuleId`, making its interface available implicitly
without granting access to sibling modules or nested-name prefixes. The graph
retains private implementation roots
for dependency-first compilation, without adding interface-to-implementation
visibility edges or an artificial import cycle. Only reached registered
interfaces activate their bodies; newly imported interfaces extend this
closure. Implementation bytes, configuration replay and overlays use the same
source snapshots as other inputs. No backend or LSP filesystem discovery is
needed.
After this closure is complete, the loader validates explicit imports with each
interface and its registered bodies grouped as one module. A dependency cycle
through different implementation files is rejected with `GTI-I0001`, even when
ordinary file loading has already finished both interfaces.

For `ReturnType Owner::method(...) { ... }`, the AST records the syntactic owner
path. Semantics matches one existing member and stores an immutable-syntax
declaration/definition association in its snapshot. `FunctionInfo::declaration`
remains the API/contract identity; `bodyDeclaration()` selects executable syntax,
body parameter bindings and definition-site lookup. Instance overlays resolve
the same association without mutating cached ASTs. HIR instances use that body
and the canonical FunctionId. LoweredProgram emits only the canonical member
declaration, seals its body association, and gives MIR the existing call,
ownership and cleanup contracts. The definition is not a second namespace
function. No generated C++ signature matching supplies GTI meaning.

Semantic catalog copies own their callable records and rebind every overload
candidate to those copied records, including visible ambiguity alternatives,
class members, protocol operations and enum symbols. Copied body-flow scopes
and indexes use the receiving catalog as well. Completing an interface prototype
in a resumed request therefore updates only that request; it cannot mutate the
cached preamble or retain a candidate pointing at the preamble's incomplete
record. After registration resumes, declaration indexes refresh from the complete
catalog while existing variable flow facts retain their declaration identity.
Namespace globals established during prefix body analysis may be absent from
that catalog; their owned entries and visible ambiguity candidates are retained
explicitly. The ordinary namespace declaration checks validate these prefix
globals against newly registered names without replaying initializers or moving
mutable value facts into the catalog. If a new declaration invalidates a prefix
global, the visitor discards the complete resumed request and analyzes afresh;
no initializer, effect, value or journal facts survive that fallback. The cached
prefix remains immutable and reusable by later valid edits. This keeps added
overloads, declaration collisions and ambiguities equivalent to uncached analysis.
Resuming also starts fresh raw-result and complete-return query journals: their
mutable summaries, budgets and pooled worker catalogs belong to one request,
so a prefix-only worker cannot be reused after the declaration catalog expands.
A prefix that produces semantic errors is not cached: it may be incomplete
without a later implementation body, as with a separate constexpr definition.
The frontend then analyzes the complete program and publishes only those
diagnostics, rather than preserving provisional prefix errors.

Artifact builds set `FrontendOptions::lowerReachableOnly`. The complete program
is still analyzed, but MIR and everything after it receive only the instances
reachable from the program roots; see
[HIR](hir.md#reachable-executable-prefix). Artifact builds also set
`lowerLibraryReachableOnly`. HIR still lowers the entry unit and every
application or package unit completely, but lowers compiler-trusted
declarations only when the roots reach them. `gti check` keeps complete HIR
lowering. Unreached compiler-trusted bodies therefore avoid HIR lowering;
application and dependency-package bodies do not gain that exemption.
Optimization and executable emission use the reached artifact prefix, with
the retained declaration/physical-carrier dependencies documented in HIR and
backend contracts. Imported trusted units still cost semantic analysis of
every body they declare.

### Reusable lexical and parsed units

`FrontendCache` is an optional frontend input owned by a coordinator such as
the LSP. It holds lexical and parsed units and one immutable generation of
[application return facts](semantic-analysis.md#application-return-reuse).
The latter carries no syntax pointers, snapshot-local symbol IDs, HIR, MIR
or backend state. A unit key contains its canonical path, coordinator-supplied
source generation, stable exact-content digest, normalized target data layout
and configuration flags, and an entry completion offset when present. Parsed
rows additionally key the exact post-directive token-stream digest, including
resolved configuration-flag values and source geometry, plus a deterministic
digest of that unit's transitive dependency inputs. The dependency digest
includes graph order, canonical identities, generations, exact source digests,
and processed token digests. A dependency that changes the active flag state
therefore invalidates an otherwise unchanged dependant's parsed row without
invalidating unrelated graphs. A missing source, token-stream, or dependency
digest forces a miss. Dirty lexical overlays also require an exact
byte-for-byte source match.

Executable entry validation, library-export selection and test-dispatch
synthesis run after parsing, so their policies do not partition lexical or
parsed cache rows. Opening an executable root and an imported source fragment
can reuse the same unchanged library syntax. Semantic reuse identities still
include these policies, and each analysis applies its own program request.

The cache uses one process-local, thread-safe least-recently-used policy across
lexical, parsed and application rows. The application generation counts as
one row charged for its context, keys and answer vectors. Each semantic
attempt gets a ticket and reads a compatible generation. Only the latest
attempt can publish, after clean verified MIR with no suppressed diagnostics
or observed cancellation. An error leaves the preceding answers available.
Explicit invalidation drops the generation and invalidates outstanding
tickets. The default limits are 256 rows and 64 MiB of
conservatively estimated storage. Coordinators advance only changed source
generations; older rows become unreachable and are reclaimed by normal
eviction. This keeps invalidation explicit without allowing a protocol thread
to synchronously destroy a large cached tree. Source loading still rebuilds
the dependency graph and resolves every import directive for every
snapshot, so the cache cannot bypass path, overlay, visibility, or active-branch
authority.

A lexical row whose unit has no configuration directive, dependency-selected
macro input, lexical diagnostic or token-level loading diagnostic also carries that unit's processed form, which
replaces its raw tokens. No incoming flag set can change such a unit's selected
syntax. The processed form holds:

- the post-directive token stream, shared and immutable;
- its syntax digest and module declaration;
- each import directive's own tokens plus one token of lookahead,
  which is all directive resolution reads, and its brace depth.

Loading the unit again in a later snapshot re-resolves those directives in
source order. Their dependency edges and diagnostics, such as an unknown module,
are re-established. The unit's tokens are not copied or rescanned. Without this
form, every edit copied and rescanned the token stream of every loaded unit,
roughly 1.5 million tokens for `import std;`. Units with configuration
directives keep the full processing path.

`SourceGraph::compilationOrder()` supplies the current dependency-first parsing
and combined-AST assembly order. It is not runtime program-initialization
authority. `SourceGraph` separately retains configured prelude roots in their
exact input order; `clear()`, copying a loaded snapshot, and
`Frontend::analyzeLoaded` preserve or reset that vector together with the
entry, units, and dependency edges. Invalid or stale root identities fail
closed rather than silently changing order.

Semantics consumes those facts to build the separate immutable
`ProgramInitializationPlan`: ordered prelude roots precede the entry walk,
explicit import edges are followed in lexical dependency-first order with
first-visit deduplication, and only declarations in selected compile-time
branches are admitted in source order. Source-unit IDs, loader worklist order,
`compilationOrder()`, and the combined declaration vector are therefore not
execution authority.

## Lexer

Each scan owns one immutable source name shared by its tokens. Parsed syntax
and cached tokens can outlive the lexer. Source comparisons use the name’s
text, so independent scans of the same file agree.

Token identity, source spelling, and small `constexpr` classifications live in
`include/gti/token.h`; the keyword table is defined once in
`src/compiler/token.cpp`. `Lexer` declarations live in `include/gti/lexer.h`;
scanning implementation is compiled in `src/compiler/lexer.cpp`. Tokens retain
source identity, one-based line, and
UTF-8 byte offset. Fixed-width integer aliases normalize to shared token kinds,
and reserved `__gti_` identifiers are rejected here. Every C++20/C++23 core
keyword that has no GTI meaning is classified as `CPP_RESERVED`; `delete` has
a dedicated token because the parser accepts it only in special-member policy.
Identifier uses of either form receive `GTI-P0002` before semantic analysis or
native C++ emission. `sizeof` and `alignof` have dedicated reserved token kinds
and are classified as word operators, not ordinary identifiers or declaration
keywords. Source loading validates module import components independently
from ordinary declaration identifiers.

`async` is the one path-segment keyword (`isPathSegmentKeyword`): the lexer
emits it as `IDENTIFIER` after `IDENTIFIER ::`, as an import component after
the first, and as a module-header component, judging only the tokens it has
already emitted ([rule](../language/lexical-and-syntax.md#23-tokens-and-identifiers)).
Because the lexer decides, the parser, the source loader's import and header
scans, the formatter and the LSP's semantic tokens see one classification and
need no contextual-keyword cases. `isModuleName` accepts `async` in any
component of an owner-local module name; an import alias stays strict.

Decimal scanning retains an exact GTI-owned `BinaryFloat`: unsuffixed
spellings select binary32 and `d`/`D` selects binary64. The compiled lexer
passes the original decimal digits directly to the private `APFloat`
implementation; it never converts through host `double`.

The lexer discards ordinary `//` line comments and non-nesting `/* ... */`
block comments while preserving following token offsets and line numbers. A
contiguous `///` block is instead normalized as Markdown leading trivia on the
next declaration token; the parser transfers it to the declaration and
semantics attaches it to the exact tooling symbol. An unterminated block
comment produces `GTI-L0011` at its opening delimiter and stops later phases
without parser cascades. The formatter and lexical editor highlighting still
scan written comment ranges separately.

Numeric literals are scanned as one token with their `_` digit separators and
any identifier-like suffix; the lexer validates separator placement and the
suffix, strips separators before decoding, and records the written suffix on
`Token::numericSuffix`. Integer suffixes leave the decoded magnitude on the
token; semantic analysis, not the lexer, gives a suffixed literal its type and
range-checks the signed value, because `-128i8` is valid while `128i8` alone is
not. `f32`/`f64` select the token's `BinaryFloat` format directly. Raw string
literals (`R"d(...)d"`) become ordinary `STRING_LITERAL` tokens whose value is
the verbatim body. `scanRawStringLiteral` is the single extent rule shared by
the lexer, the formatter's scanner and the LSP comment classifier, so a `"`,
`//` or `/*` inside a raw string never ends it early in any tool; a malformed
opening recovers through its intended closing sequence instead of cascading.
The Tree-sitter grammar recognizes the same token through its external scanner
(`tree-sitter-gti/src/scanner.c`), the grammar's only one.

## Parser And AST

`FunctionDecl::unsafeKeyword()` retains the written `unsafe` declaration
modifier separately from contract attributes. The parser admits it on GTI free
functions and ordinary non-polymorphic instance/static methods, in
`unsafe static constexpr` order before the return type. `MemberRequirement`
separately retains an optional unsafe keyword before its compound signature;
semantics propagates that effect through structural requirement facts.
The parser rejects the obsolete `[[unsafe]]` spelling with a
spelling-only migration diagnostic while retaining a recovered declaration
for tooling. Neither syntax form grants implicit permission to the body;
semantics owns the caller contract and each lexical unsafe operation.

A grouped using declaration (`using ui::{Button, Card};`) expands into one
ordinary `UsingDecl` per member in the enclosing statement list. The nodes
share the full declaration extent and retain separate member tokens for
diagnostics and navigation. The braces introduce no lexical scope. Before
expansion, the parser and procedural prefix scanner apply the same 1 MiB
budget for repeated prefixes. Each member after the first costs the prefix
spelling including the trailing `::`, plus 128 bytes per prefix segment.
Splitting a large selection into smaller declarations avoids this limit.

Qualified namespace declarations (`namespace outer::inner { ... }`) expand
directly into the same nested `NamespaceDecl` nodes as explicit blocks. Each
component retains its original name token and a declaration extent ending at
the shared closing brace; the outer extent also includes `namespace`. Every
component consumes the existing nesting-depth budget, so shorthand cannot
bypass the parser's bounded recursion contract. Semantics, export visibility,
HIR/MIR, and tooling therefore use ordinary nested-namespace facts, without a
second namespace representation or backend interpretation of source spelling.

`Parser` in `include/gti/parser.h` owns grammar, precedence, AST construction,
recovery, and synchronization through a narrow facade. Its algorithms and
request-local parser state are compiled once in `src/compiler/parser.cpp`;
consumers depend only on the facade, AST, token, and diagnostic contracts.
`include/gti/ast.h` owns syntax node and visitor contracts.
AST children own their subtrees. Top-level and nested statement handles use
shared ownership so an exactly compatible cache row and one or more immutable
frontend snapshots can retain the same parsed tree; expression children remain
uniquely owned inside that tree. Syntax nodes preserve written forms and source
tokens; they do not own resolved types or selected declarations, and compiler
passes treat cached trees as immutable.

Every final expression and statement node exposes one closed `ExprKind` or
`StmtKind` tag in addition to the visitor interface. `exprAs<T>`/`stmtAs<T>`
check that tag before a static cast. This avoids repeated RTTI name comparisons
in semantic and HIR classification while leaving syntax authority and visitor
exhaustiveness unchanged.

`LayoutQuery` preserves the written operator token and one parenthesized
`TypeRef`. The parser does not accept an expression operand, an unparenthesized
form, or a layout query directly inside the deliberately smaller array-extent
grammar. Supported layout categories and the resulting constant belong to
semantics, not this syntax node.

Function optimization annotations `[[inline]]`, `[[noinline]]` and `[[cold]]`
reuse the function-attribute AST list. The parser accepts the otherwise reserved
`inline` token only as an annotation name, and rejects attribute arguments.
Constructors and destructors retain the same attribute list, including when a
constructor also has an `implicit`, `unsafe` or constant-evaluation modifier.
Semantics validates eligible source-defined function/method/lifecycle declarations,
duplicates and conflicting requests, then publishes `FunctionCodegenAttributes`
independently of return-flow, ownership and ABI contracts. Concrete HIR and MIR
instances preserve that record; the LLVM backend consumes verified policy.
Defaulted and deleted lifecycle declarations cannot carry optimization policy.

Class-declaration attributes are retained as written syntax before the class
kind. The bounded native-record form is `[[c_abi]] struct`; the parser records
the attribute and kind but does not decide whether the body is a valid passive
C record or compute its layout. `ClassDecl` also records whether the declaration
used the bodyless `struct Name;` form. Semantics admits that syntax only with
`[[c_opaque]]`; the parser keeps it recoverable so an ordinary or malformed
forward declaration receives one source diagnostic rather than a brace
cascade.

`ClassDecl` also distinguishes an ordinary generic declaration from an exact
qualified specialization. The latter retains one complete target `TypeRef`,
including the written namespace path and concrete arguments, while its name
token remains the final primary-name segment for diagnostics and tooling.
The parser recognizes this form only through a qualified target such as
`class std::hash<Widget> { ... };`; canonical argument identity, primary
lookup, package coherence, and selection belong to semantics.

A function's result type can use a lifetime declared after the function name.
For a possible function declaration the parser keeps each generic argument
list in its original order until the declarator introduces its binders.
It then separates lifetimes from type and value arguments once per list,
including nested types and qualified owners. For example, the first slot of
`Pair<a, static> get<lifetime a>()` belongs to `a`. Generated tokens can share
a source span, so their positions alone cannot recover this order.

The parser also records `union` as a distinct `ClassKind` while reusing the
recoverable class-member tree; semantic analysis owns the narrower passive
shape. `EnumeratorDecl` retains an optional ordered `Parameter` payload. The
AST does not infer a tag representation, validate payload storage, or decide
whether a switch pattern is exhaustive.

`MutableFieldGroupDecl` preserves a class/struct member written as
`mut { ... }`, including its braces and conditional/configuration children.
The parser restricts its contents to direct non-static field declarations and
records each child `VariableDecl` with effective mutable semantics. The group
itself has no symbol identity. Semantics flattens its active children in the
surrounding access context before HIR, while the retained node remains
available to formatting and source tooling.

`StaticAssertDecl` preserves the keyword, delimiters, condition, optional
message separator and string token, semicolon, and complete source extent. It
is admitted as a declaration at namespace, complete class-like, and block
scope, while the parser excludes parameter lists, initializer lists, concept
requirements, `extern "C"`, and mutable field groups. The node introduces no
symbol; exact typing, constant evaluation, and generic deferral belong to
semantics.

`ConceptDecl` retains every written type parameter and a precedence-resolved
constraint-expression tree over its concept applications. `FunctionDecl` and
`ConstructorDecl` optionally retain the same tree in a `RequiresClause`
together with the `requires` token. `&&`/`and` binds more tightly than
`||`/`or`, and parentheses change the tree shape. Concept applications retain
`TypeRef` arguments so semantics can distinguish visible generic parameters
from closed exact types. The parser owns only this bounded Boolean grammar;
concept identity, arity, argument closure, common-fact derivation, and call
viability belong to semantic analysis.

`ArrayInitializer` is reused for fixed-array declarations and for braces in a
call argument list. The parser records only the written elements; it does not
invent an element type, an extent type, or an initializer-list object.
`ConstructorDecl` retains constructor-local generic parameters after the
constructor name and its optional trailing requirements before an initializer
list. Semantics owns their nested scope, exact inference, constraint
validation, and whether a constructor value parameter is inferable from one
fixed-array context.

`FunctionDecl` also retains one receiver mode. Non-static members are read-only
by default, use trailing `mut` for mutable access, or trailing `&&` for owned
consumption. Consuming ordinary methods and admitted operators are general
source facilities, not an `operator()`-only exception. The parser records that
mode rather than treating `&&` as a general reference type, rejects it on
free/static functions and with a conflicting `mut`, and leaves structural
eligibility and escape rules to semantics. Constructors retain their separate
special-member move-policy syntax.

`LambdaCapture` retains the capture target plus an owned initializer subtree.
A bare `[value]` capture uses a generated source-variable initializer so copy
and move forms share ordered lowering. The parser accepts the C++-familiar
`[target = expression]` shape for recovery, but semantics admits only the exact
`[target = std::move(local)]` owned form; arbitrary init-capture meaning is not
implemented in syntax handling.

`Parser::parse()` recovers at declaration/statement boundaries and retains later
valid declarations. `Frontend::analyze()` parses each source unit independently
in dependency order, appends declarations to the transitional `Program`, and
records each unit's declaration range. Syntax errors normally stop later
phases; `FrontendOptions::analyzeRecoveredProgram` lets the LSP semantically
analyze the safe recovered subset while keeping code generation disabled.
A recovered program stops after HIR: semantics reports nothing about recovered
nodes, so their bodies can be incomplete, and MIR runs only on a program that
parsed. If both the item parse and synchronization stop at the same initial
token, the collector consumes it before retrying.
Recovery nested inside a compile-time branch propagates an unconsumed
`#elif`, `#else`, or `#endif` boundary to the nearest conditional parser. A
continuation directive with no open conditional is instead advanced as invalid
input, so every synchronization loop either consumes input or unwinds to its
owning grammar production.

Completion-marker parsing may retain a variable declaration when its
initializer consumed the marker before the user wrote the trailing semicolon.
That exception is local to the dedicated completion snapshot: ordinary parsing
still requires the terminator, and a marker consumed by the declaration's type
or name does not suppress the syntax error after its initializer.

Recursive declaration, statement, type, compile-condition, assignment, call,
grouping, and unary parsing share a structural depth budget of 64. Crossing
that budget produces parser-owned `GTI-P0005` at the first token beyond the
limit and unwinds through ordinary recovery; it never relies on a process
signal or native stack exhaustion. The bound also protects downstream visitors
of recursively nested grammar.
Flat left-associative operator chains are parsed in a loop and can build deeper
expression trees without consuming that grammar-nesting budget. LSP frontend
workers have an explicit stack budget
large enough to reach this source-level limit even in unoptimized builds. The
diagnostic suggests splitting the source into shallower parts and has no fix-it
because no single rewrite preserves intent.

Expression analysis and transient-read collection check the native stack while
walking these operator trees. This preserves their evaluation order and borrow
facts without imposing a new expression-size limit.

Compile-time recursion is not bounded by written syntax. Nested
constant-evaluation calls (staged MIR and the compatibility interpreter),
nested staged constexpr analysis, macro expansion, and the HIR and MIR
lowering of expanded macro bodies recurse once per level up to the configured
[compile-time limits](../language/static-semantics.md#3112-implementation-limits).
Each of those recursion boundaries checks the remaining native stack
(`nativeStackNearlyExhausted` in `include/gti/support.h`). Below a 1 MiB
headroom (4 MiB in sanitized or unoptimized builds) the work continues on a
fresh 8 MiB (32 MiB) guard-paged stack segment of the same thread and returns
to the original stack when it completes. A small switch routine for x86-64 and
AArch64 moves only the stack pointer, so thread-local state, crash recovery,
time tracing and cancellation are unaffected, and exceptions thrown on a
segment propagate to the caller. Depth is therefore a language limit, never a
property of the host thread: one level of nested staging or macro expansion
measured 64 KiB of stack in an optimized arm64 build (160 KiB under
AddressSanitizer), so the default limits alone would need tens of MiB.
The `constant_evaluation_api` case of `gti_unit_tests` forces a switch at every boundary and
requires byte-identical MIR and diagnostics. The `semantic_expression_stack`
case also checks ordinary long operator chains and preserves MIR and borrow
diagnostics under forced segment switches.

## Frontend Result And Gates

`FrontendResult` owns, in lifetime order:

- `Program`;
- `SemanticModel`;
- `HirProgram` and `MirProgram`;
- `SourceGraph` and `SourceManager`;
- structured diagnostics and phase validity flags.

`canGenerateCode()` requires source loading, syntax, semantics, HIR, and MIR to
all be valid. Completion uses a dedicated byte-offset marker and returns after
semantic capture. Backends must never run merely because parsing succeeded.

`FrontendOptions::toolingOccurrences` selects whether semantic analysis
records the editor occurrence table. Compilation leaves it off; the LSP
leaves it on.

`FrontendOptions::stopAfter` selects the last phase the pipeline runs:
`Semantics`, `Hir`, or the default `Mir`. Completion returns after semantic
context capture. Ordinary editor snapshots request `Mir`, scoped to the open
file by `lowerEntryUnitOnly`, so concrete generic instance reanalysis and
MIR's body-local borrow and lifetime checking publish the same source-level
diagnostics as `gti check`; the LSP reads none of HIR, failure metadata or MIR
and releases them after taking their diagnostics (see
[lsp.md](lsp.md)). Skipped phases keep their validity flags false, so code
generation stays disabled. The
semantic model is moved out of the analyzer once its last reader (HIR instance
reanalysis) has finished rather than deep-copied.

### Checking incremental function predictions

The [RFC 0017](https://github.com/lang-gti-official/rfcs/pull/18) stage 3
probe in [frontend_shadow.h](../../include/gti/frontend_shadow.h) compares two
in-process revisions. It is an explicit compiler library experiment. Normal
builds and the language server pay no comparison cost. Each revision runs the
frontend through verified MIR with fresh state. The probe only predicts
reuse of caller-visible application facts and direct HIR demands. It cannot
provide diagnostics, locations, executable bodies or verification receipts.

The supported scope is a closed file of uniquely named top-level `int`
functions with explicit `int` parameters and a single return expression.
Admission uses a token allowlist followed by ordinary parsing, semantic
checking, HIR discovery and MIR verification. Overloads, imports, defaults,
directives, generics, methods, dispatch and compile-time code are outside
the experiment. Any diagnostic, missing definition or unavailable identity
or contract prevents recording a revision.

| Read | Evidence required |
| --- | --- |
| Compilation environment | Same in-process compiler, host defaults, absolute normalized entry path and profile. Build requires an entry and definitions. Editor requests entry-unit lowering and reachable trusted bodies. Neither profile supplies external inputs or prior caches. |
| Lookup, visibility, declaration order and signature | Exact ordered bytes around every parser-identified body using the unit scheduler's eligibility and range checks. Any difference invalidates the file. The unique name within this outline selects a declaration before lowering. Each must map one-to-one to a distinct persistent instance identity after discovery. |
| Body, parameters, literals and built-in arithmetic | Exact bytes including braces. All local names are parameters. The restricted input has no program storage declarations, implicit cleanup or observable source locations. |
| Concrete calls | Every static HIR call target in value order, including duplicates. The outline fixes the candidate set. A changed body contributes fresh edges. Pending cycles and their dependents receive no predictions of reuse. |
| Callee effects | Compare the entire verified application summary, including the driver fact comparison, failure, contract, storage and retention. The entry has no callers. A changed body can stop invalidation at a matching summary. |

The scheduler visits callees first. A predicted hit contributes the old
answer to callers. Only misses supply fresh results during prediction.
A second traversal uses the fresh graph and actual summaries throughout,
checking the decisions, replayed demands and predicted outputs. The
[unit test](../../tests/unit/frontend_shadow.cpp) also injects wrong answers
and edges to check that the comparison reports discrepancies.

## Boundaries

- Change source dependency behavior in `SourceLoader`/`SourceGraph`, not the parser or
  emitter.
- Change grammar and recovery in `Parser`/AST, not semantic lookup.
- Preserve source-unit identity and half-open byte spans for downstream
  diagnostics and tooling.
- Resolve source-ordered flag references in `SourceLoader`, parse every branch,
  and keep target comparison and boolean selection in semantics.
- Add each new AST node to every applicable visitor, HIR path, formatter,
  Tree-sitter grammar, and tooling surface rather than leaving a silent default.

The accepted syntax is summarized by
[`docs/language/grammar.ebnf`](../language/grammar.ebnf). Source-unit rationale
is recorded in [ADR 002](../decisions/002-source-units-and-includes.md).
