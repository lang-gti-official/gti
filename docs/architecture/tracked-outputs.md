# Tracked generated build outputs

[Draft RFC 0025](https://github.com/lang-gti-official/rfcs/pull/27) adds an
optional data export step to an executable target on macOS and Linux. The
driver publishes a matching executable and data set. A library decides what
the files mean and whether two targets are compatible.

## Add an exporter

Keep manifest version 1. Register the encoder package as a direct build
dependency and list all of its outputs up front. For example, an application
with the [declaration generator](declaration-generation.md) named `bindings`
can add this block.

```toml
[outputs.inventory]
producer = "codegen.inventory.emit"
targets = ["desktop", "service"]
files = ["api.json", "ui/components.json"]
declaration-generator = "bindings"
```

Here `codegen` is the alias in `[build-dependencies]`, `inventory` is a
public module of that package and `emit` is an exported procedural macro.
Inspect the selected registrations with `gti build --plan-json`. The
[service encoder](../../tests/fixtures/tracked_outputs/remote.gti) and
[sensor encoder](../../tests/fixtures/tracked_outputs/device.gti) are
independent GTI implementations. [The test harness](../../tests/tracked_output_pairs.py)
adds each one to a disposable copy of the corresponding application.

Choose one source of records per producer.

- `declaration-generator` selects the checked producer-side contracts of
  that registration even on a target using generated replacements.
- `source-modules = ["sensors"]` together with
  `marker = "markers:device::channel"` queries the selected target directly.
- Omit these settings for a [plain data producer](../../benchmarks/outputs/emit.gti).
  It can still read tracked package data.

Existing projects need no changes. Native build scripts retain their own
approval and source checks. Keep native sources in the existing native
tables. An output cannot supply a source file, link operand or new import
to the current build. Migrate a standalone post-build script by moving its
encoding logic into a build dependency and its compatibility check into the
release process. Consume the published generation only after a successful build.

## Producer protocol

The driver loads the compile-time dependency separately. After semantic
checking it invokes an exported
`#macro(proc) std::syntax::expr emit(std::syntax::tokens input)`. The request
is an immutable brace group. Its fields, in order, are the target name,
environment and platform strings, a group of configuration flags, a group
of declared paths, a group of public function rows, a group of type shapes
and the profile string. Use `std::syntax::group` and advance by each group's
token count. All groups count their opening brace as index 0.

Each function row has the following positions.

| Index | Value |
| --- | --- |
| 1 | Local ordinal |
| 2–4 | Qualified name, signature and producer role |
| 5–6 | Checked function JSON and short name |
| 7–8 | Async boolean and result spelling |
| 9 | First integer marker argument as a decimal string, or empty |
| 10 | Parameter groups containing name and checked type |
| 11 | Marker package, module and name group |

Type rows contain package, module, type name and shape. Use library-defined
stable identifiers for compatibility. The ordinal only identifies a row
within this invocation.

Return parsed syntax for `file("channels.json", "...")` or
`outputs(file(...), file(...))`. Use `reject("reason")` to refuse generation.
Each declared path must occur exactly once. The driver copies the bytes.
Normal compile-time evaluation limits apply. RFC 0018 reads remain tracked.
Reading the active build tree and accessing application source via data
reads are prohibited. The evaluator cannot write products itself.

A target accepts up to 256 files, 4 MiB per file and 16 MiB in total.
Use relative ASCII paths of up to 240 bytes with at most 16 components
of 100 bytes each. Letters, digits, underscores, hyphens and dots are
permitted. Avoid trailing dots, device names, driver-reserved names,
file/directory conflicts and case variants. Paths cannot cross symlinks.
The publication record is limited to 2 MiB.

## Read a successful generation

`gti build --environment desktop --verbose` prints the plan key, cache
status, owners and relative names. The directory containing the conventional
executable is the lookup root. Use its physical path.

```sh
gti output "$root" "$plan" api.json > release-api.json
```

The command verifies the current generation and writes the requested bytes
to stdout. A missing or corrupt entry fails the lookup. For multiple files
and the executable together, call `readTrackedOutputPublication` once and
use its `executablePath(root)` and `generationDirectory(root) / "data"`.
Independent lookups can straddle a new publication. The conventional binary
path is a convenience alias and can be overwritten by another build.

The driver serializes writers per plan and stages complete generations in
`.gti-outputs/<plan>/`. Each link uses private input objects. The single
commit point is an atomic rename of the verified record to `current`. The
record identifies the plan, toolchain, producer source, public snapshot,
tracked inputs, file owners, lengths and SHA-256 digests. The generation
directory name is intentionally unique. Compare normalized product data
and identities across roots. Digests detect staleness and confer no trust.

The driver checks the complete record and bytes against an executable cache
receipt before restoring a hit. A miss reruns the checked producer. The first
build can discover new reads and require another build to populate the cache.
A failed link, producer, staging write or report write preserves the previous
record. The next writer removes abandoned staging for that plan. Successful
generations remain available to readers until the build directory is cleaned.
Clean only when no readers or builders need the old paths.

Build reports add `outputs` and `outputs_reused` to successful captures.
Verification compares names, owners, sizes and digests and leaves the
publication unchanged. Failures appear in the command diagnostics with their
cause. `build --all` reports each plan independently and emits its aggregate
success line only if all targets passed. `gti check` and LSP diagnostics
evaluate without publishing.

## Reproduce the checks

```sh
ctest --test-dir build -R '^(tracked_output_pairs|tracked_output_failures|output_publication|lsp_project_facts)$' --output-on-failure
python3 benchmarks/outputs/measure.py build/gti
```

The macOS benchmark compares one and 64 files with a separate Python copy
step. It measures wall time including that step, compiler peak RSS from
`time -l`, staged payload bytes, tracked edits, warm builds, two concurrent
builders and abandoned staging. Payload bytes include the executable only
for the tracked generation. They exclude filesystem metadata and the record.
Each trial starts in a new project directory with shared compiler caches.
