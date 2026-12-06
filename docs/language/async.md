# Async Functions and Await

Status: Working draft of slices 1 and 2, and steps 3a to 3d of slice 3, of the draft
[RFC 0015](https://github.com/lang-gti-official/rfcs/pull/16). The RFC is not
an accepted design; this chapter records what the reference compiler
implements today and marks the RFC's other parts as future work.

An async function is a function whose body can pause at an `await` and
continue later, without a thread of its own. Calling one starts a **task**;
awaiting the task waits for its body to finish and takes its result. Tasks
run on one thread with a deterministic scheduler, which can also suspend a
task until a deadline (section 5). There is no I/O or cancellation yet.

## 1. Declaring an async function

`async` is a function declaration specifier written where `constexpr` would
be ([lexical syntax](lexical-and-syntax.md#23-tokens-and-identifiers)):

```gti
import std.async;

async int32_t answer(int32_t base) {
  await std::async::yield_now();
  return base + 1;
}
```

The declared result type is what the body returns. A call has the type
`std::task<T>`, where `T` is that declared type; `async void f()` returns
`std::task<void>`. Generic async functions are supported and instantiate like
other generic functions.

Slice 1 accepts namespace-scope functions only. These forms are rejected with
`GTI-S2131` ("not supported yet"): member functions, `main`, parameter packs,
macros and test functions, native linkage, and native callbacks. Constructors,
destructors, operators, conversions, async lambdas and repeated or
`constexpr`-combined `async` are syntax errors. The result type cannot be a
reference or hold borrowed state, a task included (`GTI-S2133`): the result
outlives the call.

An async function is called to start a task; it cannot be used as a function
value, function pointer or callable (`GTI-S2139`).

## 2. Tasks

`std::task<T>` is a prelude class. A task owns the running or finished body
of one call. It is move-only, cannot be copied, and cannot be transferred to
or shared with another thread.

**Eager start.** A call runs the body immediately, on the caller's thread,
until its first suspension or until it returns. A task that never suspends
has finished before the call returns.

**Every task must be consumed.** A task is consumed by awaiting it or by
passing it to `std::async::run`; moving it to another owner keeps it alive.
The compiler rejects:

- an expression statement that discards a task (`GTI-S2136`);
- a normal path that can reach the end of a task's scope, a `return`,
  `break` or `continue` while the task is still owned, including through an
  aggregate, payload, capture or container that owns it (`GTI-S2137`); the
  diagnostic points at the task's creation and names the exit;
- a `?` exit while a task is still owned (`GTI-S2138`). Waiting for such a
  task first requires cancellation, which slice 1 does not have.

## 3. Await

`await operand` is a prefix operator inside an async function body. Its
operand must satisfy the concept `std::awaitable`, which the standard module
`std.async` declares: a unit that writes `await` must import `std.async`,
whatever it awaits, or the `await` is rejected with `GTI-S2134` and a hint to
add the import. Only standard library units may declare conformance blocks for
the concept (`GTI-S2134`). The awaitable types are `std::task<T>`, whose
`await` produces `T`, `std::async::yield_awaitable` and
`std::async::sleep_awaitable`.

The protocol has three operations, all called by the compiler or the
scheduler, never written by programs: `await_suspend(T&, waker)` reports
whether the awaiting task must suspend and arranges its wake-up;
`await_resume(T, waker)` consumes the operand and produces the result;
`await_cancel(T&)` asks the awaited operation to end early. Cancellation is
not implemented yet (section 8), so every `await_cancel` does nothing.

`await` owns its operand. A temporary is consumed in place, and a named local
or by-value parameter is moved, so it is unavailable afterwards. Awaiting any
other place, such as a field or the referent of a reference, is `GTI-S2135`.
An `await` outside an async function, including in a lambda inside one, is
`GTI-S2132`.

Awaiting a finished task takes its result without suspending. Awaiting an
unfinished one suspends the awaiting body; when the awaited body returns, the
awaiting task is scheduled and resumes with the result.

**Results.** The result of `await` follows the rule for function call
results ([execution](execution.md#optional-api-results)): an expression
statement whose `await` produces a non-`void` value must use it or discard it
explicitly with `[[discard]] await operand;`, or it is rejected with
`GTI-S2009`. That covers a task's result and a sleep's `expected` alike. The
result is optional, so the bare statement is accepted, when the awaitable's
`await_resume` operation is declared `[[discardable]]`, or when the operand
is a call of an async function declared `[[discardable]]`, whose declared
result is what `await` produces. Discarding a result still waits for it and
destroys it at the semicolon. `?await operand;` uses the result, as `?f();`
does.

`await` has the precedence of the other prefix operators, so `?await f()`
applies `?` to the awaited result and propagates an error value out of the
awaiting async function:

```gti
async expected<int32_t, lookup_error> combined(int32_t key) {
  int32_t first = ?await lookup(1);
  int32_t second = ?await lookup(key);
  return first + second;
}
```

## 4. Running tasks: `std.async`

The scheduler is the standard module `std.async`, imported explicitly; it is
not part of the `std` aggregate. `async` is a keyword, but a later path
segment spelled `async` is an ordinary name
([tokens and identifiers](lexical-and-syntax.md#23-tokens-and-identifiers)),
so the module and its namespace `std::async` keep the RFC's spelling.

- `T std::async::run<T>(std::task<T> task)` drives tasks on the current
  thread until `task` finishes and returns its result. It is the bridge from
  synchronous code: start the outermost task and pass it to `run`.
- `std::async::yield_now()` returns a `yield_awaitable`; awaiting it
  suspends the caller and schedules it behind every task already scheduled.

Scheduling is first in, first out: tasks resume in the order they were
scheduled, so the same program always interleaves the same way. A build
whose program keeps an async function's body but does not import `std.async`
stops with `GTI-S2131`: every finishing task calls that module's completion
hook, which wakes its awaiter.

`std::async::run` panics when no task is runnable and no timer is pending
before `task` finishes, when it is called from inside a task that `run` is
already driving, and when it is called during failure cleanup (section 7).

## 5. Timers

`std.async` can suspend a task until a point on `std::chrono::steady_clock`,
the process's monotonic clock (`std.chrono` names the argument types):

- `std::async::sleep(duration)` takes any `std::chrono` duration and fixes
  its deadline when it is called, at the scheduler's current reading
  (`std::async::now()`) plus `duration`. A duration past the clock's range
  sleeps until the end of that range instead of failing.
- `std::async::sleep_until(deadline)` takes a `std::chrono::steady_time_point`.
- `std::async::now()` returns the scheduler's reading as a
  `std::chrono::steady_time_point`: the steady clock's, except under the
  virtual clock below. Compute `sleep_until` deadlines from it.

Both return a `std::async::sleep_awaitable`. Awaiting it suspends the task
until the deadline has passed and produces
`expected<void, std::async::wait_error>`. Every wait that can last a
caller-chosen time is fallible, so that cancellation can end it early with
`wait_error::cancelled`. Nothing produces that value yet: cancellation is
future work, and today a sleep always succeeds. A sleeping function is
therefore fallible or handles the result where it sleeps:

```gti
import std.async;
import std.chrono;

async expected<int32_t, std::async::wait_error> poll() {
  ?await std::async::sleep(std::chrono::milliseconds(10));
  return 1;
}
```

`?` converts `wait_error` into another error type through a declared
`std::from` conformance, as for any other error
([expected](expected.md)).

A sleep always suspends, even when its deadline has already passed or its
duration is zero or negative. The task is never resumed before its deadline.

**Scheduling.** `std::async::run` works in rounds. At the start of each
round it reads the clock, if any timer is pending, and schedules every task
whose deadline has passed, earliest deadline first; tasks with the same
deadline resume in the order they began sleeping. It then runs the tasks
that were scheduled at that point, in order. A task scheduled during a round,
by a yield, a finishing task or an expired timer, runs in a later round. So
a task whose deadline has passed waits at most one round however busy the
other tasks are, and a past deadline resumes after every task that was
already runnable. When no task is runnable, `run` blocks the thread until the
earliest deadline. With no timer pending, `run` reads no clock and behaves as
in section 4.

Wall-clock speed decides only in which round a deadline falls, never the
order among tasks that are runnable together. Programs that need a fixed
interleaving give the tasks involved one shared deadline, as
`sleep_until` allows.

If the steady clock cannot be read, `sleep`, `now` and `run` panic. The
timer queue belongs to the thread, like the run queue.

**Virtual clock.** `T std::async::run_with_virtual_clock<T>(std::task<T>
task)` drives tasks exactly as `run` does, but on a virtual clock instead of
the steady clock. The virtual reading starts at the steady clock's reading
when the call begins and changes only when no task is runnable: instead of
blocking the thread, `run_with_virtual_clock` moves the virtual clock straight
to the earliest deadline. The scheduler, `std::async::now()` and `sleep` read
the virtual clock, so every round depends only on the program: tests can
assert exact wake orders and exact elapsed virtual times, and hours of sleep
take no wall time.

```gti
import std.async;
import std.chrono;

async expected<int64_t, std::async::wait_error> nap() {
  await std::async::yield_now();
  auto start = std::async::now();
  ?await std::async::sleep(std::chrono::hours(2));
  return std::async::now().time_since_origin().count() -
         start.time_since_origin().count();  // exactly two hours
}

int main() {
  auto slept = std::async::run_with_virtual_clock(nap());
  return slept.has_value() && slept.value() == 7200000000000i64 ? 0 : 1;
}
```

The task argument starts before the call (section 2), so its code before its
first suspension still reads the steady clock; a test that measures from the
start awaits `yield_now()` first, as above. `std::chrono::steady_clock::now()`
always reads the real clock, inside a virtual run too, and after the call
returns `now()`, `sleep` and `run` use the steady clock again.
`run_with_virtual_clock` panics where `run` does, including when it is called
from inside a running task.

## 6. Borrowing

Each local of an async function lives in the task's frame, which does not
move while the task is suspended. References between locals therefore stay
valid across `await`, and a borrow may stay open across a suspension, such as
an argument that borrows a temporary in `use(make(), await next())`.

An async function may take reference parameters and by-value parameters that
hold borrowed state, any number of each. The task holds the loans of those
arguments until it is consumed, so the caller cannot use a borrowed owner in a
conflicting way while the task lives; such a use is the ordinary borrow error
`GTI-S2017`:

```gti
import std.async;

struct Buffer {
  mut int32_t size;
  void clear() mut { this.size = 0; }
};

async int32_t fill(mut Buffer& buffer) {
  await std::async::yield_now();
  buffer.size += 1;
  return buffer.size;
}

async int32_t caller() {
  mut Buffer buffer{.size = 0};
  auto pending = fill(buffer);
  // buffer.clear();  // GTI-S2017: the task still borrows buffer mutably
  int32_t size = await pending;
  buffer.clear();      // accepted: the task was consumed
  return size;
}
```

Each such argument keeps its own access in the task, except that the task's
first borrowing argument is held at the task's own access: exclusive when any
borrowing parameter's type grants exclusive access. A `std::task<T>` grants
exclusive access, so passing tasks to a function such as
`async int32_t both(std::task<int32_t> a, std::task<int32_t> b)` holds what
`a` borrows exclusively even when `a` only reads it, while `b` keeps its own
access: a caller may read what `b` reads, but not what `a` reads, until the
combined task is consumed. Two arguments that borrow one owner in conflicting
ways are rejected at the call (`GTI-S2017`).

## 7. Failure

A failure inside a task is contained there: the task's live locals are
cleaned up and the process terminates with the failure report, as for any
other failure ([execution](execution.md)). A failure in synchronous code runs
its ordinary cleanup and terminates.

Failure cleanup is the only code that destroys a task without consuming it.
The destroyed task's frame may still be scheduled, or be awaiting a task that
is, and it may borrow storage that the same cleanup destroys. Such a frame
must never run again, so `std::async::run` called during failure cleanup, for
example from a destructor, panics before any task resumes. That panic is a
second failure, reported as `GTI-R0014` with both records. The frame of a
task destroyed this way is not released: its memory is reclaimed when the
failing process ends: heap memory outlives a managed worker thread, so a
worker's failure, which re-raises when the worker is joined, does not reclaim
it.

## 8. Not yet supported

These parts of RFC 0015 are future work:

- async member functions, async `main`, async lambdas, and async functions
  with parameter packs;
- cancellation, task groups and the awaited `cancel()` (slice 3), which will
  also allow a `?` exit while a task is owned and make a sleep end early with
  `wait_error::cancelled`;
- async sockets, HTTP and processes (slices 4 and 5);
- multi-threaded scheduling, and sending tasks between threads;
- user-defined awaitable types;
- the C++ backend, which rejects async functions; they require the LLVM
  backend.
