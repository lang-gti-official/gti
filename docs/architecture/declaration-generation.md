# Checked declaration generation

[RFC 0024](https://github.com/lang-gti-official/rfcs/pull/26) is experimental.
It builds on [function contracts](function-contracts.md) and the target
selection described in [programs and targets](../language/programs-and-targets.md).

A marker describes a contract. A project opts into a library that supplies
implementations. GTI owns selection, type identity and ordinary checking.
The library assigns meaning to the marker, parameter types and target roles.

## Register a library

The [sensor project](../../tests/project/declaration_pairs/device/app/gti.toml)
uses this registration. Both target roots import the marker and source
interfaces directly. The generator is a separate compile-time package.

```toml
[build-dependencies]
codegen = { path = "../codegen" }

[declaration-generators.bindings]
dependency = "codegen"
module = "codegen.generator"
function = "generate"
source-modules = ["sensors"]

[declaration-generators.bindings.roles]
hardware = "hardware"
simulator = "simulator"

[declaration-generators.bindings.markers]
"markers:device::channel" = { producers = ["hardware"], provide = ["simulator"] }
```

A role key names a target. Its value names a library role. Use an inline
table such as `board = { role = "hardware", environment = "board_preset" }`
when the peer needs a preset for optional features or policy. The preset
must select that target. The marker key pairs an import spelling with a
qualified attribute type. The compiler resolves that type in each plan.

Only registered modules and roles participate. For a local helper, map one
target, retain its role in `producers` and omit `provide`. Without registration
a declared attribute remains metadata. Ordinary environment restrictions
still apply. The library cannot enable an excluded original, acquire new
runtime dependencies or extend the selected policy.

## Write a generator

Export a procedural macro from the build dependency.

```gti
export #macro(proc) std::syntax::expr generate(std::syntax::tokens input)
```

The compiler collects public interfaces before invoking a generator once
per selected module and destination. Collection reads peer declarations
without running the peer build or handing the generator application bodies.
The input is an immutable token group. The outer braces contain two string
literals for the destination role and module followed by contract rows.
Each row is a brace group with these fields, counting its opening brace at 0.

| Index | Value |
| --- | --- |
| 1 | Batch-local integer index |
| 2–3 | Qualified name and checked signature strings |
| 4 | Boolean indicating a required provider |
| 5 | JSON string containing the checked contract |
| 6–8 | Short name string, async boolean and result type string |
| 9 | First integer marker argument as a decimal string, otherwise empty |
| 10 | Brace group of parameter groups, each with name and checked type strings |

Use `std::syntax::group` and advance by the group's token count. Treat names
as checked identifiers and validate data before embedding it in a template.
Batch indices are ephemeral. Use marker values or library-defined identities
for durable routing. The [action generator](../../tests/project/declaration_pairs/remote/codegen/src/generator.gti)
shows iteration, type validation and duplicate route rejection.

Construct an expression with `std::syntax` as for ordinary
[procedural macros](../language/execution.md). The result language is closed.

| Operation | Effect |
| --- | --- |
| `generation(...)` | One batch of operations. Empty is legal when no implementation is owed. |
| `add("export int extra() { return 1; }")` | Add one checked function. An exported helper is visible to importers. |
| `provide(0, "{ return 19; }")` | Supply exactly one body for input 0 under its original qualified name and signature. |
| `reject(0, "unsupported payload")` | Stop with a source diagnostic on that contract. |

A generator can also return a single operation. These expressions are
consumed only at the registered invocation. No runtime function named
`provide` or registry is required. The procedural evaluator applies its
normal limits and tracks package reads through `std.macro`.

## Checking and tools

GTI parses the templates as declarations in their destination module.
Imports, generated marker recursion, duplicate providers, conflicting
definitions, unresolved dependencies and missing promised bodies fail the
build. Only the selected implementation reaches normal body analysis.
The ordinary type, effect, ownership, lifetime, HIR, MIR and LLVM paths
apply. An invalid batch cannot produce an executable. Functions cannot
depend on resolving a generated declaration to determine an input signature.

A selected environment in the language server uses the same project plans.
Hover explains the generator and role. Definition navigates to the original
contract for a provider or to the generator for an added helper.
`gti/inspectMacroExpansion` on a call returns a read-only generated preview.
The editor continues to format only authored source. This feature adds
no grammar or Tree-sitter syntax. Generated files and durable inventories
are outside the declaration protocol.

## Run the paired examples

From an optimized GTI build at the repository root, run
`build/gti-test tests/project/declaration_pairs`. The harness works on
disposable copies. Run the additional provider rejection, registration
and peer isolation checks with
`ctest --test-dir build -R '^declaration_(operations|registration)$' --output-on-failure`.
For a single build from either fixture's `app/`
directory, run `gti build --environment desktop` or
`gti build --environment simulator` respectively.

### Desktop and service

[The application](../../tests/project/declaration_pairs/remote/app/src/actions.gti)
contains a service action and a desktop caller using `return await get_user(id)`.
The binding sends a bounded three-byte request over a pipe. The bytes are
ASCII digits for protocol version, route and payload. A separate service
process validates the version and range. The generated dispatcher checks
a server-owned authorization decision before calling the selected action.
The response contains status and data digits. Status 0 means success, 1
denial, 2 disconnected, 3 unknown route and 4 invalid frame. This is a
single-request test protocol with an explicit result type. The fixture
uses a launch option for policy and supplies no production authentication.

### Hardware and simulator

[The independent sensor library](../../tests/project/declaration_pairs/device/codegen/src/generator.gti)
uses channel 7. The hardware target calls the host test driver. The simulator
reads two digits at compile time from the generator package. Both targets
call the same `sample()`. The fixture tests the compilation boundary on
the host. Physical sensor validation, UI composition and deployment belong
to the larger end-to-end framework experiment.

## Profile and limitations

- `gti contracts` remains a read-only view of the selected input interfaces.
  It does not execute registered generators or enumerate the resulting
  helpers. Use the destination build and language server for that view.
- A provider needs a reproducible free-function signature. Use named,
  non-variadic parameters without default arguments. Keep the types used
  by the signature visible under the same names in each plan. The compiler
  checks the substituted signature and named type shapes after resolution.
  A framework can enforce a stricter transferable subset, as the action
  example does. It accepts an owned integer and returns an explicit Reply.
- Generated declarations are final in their round. Templates cannot add
  dependencies or carry generation attributes. Use fresh private helpers
  or explicit exports. Calls inside the function still use ordinary
  destination name lookup. A generator must avoid capturing local names
  when composing templates.
- Keep data in dedicated files. Generator file reads and embedded inputs
  exclude GTI sources. These rules constrain the compiler interface. They
  do not establish isolation between mutually untrusted project authors.
- Reuse keys include role and checked contract data. The driver also records
  the generator source closure and observed macro inputs. The target build
  cache can skip generation after input discovery. Changed target sources
  can still require rechecking even when the peer contract key is stable.
