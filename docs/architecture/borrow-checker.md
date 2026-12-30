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
| `staged` | The check of what one constant or macro runs, before it runs |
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
| A function that a constant calls but that cannot run during compilation | Nobody has to. Evaluation ends at the call | The same |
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

## What runs during compilation

A constant is needed while semantic analysis still runs, long before the whole
program is judged. So the little program that is lowered for one constant or
macro call is judged by itself, and then it runs:

- `StagedMirProgram::lowerNative` lowers it and has `StagedRegionCheck` judge
  exactly that MIR. Without an accepted check there is no `StagedMirProgram`,
  so the object is the proof. The evaluator runs MIR that needs a proof only
  out of such an object, or out of a `VerifiedMacroUnit` made from one. Stored
  constants and stored macro proofs come from the old checker and are not used.
- The schemes come from the running analysis. They are made anew for each
  check, because later declarations can still change them.
- The expression of a constant has no caller. Its value has to be `static`, and
  a lifetime that the code around it names means `static` in it.
- In a generic body a constant can be needed before `T` is known, as in
  `is_class<Cell<T>>()`. A body that only names such a type is judged without
  it. One that has a place or a value of it is not accepted.
- A runtime function that a constant does not reach is lowered as a signature.
  There is no such form for a constructor without `constexpr`, so a body that
  names one, even on a path that is not taken, is refused.
- The evaluator can also interpret a body from its source, for constructs that
  staging does not lower. It does so only for a body that was judged. Otherwise
  the constant is refused.

The check of the whole program judges these bodies again. That is a second line
of defence and no replacement: it comes after the constant was used.

## Which places overlap

A place is a storage root and the steps from it to a part. Two places are
separate only if their paths part at two different fields, bases, payload
elements or captures of one object, or at two different constant indexes. Two
members of a union are the same memory. The solver (`conflicts`) and the
verifier (`verifierConflicts`) each decide this with their own code, and
`region_place_rules_agree` compares them on every short pair of paths.

Neither can see a wrong path. One place needs one path, so an inherited field
is always named through the bases that lead to it (`throughBases`): the
destructor of a base names it like that too.

## The program-wide loop

`ProgramCheck` judges callees first and repeats until nothing changes. Three
facts pass between bodies: what a body needs of its callers, what a type needs,
and which globals a call changes. A `Problem` covers one body, so these rules
cannot be constraints of it. Each is rechecked by a pass over the finished
result, for every program. A recheck can only refuse:

| Rule | Why it is no constraint | Recheck |
| --- | --- | --- |
| Who is judged again (`run`) | It decides which problems are solved | `confirmSettled` judges every body once more without the lists. A verdict, need or effect that moves makes the body unproven, and so does a need that the overridden method does not ask for |
| What a type needs (`updateCreation`, `creators`) | It is read from the missing relations of another solve | `confirmCreationNeeds` solves and verifies again with what was derived |
| Where global effects go (`programGlobalEffects`) | It follows calls through the whole program | `confirmGlobalRows`: each row has the effects of its body and of all it calls |
| Who depends on a body without an answer (`doubtCallers`) | It is about bodies that have no solution | `confirmAccepted`: no accepted body calls one whose needs are unknown |
| Which errors stand whatever such a body needs (`keepCertainErrors`) | It only withdraws errors | `confirmAccepted`: only a body that both judgments accepted is accepted |

`scripts/region_check_breaks.py` has a break of every one of these rules.

In more detail:

- **What a type needs** is derived from a solve in which the object has the
  lifetimes it was made with. When the loop ends, a second solve has to show
  that the result is enough for the body.
- **Global effects** are verified against the solution they came from, and an
  effect that is not known blocks acceptance.

A body that cannot be judged makes its callers unproven where its needs matter
(`doubtCallers`). An error stays only if it holds whatever those needs are.

## What is not judged

A generic body is judged for the arguments of each use, not by itself. One that
nothing uses is not judged, and neither is what it evaluates at compile time
for a parameter that is still open. No code is made of either. Rust checks a
generic body once for all arguments, so it refuses such a body and GTI does not.

## What is temporary

Two checkers exist until the old one is removed. These parts serve only that
time, and nothing new should depend on them.

| Part | Goes when |
| --- | --- |
| The old lifetime rules GTI-S2017, GTI-S2045 and GTI-S2127 in semantic analysis, and `delegateBorrowRejections`, which drops their errors in favour of this checker | The new checker is the default and the comparison period is over |
| The loan checks in `mir.cpp` that `nativeBorrowCheck` leaves out | The same |
| Loan facts in MIR that only the old checker reads | The same |
| Three loan facts of MIR that this checker still reads (`storedField`, `entry`, `twoPhase`, listed in `body.h`) | Lowering says the same on the instruction itself: which field a constructor fills, which borrow a parameter has on entry, and which call waits for its arguments |
| `nativeBorrowCheckRequested`, the marker that a program still needs its proof, and the separate cache keys | The new checker is the only one |
| `past-refusals`, `beside-errors` and `second` of `GTI_REGION_CHECK` | The same |
| The link comparison in `region_check_linked.cpp` and its records | They either replace the check of the whole program or are removed. Today they admit nothing |

GTI-S2046, GTI-S2060 and GTI-S2084 are not lifetime rules of the old checker.
They decide what a generic callable may return and what a thread may use, and
they stay.
