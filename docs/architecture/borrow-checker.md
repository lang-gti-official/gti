# Borrow Checker With Lifetimes

The checker of [RFC 0021](https://github.com/lang-gti-official/rfcs) decides
from MIR and lifetime schemes alone whether a program uses a borrow after what
it borrows has changed or ended. `GTI_NATIVE_BORROW_CHECK=1` puts it in force,
and `GTI_REGION_CHECK=1` only reports. This page says who decides what. The
[build notes](build-and-driver.md) cover the settings, caches and records.

## Parts

| File in `src/compiler/regions/` | What it does |
| --- | --- |
| `types` | Gives each type its lifetime slots, their variance, and what its members say about them |
| `written` | Reads the lifetimes that the source writes |
| `body` | Turns one MIR body into a `Problem`: loans, accesses, flows and needs. It judges nothing. What it cannot state is `unsupported`, which is never accepted |
| `problem.h` | The plain problem and its solution, without MIR types |
| `solver` | Finds the least answer |
| `solution_verifier` | Confirms the answer without the solver |
| `check` | The whole program: which body is judged when, what callers are asked for, and what is reported |
| `globals` | What each call can change of the program's globals |
| `override` | What a method asks through its base |
| `suggestion` | Which written lifetime would repair a rejected body |

No file names a type of the standard library. Rules follow from fields,
methods, destructors and signatures.

## Who answers when a caller cannot see the body

A body is accepted, and what its signature leaves out is asked of its callers.
That is sound only if somebody can see the need. A new way to run a body that
the call does not name needs a new row here.

| The caller cannot see | Lifetimes: who answers | Globals: who answers |
| --- | --- | --- |
| Which override runs | The needs of every override are asked of callers of the base method. What the base's signature cannot express is an error at the override | Every override in the program |
| What the override or a destructor needs of its object | The type, see below | Every destructor of a derived class; `[[destroys_only(T)]]` narrows it |
| Which function a pointer names | The conversion: the function has to fit the pointer's signature with nothing left over | Every function converted to that pointer type |
| What an erased callable holds | A class with a virtual method inside, so the rows above | The same |
| What an erased object holds | Whoever erases it: its callables must take any lifetime | The same |
| What C does with a callback | The callback has to fit its C signature for `static` or any lifetimes | After a callback was given to C, every C call counts as calling it. An `unsafe` block vouches for the C call inside it |
| A body outside this compilation | All that its signature could leave out is asked | The call is not accepted |
| A generic body without an instance | Nobody. It is not judged | Nobody |
| What a new thread runs | The start of the thread: everything it holds must be `static`, unless a scope waits for it | The concurrent profile has no mutable globals |

### What a type needs

What a virtual method or destructor needs of the callables and borrows in its
object belongs to the type, like the bounds of a Rust struct.

- A body can count on the needs of every type in its own signature, and of
  everything inside these types.
- Each call proves them for all it gives and gets. So does whoever makes an
  object, ends or replaces one, or sees it as its base.
- A virtual method or destructor does not count on needs that are being derived
  from it.

These are constraints of the body's `Problem`, so the solver proves them and the
solution verifier checks them.

## The program-wide loop

`ProgramCheck` judges callees first and repeats until nothing changes. Three
facts pass between bodies: what a body needs of its callers, what a type needs,
and which globals a call changes. None of them can be checked inside one body,
so each has a check of its own:

- **What a type needs** is derived from a solve in which the object has the
  lifetimes it was made with. When the loop ends, a second solve has to show
  that the result is enough for the body.
- **The end of the loop** is confirmed with `records` and in the tests of
  `tests/region_programs`: every body is judged once more, without the lists of
  who has to be revisited. A verdict, need or effect that moves makes the body
  unproven.
- **Global effects** are verified against the solution they came from, and an
  effect that is not known blocks acceptance.

A body that cannot be judged makes its callers unproven where its needs matter
(`doubtCallers`). An error stays only if it holds whatever those needs are.

## What is temporary

Two checkers exist until the old one is removed. These parts serve only that
time, and nothing new should depend on them.

| Part | Goes when |
| --- | --- |
| The old lifetime rules GTI-S2017, GTI-S2045 and GTI-S2127 in semantic analysis, and `delegateBorrowRejections`, which drops their errors in favour of this checker | The new checker is the default and the comparison period is over |
| The loan checks in `mir.cpp` that `nativeBorrowCheck` leaves out | The same |
| Loan facts in MIR that only the old checker reads | The same |
| `nativeBorrowCheckRequested`, the marker that a program still needs its proof, and the separate cache keys | The new checker is the only one |
| `past-refusals`, `beside-errors` and `second` of `GTI_REGION_CHECK` | The same |
| The link comparison in `region_check_linked.cpp` and its records | They either replace the check of the whole program or are removed. Today they admit nothing |

GTI-S2046, GTI-S2060 and GTI-S2084 are not lifetime rules of the old checker.
They decide what a generic callable may return and what a thread may use, and
they stay.
