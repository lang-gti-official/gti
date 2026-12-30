# Async Functions and Await

Status: Current language contract for async functions, from
[RFC 0015](https://github.com/lang-gti-official/rfcs/pull/16), which the owner
accepted on 2026-12-09. This chapter records what the reference compiler
implements; each section names its remaining limits.

An async function is a function whose body can pause at an `await` and
continue later, without a thread of its own. Calling one starts a **task**;
awaiting the task waits for its body to finish and takes its result. Tasks
run on one thread with a deterministic scheduler, which can also suspend a
task until a deadline (section 5), ask a task to stop early (section 6), run
a set of tasks as a group (section 7), wait for two tasks at once
(section 8), suspend a task until a TCP socket is ready (section 9), and
wait for blocking work, child processes and HTTP requests on worker threads
(section 10). Programs that need more than one processor run tasks on several
threads, each with a scheduler of its own (section 14).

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

An async function may be a namespace-scope function, a static member or a
member function (section 11 describes what a member's task borrows). These
forms are rejected with `GTI-S2131` ("not supported yet"): a virtual or
consuming (`&&`) member, parameter packs, macros and test functions,
native linkage, and native callbacks. Constructors,
destructors, operators, conversions and repeated or
`constexpr`-combined `async` are syntax errors. The result may be a reference,
text (`std::string_view` or `c_string`) or a class that holds a borrow (section
11, "Results that borrow"), but it cannot be or hold a task, and an async
lambda's result cannot borrow yet (`GTI-S2133`). Nor can an async function or
lambda return a value that holds borrows only in its elements, such as
`std::vector<Guard>` whose `Guard` holds a reference (`GTI-S2133`). Awaiting
the task would not yet keep what those elements borrow.

Calling an async function starts a task. A namespace-scope one that is not
generic can also be used as a value, like other functions, such as a pool's
job: `workers.spawn(handle, std::move(connection))`. A call through the value
starts the task and borrows what a direct call would.

### The entry point

The entry point may be async:

```gti
import std.async;

async int main() {
  await std::async::yield_now();
  return 0;
}
```

It takes the parameters, and has the result type, that a synchronous `main`
may have. The program behaves as if a synchronous `main` passed the body's task
to `std::async::run` and returned its result, so the result is the exit status,
the body's locals and parameters are destroyed before the program ends, and a
failure in the body ends the program as section 13 describes. The unit that
declares it must import `std.async` (`GTI-S2134`). Use a synchronous `main` to
start on the virtual clock (section 5). As elsewhere, a call of `main` returns
a task, and a namespace or member function named `main` is an ordinary one.

### Async lambdas

`async` before the capture list makes a lambda async:

```gti
import std.async;

async int32_t both(int32_t base) {
  auto add = async [base](int32_t more) -> int32_t {
    await std::async::yield_now();
    return base + more;
  };
  auto first = add(1);
  auto second = add(2);
  return await first + await second;
}

async int main() { return await both(10) - 23; }
```

Its captures and parameters follow the ordinary lambda rules. Omitting
`-> T` infers the body result before wrapping it in a task. A call
starts a task, `std::task<T>`, as a call of an async function does, and
everything this chapter says of an async function's body holds for the
lambda's. A plain lambda inside an async function is still synchronous.

The captures of a named lambda stay in the closure, so a task of `f()` borrows
the closure, what the closure borrows, and every argument that borrows, as an
async member's task borrows its receiver (section 11). Any number of tasks may
share a closure that only reads; one that changes a capture (`[mut n]`,
`[mut &x]`) is held exclusively. While a task lives, the closure cannot be
moved, nor can what it borrows. The task cannot be returned from the function
that owns the closure (`GTI-S2017`), or join a task group (`GTI-S2140`).

A call that consumes the lambda, `std::move(f)()` or a call where the lambda is
written, starts a task that owns the closure instead. It borrows only what the
captures and arguments borrow, so a task of a lambda that owns all it captures
may be kept, returned or moved into a task group:

```gti
import std.async;

async int main() {
  mut std::async::task_group<int32_t> group{};
  for (mut int32_t n = 1; n <= 3; ++n) {
    group.spawn(async [n]() -> int32_t {
      await std::async::yield_now();
      return n;
    }());
  }
  mut int32_t sum = 0;
  while (true) {
    auto next = await group.next();
    if (!next) {
      break;
    }
    sum += next.value();
  }
  await group;
  return sum - 6;
}
```

A lambda that moves a capture out must be called this way (`GTI-S2046`). A task
kept from such a call takes at most three arguments, by value; otherwise await
it in the same expression or name the lambda first (`GTI-S2045`).
`std::async::call(f, arguments...)` does the same for any async callable.

A generic function may be given an async lambda or an async function, by value
or by reference, and may await or keep the tasks it starts:

```gti
import std.async;

async int32_t twice<F>(F& fn) {
  std::task<int32_t> first = fn(1);
  std::task<int32_t> second = fn(2);
  return await first + await second;
}

async int main() {
  int32_t base = 3;
  auto add = async [base](int32_t more) -> int32_t { return base + more; };
  return await twice(add) - 9;
}
```

As for a plain lambda, the result type comes from the context of the call, so
bind each result to a typed local. Each instance checks what its tasks borrow:
a function that is given the callable by reference can return its task, and one
that owns the callable cannot (`GTI-S2017`).

A type-erased callable holds an async lambda, an async function or anything
else whose call returns the signature's task:

```gti
import std.async;
import std.functional;
import std.vector;

using handler = std::function<std::task<int32_t>(int32_t)>;

async int32_t doubled(int32_t n) { return n * 2; }

// Through a read-only reference: indexing a `mut` vector holds it exclusively.
async int32_t both(std::vector<handler>& handlers) {
  auto first = handlers[0](4);
  auto second = handlers[1](4);
  return await first + await second;
}

async int main() {
  int32_t base = 3;
  mut std::vector<handler> handlers{};
  handlers.push_back(handler(doubled));
  handlers.push_back(handler(async [base](int32_t n) -> int32_t { return n + base; }));
  auto task = handlers[1](4);
  // handlers.clear();  // GTI-S2017: the task borrows its handler
  int32_t sum = await task;
  return sum + await both(handlers) - 22;
}
```

The signature does not say whether the target is a closure, so the task borrows
the object that holds the callable and every borrowing argument: until it is
consumed, the object cannot be moved, replaced or destroyed, and the task cannot
join a task group (`GTI-S2140`). `std::function`, `std::move_only_function` and
`std::transfer_function` work this way; a `mut` signature's task holds the
object exclusively. `std::thread` and `std::async::blocking` do not accept an
async lambda.

## 2. Tasks

`std::task<T>` is a prelude class. A task owns the running or finished body
of one call. It is move-only, cannot be copied, and cannot be transferred to
or shared with another thread.

**Eager start.** A call runs the body immediately, on the caller's thread,
until its first suspension or until it returns. A task that never suspends
has finished before the call returns.

**Frame placement.** A call's frame holds the body's state across its
suspensions. Where it lives follows a fixed rule, the same in every build
mode, so a program's allocation count does not depend on optimization:

- in an async function, a call that is awaited directly
  (`await fetch(id)`), or whose task a local holds that is only awaited or
  passed by `T&` reference, keeps the callee's frame inside the caller's own
  frame: no allocation. Frames of awaits that are never live at once share
  one place, so a loop that awaits a call each iteration reuses one;
- every other task's frame is one heap allocation, made at the call: a task
  moved anywhere else (into `std::async::cancel`, a combinator or a task
  group's `spawn`, returned or stored), a call that is part of a recursion
  (direct or mutual), and every task created in a synchronous function, such
  as the one passed to `std::async::run`.

A heap frame is released when its task is consumed.

**Every task must be consumed.** A task is consumed by awaiting it or by
passing it to `std::async::run`; moving it to another owner keeps it alive.
The compiler rejects:

- an expression statement that discards a task (`GTI-S2136`);
- a normal path that can reach the end of a task's scope, a `return`,
  `break` or `continue` while the task is still owned, including through an
  aggregate, payload, capture or container that owns it (`GTI-S2137`); the
  diagnostic points at the task's creation and names the exit;
- a `?` exit while a task is still owned that the exit cannot cancel and
  wait for (`GTI-S2138`). In an async function a `?` exit waits for the
  tasks its local bindings own (section 6); every other owned task must be
  cancelled and awaited before the `?`.

A consuming (`&&`) member takes ownership of its receiver exactly as a
by-value parameter takes its argument
([ownership](ownership-and-lifetimes.md)), so the caller's obligation ends
at the call and the member inherits it: every task its receiver's fields own
must be consumed, by moving it out of its field (`std::move(this.work)`) to
an owner that awaits it, before each normal return (`GTI-S2137`), and a `?`
in the member is `GTI-S2138` while one is still owned, because a member is
synchronous. Any other member called on a moved receiver
(`std::move(owner).peek()`) only uses it; the receiver is destroyed when that
call ends, so a task it still owns is `GTI-S2137` at the call:

```gti
import std.async;

async int32_t compute(int32_t value) {
  await std::async::yield_now();
  return value * 2;
}

class Job {
public:
  mut std::task<int32_t> work;
  Job(std::task<int32_t> work) : work(std::move(work)) {}
  int32_t finish() && { return std::async::run(std::move(this.work)); }
  // int32_t forget() && { return 0; }  // GTI-S2137: drops the running task
};

int main() {
  Job job{compute(3)};
  return std::move(job).finish() == 6 ? 0 : 1;
}
```

A destructor cannot move a field out (`GTI-S2018`), so a type with a
destructor never finishes its tasks itself: whoever destroys a value that may
still own a task is rejected as above. A lambda that captures a task owns it
through its captures; destroying the lambda while it may still own the task
is `GTI-S2137`. A lambda body cannot move a captured task out (`GTI-S2018`),
so calling a moved lambda (`std::move(f)()`) does not finish the task:
the lambda is destroyed when the call ends, which is `GTI-S2137` at the call.
Pass the task as an argument instead. Unlike Rust, which drops an unpolled future
silently, GTI never discards a running task.

## 3. Await

`await operand` is a prefix operator inside an async function body. Its
operand must satisfy the concept `std::awaitable`, which the standard module
`std.async` declares: a unit that writes `await` must import `std.async`,
whatever it awaits, or the `await` is rejected with `GTI-S2134` and a hint to
add the import. Only standard library units may declare conformance blocks for
the concept (`GTI-S2134`). The awaitable types are `std::task<T>`, whose
`await` produces `T`, `std::async::yield_awaitable`,
`std::async::sleep_awaitable`, `std::async::cancellation_query` (section 6),
and `std::async::task_group<T>` and its `next_awaitable<T>` (section 7).

The protocol has three operations, all called by the compiler or the
scheduler, never written by programs: `await_suspend(T&, waker)` reports
whether the awaiting task must suspend and arranges its wake-up;
`await_resume(T, waker)` consumes the operand and produces the result;
`await_cancel(T&)` asks the awaited operation to end early (section 6): for a
task it requests the task's cancellation; a yield, a sleep and a cancellation
query hold no state of their own, so theirs does nothing.

`await` owns its operand. A temporary is consumed in place, and a named local
or by-value parameter is moved, so it is unavailable afterwards. Awaiting any
other place, such as a field or the referent of a reference, is `GTI-S2135`.
An `await` outside an async function or async lambda, including in a plain
lambda inside one, is `GTI-S2132`.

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
import std.async;

enum class lookup_error { missing };

async expected<int32_t, lookup_error> lookup(int32_t key) {
  await std::async::yield_now();
  if (key < 0) {
    return unexpected(lookup_error::missing);
  }
  return key * 10;
}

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
  synchronous code: start the outermost task and pass it to `run`. An
  [async `main`](#the-entry-point) needs no call of it.
- `std::async::yield_now()` returns a `yield_awaitable`; awaiting it
  suspends the caller and schedules it behind every task already scheduled.

Scheduling is first in, first out: tasks resume in the order they were
scheduled, so the same program always interleaves the same way. A build
whose program keeps an async function's body but does not import `std.async`
stops with `GTI-S2131`: every finishing task calls that module's completion
hook, which wakes its awaiter.

`std::async::run` panics when no task is runnable and no timer or socket wait
is pending before `task` finishes, when it is called from inside a task that `run` is
already driving, and when it is called during failure cleanup (section 13).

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
`wait_error::cancelled` (section 6); otherwise a sleep succeeds. A sleeping
function is therefore fallible or handles the result where it sleeps:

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

A sleep suspends even when its deadline has already passed or its duration
is zero or negative. The task is never resumed before its deadline, unless
it is asked to cancel (section 6).

**Scheduling.** `std::async::run` works in rounds. At the start of each
round it reads the clock, if any timer is pending, and schedules the tasks
whose deadlines have passed, earliest deadline first; tasks with the same
deadline resume in the order they began sleeping. One round schedules at most
64 of them, or one for every 16 tasks already scheduled if that is more; the
rest keep their order and wait for the next rounds, where newly ready sockets
run between them. It then runs the tasks that were scheduled at that point, in
order. A task scheduled during a round, by a yield, a finishing task or an
expired timer, runs in a later round. So a task whose deadline has passed
waits one round for each batch ahead of it, however busy the other tasks are,
and a past deadline resumes after every task that was already runnable. When
no task is runnable, `run` blocks the thread until the earliest deadline. With
no timer pending, `run` reads no clock and behaves as in section 4.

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

## 6. Cancellation

Cancellation is a request, never a teardown: a cancelled task keeps running
and returns from its body as usual, and nothing is destroyed at an `await`.
The request makes the task's current wait, or its next one, end early with
that operation's `cancelled` error, which the task propagates with `?` or
handles.

- `std::task<T> std::async::cancel<T>(std::task<T> task)` requests and returns
  the same task, which must still be consumed. `await
  std::async::cancel(std::move(task))` produces the task's own result: the
  `cancelled` error that `?` carried out of it, a value it chose to return
  after handling the error, or the value of a task that had already finished.
  A request never removes a result. `cancel` is an ordinary synchronous
  function, so synchronous code can request and then `run` the task. The
  returned task keeps the loans of the original (section 11).
- The request is **sticky**: it stays set for the rest of the task. A task
  asleep wakes at once with `wait_error::cancelled`; a sleep started later
  fails at once, without suspending. A task awaiting another task passes the
  request on to it, and so on down the chain of awaits, to the sleep at the
  bottom; the tasks above stay suspended until the task they await returns.
- `yield_now()` ignores the request: a yield always completes promptly.
- `await std::async::cancellation_requested()` never suspends and produces
  whether the current task has been asked to cancel, for a computation that
  polls between steps instead of waiting on a cancellable operation.
- Requests are idempotent: a repeated request, or one on a finished task,
  changes nothing.

```gti
import std.async;
import std.chrono;

async expected<int32_t, std::async::wait_error> poll() {
  ?await std::async::sleep(std::chrono::hours(1));
  return 1;
}

async int32_t caller() {
  auto pending = poll();
  await std::async::yield_now();
  auto result = await std::async::cancel(std::move(pending));
  return result.has_value() ? 1 : 0;  // 0: the sleep ended with cancelled
}
```

The outcome depends only on the order of events: a sleep whose deadline had
already passed when the request arrived, and that is waiting to run, still
succeeds; the task's next sleep fails. A task cannot request its own
cancellation, because it does not own its task.

### Exiting with `?`

A `?` exit from an async function cancels and waits for every unfinished task
that a local binding or by-value parameter in scope definitely owns at the
`?`. After the operand fails and the residual is formed, the exit first
requests the cancellation of all those tasks, then awaits each one in turn,
latest declared first, and discards its result. Only then are the
function's locals destroyed and the residual delivered to the caller. A
task already awaited or moved away is not waited for; a task that has
already finished is consumed without suspending. A task that handles or
ignores its cancellation delays the exit until it returns.

```gti
import std.async;
import std.chrono;

async expected<int32_t, std::async::wait_error> poll() {
  ?await std::async::sleep(std::chrono::hours(1));
  return 1;
}

expected<int32_t, std::async::wait_error> validate(int32_t input) {
  if (input > 0) {
    return input;
  }
  return unexpected(std::async::wait_error::cancelled);
}

async expected<int32_t, std::async::wait_error> both(int32_t input) {
  auto first = poll();
  auto second = poll();
  int32_t checked = ?validate(input);  // on failure: cancel both, await
                                       // second, then first, then return
  return checked + (?await first) + (?await second);
}
```

`both(0)` returns its residual at once: both sleeps end early with
`cancelled`.

The exit waits only where it is certain what the function owns. These stay
`GTI-S2138`:

- a `?` in a synchronous function, which cannot wait;
- a binding that may have been moved on another path;
- a task owned through an aggregate, payload, capture or container;
- a task that the `?` expression itself is still using, such as an earlier
  argument of the same call.

A reference to a waited-for task that is still live across the `?` conflicts
with the exit's move of the task (`GTI-S2017`).

## 7. Task groups

`std::async::task_group<T>` runs any number of tasks of one result type
concurrently and hands their results to its owner as they finish:

```gti
import std.async;
import std.chrono;
import std.optional;

async int32_t after(int32_t value, int64_t ms) {
  [[discard]] await std::async::sleep(std::chrono::milliseconds(ms));
  return value;
}

async int32_t sum() {
  mut std::async::task_group<int32_t> group{};
  group.spawn(after(1, 30));
  group.spawn(after(2, 10));
  mut int32_t total = 0;
  while (true) {
    std::optional<int32_t> item = await group.next();  // 2, then 1
    if (!item.has_value()) {
      break;
    }
    total += item.value();
  }
  await std::move(group);
  return total;
}
```

- `spawn(task)` adds a task to the group. The task keeps running on the
  scheduler; the group owns it from then on.
- `next()` returns an awaitable that borrows the group mutably until it is
  awaited. Awaiting it produces the earliest finished member's result that
  has not been taken, as an `std::optional<T>`, without suspending when one
  is ready; an empty optional once no member is left; and otherwise suspends
  until a member finishes. Results arrive in completion order, which the
  scheduler fixes, so the order is deterministic.
- `size()` counts the members whose results have not been taken.
- `await group` (consuming the group) waits until every member has finished,
  destroys every result not taken, and frees the group. It is `void`.
- `std::async::all(group)` is an async function that waits for every member
  and returns their results, in completion order, as a `std::vector<T>`.
- `std::async::cancel(group)` asks every running member to cancel and
  returns the group. The request is sticky: a member spawned into the
  cancelled group later is asked at once. Members report the request
  through their results, which are never removed.

A group must finish like a task: discarding one returned by a call is
`GTI-S2136`, a normal path that may still own an unfinished group is
`GTI-S2137`, and a `?` exit in an async function asks a group that a local
owns to cancel and waits for all of its members, as for a task (section 6).
A request on a task that is waiting in `next()` or `await group` passes on to
every running member of that group. A group moves freely, between locals and
into aggregates, and cannot be copied; `next()` and `await group` work after
any move.

**Members borrow nothing.** `spawn` keeps its task beyond the call, past the
end of every loan the caller could check, so the task must not hold one. A
task whose call received a reference, or a value of a type that holds
borrowed state, is rejected with `GTI-S2140`, directly, through a local, or
in a generic instance whose type argument borrows. A member that only needs a
value read from borrowed storage receives the value. An async member's task
borrows its object, so to start a member from an object, let a synchronous
function read the object and return a task that borrows nothing
([section 11](#11-borrowing)). Await a borrowing task
directly instead of spawning it. The compiler checks this from the
argument's complete borrow dependency set and re-checks it on MIR loan
liveness. The rule is written on `spawn`'s parameter as
`[[unborrowed(task)]]`; the attribute is reserved to the standard library
(`GTI-S2099` elsewhere) until RFC 0004 decides how a declaration states that
an argument carries no borrow.

## 8. Combinators

`std.async` waits for two tasks at once with three async functions. Each
takes two tasks with non-`void` results (a `void` task is `GTI-S2029`; await
it directly or wrap it) and returns a task:

- `std::async::all(first, second)` waits for both and produces a
  `std::pair<A, B>` (`std.utility`) of their results, `first`'s first. It
  cancels nothing.
- `std::async::race(first, second)` produces the result of whichever
  finishes first as a `std::async::either<A, B>`, `first(value)` or
  `second(value)`. Before returning it asks the other task to cancel and waits
  for it, and destroys that task's result. The first to finish wins even when
  both had finished before `race` looked.
- `std::async::timeout(task, duration)` and `timeout_at(task, deadline)`
  produce a `std::async::timed<T>`: `finished(value)` when the task finished
  before the deadline, or `expired(value)` when the deadline passed first and
  the task was then asked to cancel and awaited. Either way the value is the
  task's own result, usually its `cancelled` error when it expired. The
  deadline is measured on the scheduler's clock (`std::async::now()`), so
  timeouts follow the virtual clock.

A request on a combinator's task reaches both of its tasks at once (a
timeout's sleeper included), and nested combinators pass it on further. For
more than two tasks, or any number of tasks of one result type, use a task
group (section 7).

```gti
import std.async;
import std.chrono;

async expected<int32_t, std::async::wait_error> fetch(int64_t ms, int32_t value) {
  ?await std::async::sleep(std::chrono::milliseconds(ms));
  return value;
}

async int32_t first_answer() {
  switch (await std::async::race(fetch(30, 1), fetch(10, 2))) {
  case std::async::either<expected<int32_t, std::async::wait_error>,
                          expected<int32_t, std::async::wait_error>>::first(value):
    return 1;
  case std::async::either<expected<int32_t, std::async::wait_error>,
                          expected<int32_t, std::async::wait_error>>::second(value):
    return 2;  // taken at 10 ms; fetch(30, 1) ended early with cancelled
  }
}

async int32_t bounded() {
  switch (await std::async::timeout(fetch(100, 3), std::chrono::milliseconds(20))) {
  case std::async::timed<expected<int32_t, std::async::wait_error>>::finished(value):
    return 0;
  case std::async::timed<expected<int32_t, std::async::wait_error>>::expired(value):
    return value.has_value() ? 1 : 2;  // 2: the task reported cancelled at 20 ms
  }
}

int main() {
  return std::async::run_with_virtual_clock(first_answer()) == 2 &&
                 std::async::run_with_virtual_clock(bounded()) == 2
             ? 0
             : 1;
}
```

Unlike group members, the tasks passed to a combinator may borrow: they are
ordinary by-value task parameters (section 11), so the combinator's task holds
both tasks' loans until it is consumed, and two tasks that borrow one owner in
conflicting ways are rejected at the call (`GTI-S2017`).

## 9. Sockets: `std.async.tcp`

The standard module `std.async.tcp` holds the async twins of
[`std.tcp`](tcp.md)'s stream and listener: `std::async::tcp::stream`,
`std::async::tcp::listener` and `std::async::tcp::incoming`. They share
`std::tcp::errc`, `std::tcp::socket_address` and `std::tcp::shutdown_mode`
with the blocking module, and are their own owner types: a blocking socket
and one whose waits suspend a task are different states, so a value converts
between the two by move, with `from_blocking` and `into_blocking`.

Every operation that would wait is an async member: its task suspends the
calling task, not the thread, until the socket is ready, and borrows only the
socket. A stream owns its buffers, as `std::tcp::buffered_stream` does:

- `fill()` receives once into the input buffer when it is empty and returns
  the available count; zero means the peer finished sending.
  `fill_until(delimiter)` receives until the available bytes contain
  `delimiter` and returns the frame's length; a frame longer than the input
  buffer fails with `resource_exhausted`.
- `buffered()` views the available bytes and `consume(n)` discards them. The
  view borrows the stream, so it must end before the next waiting operation.
- `write(bytes)` and `write_text(text)` queue bytes without waiting;
  `flush_output()` sends them all, keeping an unsent suffix queued on
  failure, and `finish_output()` also ends the write direction.
- `listener::accept()` and `accept_from()` wait for a connection;
  `std::async::tcp::connect(address)` and `connect(host, port)` are async
  functions. `listener::bind`, `std::async::tcp::listen`, `shutdown`, `close`
  and the address and option queries never wait.

```gti
import std.async;
import std.async.tcp;
import std.tcp;

// Answers one line with "ok", then ends the connection.
async expected<void, std::tcp::errc> answer(mut std::async::tcp::listener& server) {
  mut std::async::tcp::stream client = ?await server.accept();
  std::size_t line = ?await client.fill_until(uint8_t(10));
  client.consume(line);
  client.write_text("ok\n");
  ?await client.finish_output();
  return;
}

async expected<std::size_t, std::tcp::errc> ask(std::tcp::socket_address server) {
  mut std::async::tcp::stream connection = ?await std::async::tcp::connect(server);
  connection.write_text("status\n");
  ?await connection.flush_output();
  return await connection.fill_until(uint8_t(10));
}

async int32_t both() {
  auto any = std::tcp::socket_address(std::tcp::ipv4_address::loopback(), uint16_t(0));
  mut auto server = std::async::tcp::listener::bind(any).expect("bind");
  auto address = server.local_address().expect("address");
  auto results = await std::async::all(answer(server), ask(address));
  return results.first && results.second && results.second.value() == 3 ? 0 : 1;
}

int main() { return std::async::run(both()); }
```

An operation first tries the host call; when the socket would block, the
task parks on the scheduler's reactor until the descriptor is ready, then
tries again. Readiness is a hint, so a woken operation may park more than
once. A request to cancel ends a socket wait with `errc::cancelled` (a new
`std::tcp::errc` value), sticky as for every cancellable wait: bytes already
received stay buffered and bytes already sent stay sent, and the stream stays
usable. `std::async::timeout` bounds any of these operations; a socket's
read and write timeouts from `std::tcp` do not apply to its async twin.
Name resolution in `connect(host, port)` still blocks the thread.

The reactor belongs to the thread, like the run and timer queues. It is
kqueue on macOS and epoll on Linux, so idle connections cost memory but no
time. When no task is runnable, `run` waits in one host call for the parked
sockets and the earliest timer together (epoll rounds the timer up to whole
milliseconds). Tasks whose sockets are ready resume in the order the host
reports them. While tasks are runnable it polls the parked sockets once per
round without waiting, so a busy run queue cannot starve them. Under
`run_with_virtual_clock` a pending socket wait does not hold the virtual
clock back: with a timer pending, the sockets are polled once and, if none is
ready, the clock jumps to the deadline. A socket closed or reused while a
task waits on it wakes that task, which then reports the socket's state.

## 10. Blocking work, processes and HTTP

Some operations can only wait by blocking a thread: a computation, a host
call without a readiness descriptor, a child process, an HTTP transfer.
`std::async::blocking(operation)` from the module `std.async.blocking` runs
one such operation on its own managed thread
([concurrency](concurrency.md#managed-threads)) and returns a task the
scheduler can wait on while it keeps running other tasks:

- `operation` is a transfer-safe `R()` callable with a non-`void` result,
  such as a lambda whose captures own their state; the task's result is
  `expected<R, std::thread_errc>`, an error only when the thread or its
  channel cannot be created. A failure inside the operation is re-raised
  when the result is taken, as by `std::thread_result::join`.
- The awaiting frame parks on the scheduler's reactor until the worker
  finishes; the result then returns to the awaiting task by move.
- A request to cancel never abandons the work. It reaches the operation as a
  stop request, which `std::async::blocking_stop_requested()` reports inside
  it, and the cancelled task still waits for the operation and gets its
  result. Runtime waits that know the request end early: a child process is
  killed and an HTTP transfer aborted, each with its own `cancelled` error.
- Starting a thread requires the concurrent execution profile. A program
  that calls `blocking`, or one of the twins below, without it is
  `GTI-S2084` at its call.
- Under `run_with_virtual_clock` time stands still while a blocking job
  runs: the scheduler waits for the job, or for a socket, before it moves
  the clock to the next deadline. A job that only ends when a virtual timer
  asks it to stop therefore never ends.

```gti
import std.async;
import std.async.blocking;

int64_t triangle(int64_t n) {
  mut int64_t total = 0;
  for (mut int64_t i = 0; i <= n; i++) {
    total += i;
  }
  return total;
}

async int64_t sum() {
  auto result = await std::async::blocking([]() -> int64_t { return triangle(int64_t(1000)); });
  return result ? result.value() : int64_t(-1);
}

int main() { return std::async::run(sum()) == int64_t(500500) ? 0 : 1; }
```

`std.async.process` holds the awaitable twins of
[`std.process`](process.md)'s waiting operations:
`std::async::process::run(command)` and `output(command, options)` take the
command by value and run it through `blocking`. A cancelled run kills the
child (its process group, for `output`), reaps it and returns
`std::process::errc::cancelled`, a new value.

`std.async.http` holds the twins of [`std.http`](http.md)'s buffered client:
`std::async::http::send(request)` and the verbs `get`, `post`, `put`,
`patch`, `delete_` and `head`. Each request creates its own client on its
worker, so connections are not reused between requests, and returns an
`std::async::http::response` that owns its status, headers and body without
a native handle. Requests keep the blocking client's policies, limits and
`std::http::errc`; a cancelled transfer ends with `errc::cancelled`, which
libcurl notices within about a second even while the transfer stalls.

The same module's `std::async::http::server_connection` is the async twin
of `std::http::server_connection`: it drives the same server codec over an
`std::async::tcp::stream` on the scheduler's own thread and needs no worker.
`open(stream, limits)` validates the limits; `read_head()`, `read_body(limit)`
(an owned chunk, empty at the end of the body), `send(head, body, policy)`,
`send_continue()` and `send_error(status)` are async members that take and
return owned values, so a response body moves in. Unread input stays with
the connection between requests. A transport failure, including a cancelled
wait, ends the connection with the server error's transport category.
`examples/204-async-http-and-processes.gti` serves a route that runs a child
process and fetches it with the async client.

## 11. Borrowing

Each local of an async function lives in the task's frame, which does not
move while the task is suspended. References between locals therefore stay
valid across `await`, and a borrow may stay open across a suspension, such as
an argument that borrows a temporary in `use(make(), await next())`.

An async function may take reference parameters and by-value parameters that
hold borrowed state, any number of each. The task holds the loans of those
arguments until it is consumed, so the caller cannot use a borrowed owner in a
conflicting way while the task lives; such a use is the ordinary borrow error
`GTI-S2017`. Text is borrowed state here: a task given `name.view()` holds
`name`, while a string literal has no owner to hold. A task that is kept cannot
be given a lambda that captures text (`GTI-S2045`); await it in the same
expression, or let the lambda own a `std::string`.
Callables follow the same rule: the task of `handler(name.view())` holds
`name`, whether `handler` is a function, a generic parameter or a type-erased
callable. A type-erased callable cannot own a lambda that captures text
(`GTI-S2018`), nor a field one (`GTI-S2046`). A class that holds text gives its
text away where a function keeps or returns a task that takes the class by
value, so a caller whose text has an owner is refused (`GTI-S2045`).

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

A reference argument stays a reference in the task's frame, so the task
borrows the referenced object itself as well as anything that object refers
to. Passing a reference to a borrow carrier, such as a view or another task,
therefore keeps the carrier borrowed at the reference's access: moving,
replacing or mutating it, or awaiting a referenced task, while the borrowing
task lives is `GTI-S2017`. Through a shared reference the task can only read
what the carrier refers to, even when the carrier itself could write it:

```gti
async int32_t answer() {
  await std::async::yield_now();
  return 41;
}

async int32_t watch(std::task<int32_t>& task) {
  await std::async::yield_now();
  return 1;
}

async int32_t pair() {
  std::task<int32_t> first = answer();
  auto second = watch(first);
  // int32_t a = await first;  // GTI-S2017: second still borrows first
  int32_t b = await second;
  int32_t a = await first;     // accepted: second was consumed
  return a + b;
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

An async member function's task borrows its receiver, at the receiver's
access, until the task is consumed: a `mut` member's task holds the object
exclusively, so the caller can neither read, mutate nor move it meanwhile,
and a read-only member's task lets other readers in. A member's reference and
borrowing arguments are borrowed beside the receiver, each at its own access,
exactly as a namespace-scope function's are; the receiver keeps the
receiver's access even when an argument is borrowed exclusively. A static
member borrows its arguments as a namespace-scope function does. Calling a
member on `std::move(object)`, whose task would borrow what the call consumes,
is `GTI-S2131`:

```gti
import std.async;

class Counter {
  mut int32_t value = 0;
public:
  Counter() {}
  async int32_t bump(int32_t by) mut {
    await std::async::yield_now();
    this.value += by;
    return this.value;
  }
  async int32_t read() {
    await std::async::yield_now();
    return this.value;
  }
};

async int32_t count() {
  mut Counter counter{};
  auto pending = counter.bump(2);
  // int32_t now = await counter.read();  // GTI-S2017: bump holds counter
  int32_t bumped = await pending;
  auto first = counter.read();
  auto second = counter.read();          // accepted: both only read
  return bumped + await first + await second;
}

class Meter {
  mut int32_t seen = 0;
public:
  Meter() {}
  async int32_t bump_other(mut Counter& target, int32_t by) mut {
    this.seen += 1;
    return await target.bump(by);
  }
};

async int32_t bump_through() {
  mut Meter meter{};
  mut Counter counter{};
  auto pending = meter.bump_other(counter, 2);
  // int32_t now = await counter.read();  // GTI-S2017: bump_other holds counter
  int32_t bumped = await pending;
  return bumped + await counter.read();  // accepted: both are free again
}
```

A synchronous function may return a task, and that task borrows only what the
function's body ties it to: the receiver or parameters that the returned task
was made from. The rest are free as soon as the call returns. A member can
therefore read or change its object, start work that needs nothing more of it,
and return the task, where an async member would hold the object until the end:

```gti
import std.async;

async int32_t send(int32_t ticket) {
  await std::async::yield_now();
  return ticket;
}

class Desk {
  mut int32_t next = 0;
public:
  Desk() = default;
  std::task<int32_t> take() mut {
    this.next += 1;
    return send(this.next);  // a copy: the task does not borrow the desk
  }
};

async void queue() {
  mut Desk desk{};
  mut std::async::task_group<int32_t> group{};
  group.spawn(desk.take());
  group.spawn(desk.take());  // accepted: the first task does not hold the desk
  await std::move(group);
}
```

The compiler infers this from the body, for callers in other modules and
packages too, and checks every returned task against it: changing the body so
that the task reads the object makes the calls above errors. What a returned
task borrows from a local is `GTI-S2017`. The compiler assumes instead that the
task borrows every borrowing input:

- of a virtual function, since an override may differ, and of an operator;
- of a function whose body it has not finished when it meets the call, as in a
  recursive call or a call of a function that needs this one;
- of a returned call's arguments whose type is a type parameter, since that
  type may hold a borrow.

Text counts as a borrow of its owner, so `return length(local.view());` is
`GTI-S2017`, while the text of a `std::string_view` parameter is the caller's.

### Results that borrow

An async function may return a reference, text, or a class that holds either.
The awaited result then keeps borrowed everything that the task borrowed, until
the result's last use:

```gti
import std.async;
import std.string;

class Account {
  mut std::string name;
public:
  Account(std::string name) : name(std::move(name)) {}
  void rename(std::string name) mut { this.name = std::move(name); }
  async std::string_view label() {
    await std::async::yield_now();
    return this.name.view();
  }
};

async std::size_t width(mut Account& account) {
  auto label = await account.label();
  // account.rename(std::string("new"));  // GTI-S2017: label still borrows it
  std::size_t size = label.size();
  account.rename(std::string("new"));      // accepted: label is not used again
  return size;
}
```

The result may come from any input, so a call with two reference arguments
keeps both borrowed, whichever one it returns. Text literals and other static
storage are borrowed from nobody. Returning a borrow of what the function owns,
a local or a by-value parameter, is `GTI-S2017`. A `std::vector` of text, or
another class that stores it, follows the same rule: its text must come from
the function's text parameters.

When the compiler cannot tell what an awaited result borrows, the `await` is
`GTI-S2017`. The message says why: the task was not started by a call in the
same function, or the call takes a reference to an object that holds borrows,
or text, of its own.

A task group, `std::async::run`, `all`, `race` and `timeout` keep their tasks'
results and so take only results that own what they hold (`GTI-S2079`); await
the task itself instead. A pool job's result must be movable between threads,
which no borrow is.

## 12. Values not held across `await`

Some values must not outlive the code that runs without a suspension. A lock
guard is the usual one: tasks share one thread, so a task that suspends while
it holds a lock lets another task try the same lock and block the thread that
would have released it. The author of such a class declares it
`[[not_across_await]]`:

```gti
import std.async;

[[not_across_await]] class Section {
  mut int32_t depth = 1;
public:
  Section() = default;
  Section(Section& other) = delete;
  Section(Section&& other) = default;
  ~Section() { this.depth = 0; }
};

async int32_t step() {
  {
    Section section{};
    // await std::async::yield_now();  // GTI-S2141: section is still live
  }
  await std::async::yield_now();       // accepted: section has ended
  return 1;
}

int main() { return std::async::run(step()) - 1; }
```

The attribute takes no argument and applies to a class or struct, not to an
interface, union, enum or native record. An exact specialization of a generic
class states it for itself. Standard `std::mutex` guards declare it
([concurrency](concurrency.md#mutexes-and-scoped-guards)).

A type **holds** such a value when it is the marked class, or owns one through
a field, a base, an enum payload, an array element or a lambda capture, or
when a type argument of a generic class or enum holds one, as in
`std::vector<Section>` or `std::optional<Section>`. References, raw pointers
and function types hold nothing.

A value of a type that holds one must not be owned where its async function
suspends. An `await` at which it may still be owned, on any path that reaches
the `await`, is `GTI-S2141`. This covers:

- a local or by-value parameter that has not been moved away, even when it is
  not used again and whether or not its type has a destructor;
- a temporary of the same full expression, as in `use(lock(), await next())`;
- an object whose field is marked, at `await object.member()`: the object's
  owner is rejected, not the member, which only borrows it.

Every `await` counts as suspending, whether or not the awaited task has
already finished. The wait of a `?` exit (section 6) suspends as well, and is
reported at the `?`. A task whose result type holds such a value holds it too,
because a finished task keeps its result until it is awaited; awaiting it is
therefore `GTI-S2141` at that `await`, and only synchronous code can take the
result, with `std::async::run`.

The rule follows ownership within one async function, and a generic function
is checked in each instance. It does not see:

- a value owned elsewhere and reached through a reference, a raw pointer or a
  view, or kept in static storage: if its owner is an async function, that
  function's own `await` is checked;
- a value behind a type-erased owner, such as a derived object owned through
  its interface or a closure inside `std::function`;
- synchronous code: calling `std::async::run` while a guard is held runs other
  tasks under the lock.

A view of such values, such as `std::span<Section>` or an iterator, counts
because its type argument does. An enum all of whose payloads need no cleanup
counts from its initialization to its last use, because nothing ends its
lifetime at the close of its scope.

## 13. Failure

A failure inside a task is contained there: the task's live locals are
cleaned up and the process terminates with the failure report, as for any
other failure ([execution](execution.md)). A failure in synchronous code runs
its ordinary cleanup and terminates.

When `std::async::run` was driving the task, the report ends with the chain of
awaits that were pending on it, innermost first:

```text
main.gti:11: runtime error[GTI-R0002]: division_by_zero in integer_division
  while running async function 'ratio'
  awaited in 'scaled' at main.gti:15
  awaited in 'main' at main.gti:24
```

The first added line names the async function that `run` had resumed. A task
it starts runs inside it until that task first suspends, so a failure there
names the resumed function. Each following line is one async function
suspended in an `await`, and the location of that `await`, or of the `?` whose
exit waits for the task. A lambda is named `<lambda>`. A member of a task
group is awaited by the task waiting for the group, and the standard library's
combinators appear as async functions of their own. A task that was already
woken no longer waits and is not listed. The report lists at most 32 awaits
and then `  ... N more`. Nothing is added when no task was running on the
failing thread, as for a failure before `run` starts or after it returns. A
managed worker's failure is raised again where the worker is joined, so it
lists the awaits of the joining task, if any, and not the worker's.

Failure cleanup is the only code that destroys a task without consuming it.
The destroyed task's frame may still be scheduled, or be awaiting a task that
is, and it may borrow storage that the same cleanup destroys. Such a frame
must never run again, so `std::async::run` called during failure cleanup, for
example from a destructor, panics before any task resumes. That panic is a
second failure, reported as `GTI-R0014` with both records. The frame of a
task destroyed this way is not released, nor are the frames of a task
group's members when failure cleanup destroys the group: their memory is
reclaimed when the
failing process ends: heap memory outlives a managed worker thread, so a
worker's failure, which re-raises when the worker is joined, does not reclaim
it.

## 14. Several threads: `std.async.channel` and `std.async.pool`

Each thread that calls `std::async::run` has its own scheduler, and a task
stays on the thread where it was started. Two modules connect the schedulers
of several threads. Both require the concurrent execution profile, and neither
changes how a task runs: an `await` never moves to another thread.

### Channels

A channel carries values, in order, from any number of threads to one task
that awaits them:

```gti
import std.async;
import std.async.channel;
import std.thread;

async int32_t total(std::async::receiver<int32_t> inbox) {
  mut auto rx = std::move(inbox);
  mut int32_t sum = 0;
  while (true) {
    auto got = await rx.receive();
    if (!got) {
      return sum;  // every sender is gone
    }
    sum += got.value();
  }
}

int main() {
  mut auto ends = std::async::make_channel<int32_t>();
  auto tx = std::move(ends.tx);
  auto started = std::thread::start([tx = std::move(tx)]() -> void {
    for (mut int32_t i = 1; i <= 10; i++) {
      [[discard]] tx.send(i);
    }
  });
  return std::async::run(total(std::move(ends.rx))) == 55 ? 0 : 1;
}
```

- `std::async::make_channel<T>()` returns the two ends, `tx` and `rx`, to be
  moved to where they are used. Either may move to another thread when `T` is
  transferable ([capabilities](ownership-and-lifetimes.md)). `T` must be
  relocatable; it may be move-only.
- `sender<T>::send(value)` adds a value and never waits: the queue has no
  limit. It may be called from synchronous code. Once the receiver is gone it
  destroys the value and returns `channel_errc::closed`.
  `clone()` makes another sender, and `is_open()` says whether the receiver
  still exists.
- `receiver<T>::receive()` is an async member that returns the next value as
  `expected<T, channel_errc>`, suspending while the queue is empty. The error
  is `closed` once every sender is gone and every value has been received, or
  `cancelled` when the task was asked to cancel while it waited; a cancelled
  wait loses no value. After 64 values without a wait, it lets other tasks run.
  There is one receiver, which cannot be cloned.

Values from one sender arrive in the order sent. What a thread did before a
`send` happens before the `receive` that returns the value. A `send` makes a
host call only when the receiving thread is asleep.

### Pools

`std::async::pool` owns worker threads, each with a scheduler, and runs async
jobs on them:

```gti
import std.async;
import std.async.pool;

async int64_t triangle(int64_t n) {
  mut int64_t total = 0;
  for (mut int64_t i = 0; i <= n; i++) {
    total += i;
  }
  return total;
}

async int main() {
  auto started = std::async::pool::start();
  if (!started) {
    return 1;
  }
  auto workers = std::move(started).value();
  auto first = workers.run(async [](int64_t n) -> int64_t { return await triangle(n); }, int64_t(1000));
  auto second = workers.run(async [](int64_t n) -> int64_t { return await triangle(n); }, int64_t(2000));
  auto a = await first;
  auto b = await second;
  return a && b && a.value() + b.value() == int64_t(2501500) ? 0 : 2;
}
```

- `pool::start()` starts a worker for each processor, and `pool::start(n)`
  starts `n`, at least one. The error is `std::thread_errc`.
- `spawn(job)` starts a job without a result and returns at once. `run(job)`
  starts one when it is called, like any async call, and its task returns the
  job's result.
- A job is an async callable, such as an async lambda, and is called once, so
  it may change its captures or move them out. `spawn(job, argument)` and
  `run(job, argument)` also pass it one argument, which it then owns. The
  callable, the argument and the result must be
  transferable; the job may then start any tasks it likes on its worker.
- A job goes to the worker with the fewest unfinished jobs, counting those
  that are waiting. It stays there until it ends: a pool does not move work
  from a busy worker to an idle one.
- Cancelling a `run` task asks the job to cancel and still waits for its
  result. `cancel()` asks every job, including later ones.
- `await pool::close(std::move(workers))` waits for every job and ends the
  workers; a request to cancel it passes on to the jobs. Destroying a pool
  waits for every job too, but blocks the thread, and with it every task there.
- A pool is used by the thread that started it. `run`'s task does not borrow
  the pool, so it can join a task group, which collects the results of many
  jobs.

A failure in a job ends its worker and the other jobs there. The tasks that
await those jobs get `pool_errc::failed`, as do all later calls of `spawn` and
`run`; jobs on other workers go on. The failure is raised again where the pool
is destroyed or `close` awaited, like that of a joined thread (section 13).

Most programs need neither module. One scheduler is enough for tasks that
mostly wait; a pool helps when the tasks together need more processor time
than one thread has, as when a server computes each reply:

```gti
async expected<void, std::tcp::errc> serve(mut std::async::tcp::listener& server, std::async::pool& workers) {
  while (true) {
    std::async::tcp::stream client = ?await server.accept();
    if (!workers.spawn(async [client = std::move(client)]() -> void { await handle(std::move(client)); })) {
      return;
    }
  }
}
```

## 15. Not yet supported

These parts of RFC 0015 are future work:

- virtual and consuming async members, and async functions with parameter
  packs;
- a task from a callable that its call consumes (an `&&` signature), from
  `std::function_ref` or `std::function_ptr`, or from a plain lambda;
- constraining a callable to return a task, as in
  `std::read_callable<F, int32_t, std::task<int32_t>>`: name the task's type
  where the callable is called;
- combinators over more than two tasks or over `void` tasks (use a task
  group), which wait for tuple and pack-alternative facilities;
- async lambdas whose results borrow, and combinators, groups and
  `std::async::run` over such results;
- group members that borrow: a group cannot yet carry its members' loans
  (RFC 0004), and the `[[unborrowed]]` rule is reserved to the standard
  library;
- a `?` exit cannot wait for a task that another waited-for task borrows
  mutably: the exit's cancellation request reads the borrowed task, which is
  `GTI-S2017` at the `?`;
- UDP and other socket kinds; name resolution that does not block the
  thread;
- HTTP connection reuse, streaming responses and HTTP/2 for the async client,
  and readiness-driven transfers that need no worker thread; child processes
  with piped standard input or incremental output;
- in a pool, moving work from a busy worker to an idle one, jobs with more
  than one argument, and starting a job from another thread;
- channels with a limited queue, or that synchronous code can wait on;
- user-defined awaitable types;
- the C++ backend, which rejects async functions; they require the LLVM
  backend.
