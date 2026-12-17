# Processes And Environment

Status: Implemented bounded POSIX process execution and read-only environment access.

`std.process` provides synchronous child-process execution through exact
argument vectors. It exists for programs such as command-line clients that
need to invoke an editor, pager, or another tool without importing shell
parsing into GTI.

## Environment Observation

`std.environment` (or `import std.environment;`) provides
`std::environment::get(std::string_view name)`, returning
`expected<std::optional<std::string>, std::environment::errc>`:

- A missing variable is a successful empty optional.
- A present variable is an engaged optional holding an independent owned
  string, including when the value is empty.
- An empty name, `=` anywhere in a name, or an embedded NUL returns
  `errc::invalid_name`. No prefix lookup, shell expansion, or assignment occurs.
- Failure to allocate the native name/snapshot returns `errc::out_of_memory`.
  Allocating the ordinary GTI result string follows GTI's normal allocation
  failure contract instead; the temporary snapshot participates in ordinary
  cleanup, with allocation exhaustion retaining its abort policy.

```gti
import std.environment;
import std.string;

int main() {
  auto lookup = std::environment::get("APP_PROFILE");
  if (!lookup) { return 1; }
  auto profile = std::move(lookup).expect("checked lookup");
  if (profile) { std::println(profile.value().view()); }
  return 0;
}
```

Names are case-sensitive native POSIX bytes, not restricted to shell identifier
syntax. Values preserve native bytes without UTF-8 validation or replacement.
The owned result survives later lookups and subsequent environment changes;
any view made from it retains the ordinary checked string-owner lifetime.
Lookups observe the current environment, not a cached startup copy. Reading
configuration does not make its value trustworthy or suitable for shell use.

Safe GTI can query concurrently: this API never changes the environment.
Unsafe/native code that changes the process-wide environment (`setenv`,
`unsetenv`, `putenv`, or direct `environ` edits) must exclude concurrent
environment access, including foreign readers, and preserve all host validity
requirements. Returning an owned copy does not make a racing native mutation
safe. This slice intentionally provides no setter, enumeration, or child-local
override. Windows imports are rejected until their native encoding/lookup
contract is implemented; the private ABI also reports `unsupported` there.
Unknown targets are rejected by the compiler's target model, with an additional
defensive source-unit guard.

The runtime's versioned `gti_rt_environment_get_v1` copies a present value into
one immutable native snapshot. A source-defined temporary owner releases it
after copying into the public string. An owner-witnessed view covers only that
copy operation; neither libc storage nor the private handle escapes. Snapshot
metadata and bytes share one allocation; the GTI string reserves the exact
required capacity. Missing lookups allocate no snapshot or result string.
`examples/140-environment-configuration.gti` demonstrates absent, empty and
configured values without printing credentials.

## Command Construction

`std::process::command(executable)` owns the executable spelling and every
argument added with `arg(value)`. The executable shall be nonempty, and neither
it nor an argument may contain an embedded zero byte. Empty argument values are
valid and remain distinct argv elements.

`valid()` reports whether construction has retained a valid argv, and
`argument_count()` includes the executable. Once an invalid element is added,
the command remains invalid and `run()` returns
`std::process::errc::invalid_argument` without creating a child.

GTI performs no shell splitting, interpolation, expansion, quoting, globbing,
or redirection. Shell behavior is available only when the program explicitly
runs a shell executable and supplies that shell's arguments.

## Execution And Inheritance

`command::run()` creates one child, waits synchronously for termination, and
returns `expected<std::process::exit_status, std::process::errc>`. A command may
be run more than once. The current slice inherits the caller's:

- environment;
- working directory; and
- stdin, stdout, and stderr handles.

