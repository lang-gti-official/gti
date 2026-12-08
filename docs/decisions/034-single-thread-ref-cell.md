# ADR 034: Single-Thread Ref Cell

Status: Proposed (2026-12-08)

## Context

`std::shared_ptr<T>` grants read-only access. `std::mutex<T>` can change shared
data, but needs the concurrent execution profile and waits where one thread
would deadlock. A single-threaded program had no way to let several owners
change one value, short of thread-local tables.

## Decision

`std::ref_cell<T>` is a source-defined library type. A read-only cell supplies
guards, and the cell counts them: many readers or one writer. A conflict is a
panic at the caller.

The cell keeps its count and value in one heap node behind a raw pointer. The
alternative, inline storage changed through a read-only reference, needs a
language rule that some fields of a read-only object may change, which every
borrow, effect and optimizer fact would then have to respect. `std::mutex` gets
that from a compiler-owned storage type with its own lowering. With a separate
node no such rule exists: the cell's fields do not change while it is shared,
raw-pointer writes are already treated as writes to unknown memory, and a
checked reference into the node exists only while the count makes it valid. The
cost is one allocation per cell.

`T` must not contain checked borrows. Accepting them would need the cell to be
invariant in their lifetimes.

A refused `try_borrow()` returns an empty guard, not `expected`, because
`expected` cannot yet hold a value that stores a reference.

## Supporting language changes

- A mutable `operator->` may be used on a fresh temporary for one member, so a
  guard can be used without naming it. The temporary's stored owners keep the
  access it stores them with.
- A call through a temporary reference-holding value's `operator->` that
  returns a borrow from its receiver is `GTI-S2081`. It previously reached an
  internal compiler error.
- Transfer and sharing of recursive types is the greatest fixed point. Before,
  a back-edge was assumed capable and never checked, so a non-shareable type
  that held a shared owner of itself was reported as transferable.

## Consequences

Cells compose with `std::shared_ptr` and `std::weak_ptr` without compiler
support for any of them. Strong cycles through cells leak, as they already do.
An inline cell remains possible if GTI later adopts a general interior-mutability
rule.
