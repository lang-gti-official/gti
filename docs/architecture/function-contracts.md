# Experimental function contracts (RFC 0023)

A library declares an attribute struct. Applications mark selected free
functions. At compile time a consumer requests the public contracts of
particular modules. No function bodies, function pointers or authority to
call those functions cross the boundary.

## Try the interface

Declare both modules in the package's `[modules]` table. Import `markers`
and `api` directly from the producer entry. The consumer imports the marker
and shared data types. Select targets as described in
[programs and targets](../language/programs-and-targets.md).

```gti
export module markers;
export namespace device {
  [[attribute]] struct channel {
    uint64_t number = 0;
    public: channel() = default;
  };
}
```

```gti
export module api;
import markers;

[[environment("hardware")]]
[[device::channel(7)]]
export float read_temperature() { return 20.0f32; }

export int helper() { return 0; }
```

With hardware and simulator presets, inspect the hardware contract and
check whether its public types can be represented in the simulator.

```sh
gti contracts --environment hardware --module api \
  --attribute markers:device::channel --consumer-environment simulator
```

To inspect a target directly, use `gti contracts board --module api
--attribute markers:device::channel` where `board` is the target name.
Target selection and repeatable `--feature` flags also work in projects
without environment annotations. The consumer option selects an independent
preset. Producer features do not implicitly apply to it.

The read-only project resolver uses the host and default project profile.
It honors dependency policies and existing lock data. Fetch dependencies
before querying. Inspection runs no package scripts and writes no build
products. The compiler checks interfaces in declaration-only mode. Use
`gti check` separately for complete body diagnostics.

## Selection and ownership

The `--attribute` value separates an imported module spelling from a
qualified type name with one colon. The resolved type determines the match.
Select more interfaces by repeating `--module`. Only direct exports owned
by the selected interfaces are candidates. Importing one module does not
enumerate its transitive imports. Multiple selections of one interface
produce one set of results. Unmarked helpers and inactive declarations
are absent. Distinct overloads keep their signatures.

[The C++ query API](../../include/gti/function_contracts.h) is the first
compile-time consumer interface. Call `discoverFunctionContracts` on a
successful producer frontend result. Treat its owned snapshot as immutable.
For a paired build, call `validateFunctionContracts` on a separately checked
consumer before accepting the snapshot. A failed check discards the whole
result. The consumer must be able to resolve compatible public types,
including the marker. A matching name alone is insufficient.

`functionContractsJson` presents the versioned snapshot for inspection.
The compiler does not read this listing back. The semantic key identifies
the selected contract data. Diagnostic origins are refreshed independently,
so a line insertion may move an origin without changing that key. Queries
compute from the current semantic model and do not maintain a second
persistent index. The editor uses compiler occurrences for navigation and
reports attribute type and source position with the function signature.

## Acceptance

Run `build/gti-test tests/project/contract_pairs`. The desktop/server
project discovers an async action and a client component. The independent
hardware/simulator project discovers channel 7 and a simulation fixture.
Each checks selection, metadata edits, formatting, native execution and
rejection of an ordinary call into the other environment.

These are compile-time contracts. A marker never creates an endpoint or
a substitute function. Checked declaration generation and tracked output
files remain separate proposals (RFCs 0024 and 0025).