`run()` retains this inherited-stream behavior. `output()` is the separate
bounded capture operation below. Their awaitable twins,
`std::async::process::run` and `output` in `std.async.process`, run the same
operations on a worker thread ([async](async.md#10-blocking-work-processes-and-http)).
Asynchronous child ownership, pipelines, arbitrary redirection and environment
overrides remain future capabilities.

## Bounded Captured Execution

`command::output(options)` returns `expected<std::process::output, errc>`;
`output()` uses default options. `output_options` owns an optional
`working_directory` string (empty inherits the parent cwd), `timeout_ms`
(default 5000, valid 1–86400000) and a combined stdout/stderr `output_limit`
(default 1048576, valid 1–67108864 bytes). Invalid options fail before spawning.
The environment is inherited, stdin is `/dev/null`, and only the child's cwd
changes. Argument vectors remain exact; there is no implicit shell.

The output owner provides borrowed `stdout_text()` and `stderr_text()` views
preserving embedded NUL bytes, `status()` for the actual exit/signal state,
and separate `timed_out()` / `output_limited()` flags. `success()` requires
ordinary zero exit and neither limit flag. Spawn/exec/capture failures use the
Expected error channel; a limit outcome is a completed, unsuccessful result.
On output overflow only a prefix up to the combined limit is retained; timeout
retains bytes captured so far. When both streams write, allocation of that
combined prefix between streams is intentionally not deterministic.

The POSIX runtime polls both pipes fairly while checking a monotonic deadline,
kills and reaps the child group on timeout/overflow, and kills remaining group
descendants on normal leader termination. The leader is observed with
`waitid(WNOWAIT)` until cleanup reserves its PID; lost child ownership fails
without signalling a potentially reused PID. The caller must not independently
reap these children or configure SIGCHLD auto-reaping. A descendant that
explicitly detaches into another session/group lies outside this boundary.
This is bounded execution, not an operating-system sandbox.

## Replacing The Current Process

`command::exec()` invokes POSIX `execv` using the executable's exact path.
Unlike `run()` (which uses PATH lookup), it never searches `PATH`. A relative
path is resolved against the current working directory. The executable spelling
is also `argv[0]`; each `arg()` supplies one following element, including empty
arguments. No shell parsing or executable fallback occurs.

On success the current process image is replaced, retaining its process ID,
environment, working directory and POSIX-inherited descriptors (descriptors
marked close-on-exec close). It never returns, does not run GTI destructors,
and does not flush user-space stream buffers. Flush buffered output explicitly
before calling when needed. Other POSIX exec inheritance/reset rules apply.
Argument preparation allocates, so this safe wrapper is not async-signal-safe;
use an appropriately prepared raw libc call where that guarantee is needed.

On failure it returns `std::process::exec_error`, whose `code()` is a portable
`errc` and `native_code()` is the immediately captured POSIX errno. Source
validation failures return `invalid_argument` and native code zero; native
execution failures return `execute_failed` (including native allocation failure
with `ENOMEM`). The command remains intact and can be inspected or retried.
There is no success value, and the method is not `noreturn` because failure
returns. The operation is POSIX-only, like the rest of this module.

```gti
import std.process;
int main() {
  mut std::process::command command{"/bin/echo"};
  command.arg("one argument containing spaces");
  auto failure = command.exec();
  // Reached only if the process image could not be replaced.
  return failure.native_code() == 0 ? 1 : 2;
}
```

The source owns and validates the argument bytes. The native boundary builds
one pointer table borrowing those bytes, invokes `execv`, and captures errno
before cleanup. It does not duplicate the strings, fork, or wait. The raw
`libc.unistd` package already exposes `execv`, `execvp`, and `execve` for unsafe
callers requiring direct argv/environment control.

## Termination Status

A successful `run()` means that GTI obtained a child termination status; it
does not mean that the child exited successfully.

`exit_status::exited()` distinguishes an ordinary exit from signal
termination. For an ordinary exit, `exit_code()` returns the exact host exit
code and `terminating_signal()` returns zero. For signal termination,
`signaled()` is true, `terminating_signal()` returns the host signal number,
and `exit_code()` returns `-1`. `success()` is true only for ordinary exit with
code zero.

The public API does not collapse signal termination into the shell convention
`128 + signal`, because that would lose the distinction between an ordinary
exit code and a signal.

## Recoverable Errors

`std::process::errc` has the following stable categories:

| Value | Meaning |
| --- | --- |
| `invalid_argument` | argv is empty, unterminated internally, has an empty executable, or contains an embedded zero |
| `unsupported` | the selected runtime has no implementation of this process family |
| `spawn_failed` | host resources or process creation failed before execution |
| `execute_failed` | the child could not execute the requested program |
| `wait_failed` | GTI could not obtain a coherent termination status |
| `cancelled` | the wait was stopped by a cancellation request; the child was killed and reaped |

`cancelled` occurs only on a thread that runs an `std::async::blocking`
operation whose awaiting task was asked to cancel: there the runtime watches
the job's stop descriptor while it waits, kills the child (`run`) or its
process group (`output`) and reaps it. Elsewhere no wait is interrupted.

An `execute_failed` result is distinct from a child that successfully starts
and exits with code 127. Native `errno`-style values remain private runtime
detail and are not a stable portable public enum.

Infallible allocation needed to own command text aborts on exhaustion without
cleanup rather than returning `process::errc`; size overflow retains the
contained defined-failure contract.

## Runtime Boundary

The source-defined wrapper serializes argv as counted NUL-delimited bytes and
calls `gti_rt_process_run_v1` for inherited execution. Captured execution uses
`gti_rt_process_output_v1` and private size/read/destroy result operations;
ordinary GTI ownership releases the native capture after copying its bounded
bytes into source strings. The runtime retains no caller storage. On POSIX
it uses an exec-error pipe with close-on-exec so the parent can distinguish
failure to execute from an ordinary child exit status. The older
`gti_rt_run_process_v1` build-program entry remains as a compatibility wrapper
with its historical normalized integer result.

The public class and enum types do not cross the runtime ABI, and the compiler
does not recognize their qualified names. Windows is rejected at import time
until a native implementation with exact UTF-16 argument quoting and handle
inheritance rules is delivered.
