# Borrow Checker With Lifetimes

The checker of [RFC 0021](https://github.com/lang-gti-official/rfcs) decides
from MIR and lifetime schemes alone whether a program uses a borrow after what
it borrows has changed or ended. `GTI_NATIVE_BORROW_CHECK=1` puts it in force,
and `GTI_REGION_CHECK=1` only reports. A program that finds any value of the first
but `0` and `1` stops with a message. This page says who decides what. The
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
| `suggestion` | Which written lifetime would repair a rejected body. A message shows it only if the check accepts the body and its callers with it |

No file names a type of the standard library. Rules follow from fields,
methods, destructors and signatures.

## Who answers when a caller cannot see the body

A body is accepted, and what its signature leaves out is asked of its callers.
That is sound only if somebody can see the need. A new way to run a body that
the call does not name needs a new row here.

| The caller cannot see | Lifetimes: who answers | Globals: who answers |
| --- | --- | --- |
| Which override runs | A call has to give an argument a type that fits what the written type of the base names, by the variance of each lifetime in it, and an override may rely on that (`askedOfCall`). Other needs of every override are asked of callers of the base method (`dispatchNeeds`). What the base's signature cannot express is an error at the override (`checkOverrides`) | Every override in the program |
| What the override or a destructor needs of its object | The type, see below | Every destructor of a derived class; `[[destroys_only(T)]]` narrows it |
| Which destructor the end of an owner runs | The type, see below | The destructor of the owned type and of every class derived from it (`destructors`) |
| Which function a pointer names | The conversion (`convertFunction`, `convertClosure`): the function has to fit the pointer's signature with nothing left over | Every function converted to that pointer type (`pointees`) |
| What an erased callable holds | A class with a virtual method inside, so the rows above. No callable class is known by name. Where its written type names a lifetime, a call has to give an argument that has it, whatever the callable behind it needs (`askedOfCall`) | The same |
| What an erased object holds | Whoever erases it: its callables must take any lifetime (`eraseCallables`) | The same |
| Whether an object is restored to the type it was erased from | The `unsafe` block around `restore_ref`, as for a wrong pointer cast | The same |
| Whether a base handle holds the type that `downcast` asks for | The run-time type identity, which knows no lifetimes. So the target's have to be `static`, as the upcast asked, and a type argument with a callable that names a lifetime has no identity (`objectTypeIdentity`). A closure keeps its identity if it captures such a callable; see [below](#closures-in-a-downcast) | The same |
| What C does with a callback | The callback has to fit its C signature for `static` or any lifetimes | After a callback was given to C, every C call counts as calling it (`callsBack`). An `unsafe` block vouches for the C call inside it |
| A body outside this compilation | All that its signature could leave out is asked (`everyNeed`), unless its library was judged too and vouches for it | The call is not accepted, unless the library vouches for it |
| A generic body without an instance | Nobody. It is not judged | Nobody |
| A function that a constant calls but that cannot run during compilation | Nobody has to. Evaluation ends at the call | The same |
| What a new thread runs | The start of the thread: everything it holds must be `static`, unless a scope waits for it | The concurrent profile has no mutable globals |
| Which destructors the end of a thread runs | Its `thread_local` objects can hold only `static` borrows. One that uses another that is already gone stops with GTI-R0013 at run time, as in Rust | The concurrent profile has no mutable globals. With one thread nothing else is alive then |
| Which async body a `run` or an executor resumes | The type of the task: it has what the frame holds, so whoever has the task keeps it borrowed | A call that resumes tasks counts as calling them. A borrow of a mutable global across an `await` is refused, since any other task can run there |
| Which initializers ran before `main` | They are one body, `module`, in the order in which they run. A global can keep only `static` borrows | The same body |

The answers about a type hold because the callables and borrows of an object
show in its type. A raw pointer does not show them, so an `unsafe` block answers
for what is reached through one.

Storage that an owner keeps (`construct_owned_at`, `borrow_owned_mut_at` and the
like) is related to the lifetimes that the owner's type shows. A type that takes
borrows is related in the opposite direction, or in both. Where the owner's type
shows nothing of a callable in that storage, the `unsafe` block answers for a
cast that changes what the address holds, such as from a function pointer for
`static` to one for any lifetime.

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

### What the type of a callable says

A slot in a callable's signature is *bound*, new at each call, or names a
lifetime from outside. Where a value is handed over, `joinCallables` decides:

- **Direction.** A callable that takes text for `a` serves where one for a
  longer lifetime is named, and one that gives text for `a` serves where a
  shorter one is named. The direction turns at each parameter, so it is that of
  a result again in the parameter of a parameter (`inSignature`).
- **Only for a whole value.** The direction holds for a class that only calls
  through its own signature, like `std::function_ptr`, and for what holds such a
  value: a field, a capture, a read-only reference, a shared owner. Behind a
  `mut` reference, in a cell, in a callable that forgets the type of its target,
  such as `std::function` and `std::function_ref`, and in a class with a virtual
  method, both lifetimes have to be the same.
- **Bound slots.** A callable for any lifetime serves where one is named, never
  the other way. In the signature of a callable that another one takes or gives,
  the bound slots have to be the same.

A lifetime that a closure names in its own parameters or result is no slot. The
closure's scheme declares it again (`buildLambda`) without what the function
around it says about it, so it is a position of the closure's signature, and
each call has its own (`applySignature`). What the body needs of it, such as to
outlive what a capture names, is asked of each call. A clause like
`outlives<F, static>` therefore asks about the captures alone. Rust refuses more
here, because there the type of the closure has the lifetime.

Where the class of the closure is forgotten, no later call can be asked. The
closure then has to take any lifetime where it goes in, so a capture that names
one is refused there (`boundRegion`):

| Goes into | Where it is asked |
| --- | --- |
| `std::function` and the like, an interface object, a task that one of them makes | What a virtual method needs of its object, where that is made or seen as its base (`meetCreationNeeds`) |
| `std::function_ref`, or anything else made with `erase_ref` | Where the object is erased (`eraseCallables`) |
| `std::function_ptr` | The conversion (`convertClosure`) |

A body can copy a callable of its type parameter `F` and call the copy with text
of a longer lifetime. Rust cannot, as it does not know `F`. The copy asks more of
its callers, never less. This holds for a value only. Where `F` is written as a
type argument, as in `Runs<F>`, the lifetimes stay those of the body's own `F`
(`showCallables`), so an object that is kept needs `static` ones there. Rust
refuses that too. Where the callable gives a borrow, its lifetime cannot
get longer, and a store that needs that is refused.

Two things follow, and the rest of the check relies on them:

- Each call is judged with the lifetimes that the type has at that place, also
  in a generic body and in a virtual method. What a caller said about `F` is no
  reason to leave that out.
- `outlives<F, static>` is never a proof of which type `F` is. In Rust the same
  clause makes a downcast safe, because it means that the type names no shorter
  lifetime anywhere. Here a callable for `a` can be handed over as one for
  `static` and then meet it. So nothing that compares types without their
  lifetimes may rely on the clause alone.

### Closures in a downcast

One closure expression captures one type, so its identity has no place for the
lifetimes of a captured callable. Two objects could then differ only in them:
one keeps a callable for `static` text, and the other one takes any text. The
clause of `downcast` keeps them apart because of how it is asked:

- **No direction.** The type argument is that of the body, not of a value that is
  handed over. So `showCallables` makes the callables in `Held<F>` the same as
  those of the body's own `F`, and not only longer ones. Where the callee has a
  parameter pack, like `make_unique<Held<F>>`, that holds for what is written
  before the pack. What belongs to the pack has to be shown by a value.
- **No default.** A callable that nothing decides counts as one for any lifetime.
  `showNeeded` refuses that where something has to be `static`, unless a value
  shows such a callable. An empty `Tag<F>()` shows nothing, and neither does a
  type that is computed from others.
- **Every other slot.** What is no callable has to be `static` as well, where the
  object is seen as its base and where it is asked for.

MIR ends the allocated place of an object whose constructor failed. Nothing was
stored there, so that place takes its callables from the object (`allocations`).

What is left is a callable for `static` or one that a value shows to be for any
lifetime. One expression cannot give both. The body around it is judged once,
with one answer for the callable, and a lifetime of its signature is never taken
for any lifetime. What the callable gets through a type argument is refused,
because then the identity names the type argument.

A lifetime that a closure names in its own parameters does not count here. It is
new at each call (see above), so it is no part of the type that could differ.

### Lifetimes that a body does not know

A generic body is judged once for each set of types, and it sees what its type
parameter stands for with the numbers of its own signature
(`SignatureShape::substitution`). A number exists for every slot of a type. Some
lifetimes are no slot: `flatten` leaves out the signature of a function pointer
and the call of a closure, whose own scheme describes it. `makeSignature` marks
those (`renumber`):

- One that the signature binds itself is for any lifetime: `boundRegion`.
- One from outside is not known here. It gets a number above `lostRegions`, and
  `isLost` says so. It must never become `static`, which would be a proof.

Who reads them:

- **Slots.** Whatever works with slots gets them from `flatten`. It reports a
  lost one, so the body has no proof (S2145), and hands on no such number. That
  happens where a written signature is taken apart into types, as
  `function_ptr<R&(Args...)>` does with `for<lifetime a> int&<a>(int&<a>)`.
- **Signatures.** `checkSignatures` does not accept a type that names one.
- **Other types.** Two different ones have different numbers, so they never
  match each other.

The numbers mean something in one body only. That is enough, because the types
that carry them stay there: `written` and `writtenBounds` read them for the body
that they belong to and return slots. What a caller and a callee compare are
positions in the callee's signature, and of its substitution only the types
without lifetimes (`erased`). Code that hands such a type to another body has to
renumber it first.

## What runs during compilation

A constant is needed while semantic analysis still runs, long before the whole
program is judged. So the little program that is lowered for one constant or
macro call is judged by itself, and then it runs:

- `StagedMirProgram::lowerNative` lowers it and has `StagedRegionCheck` judge
  exactly that MIR. Without an accepted check there is no `StagedMirProgram`,
  so the object is the proof. The evaluator runs MIR that needs a proof only
  out of such an object, or out of a `VerifiedMacroUnit` made from one.
- Nothing stored is used, and nothing is stored. Stores of macro programs,
  their proofs and their expansions, in memory, on disk, in a package or in an
  editor, do not say which checker judged their content. An analysis that
  enforces has none of them (`setProceduralVerificationCache`,
  `storedMacroProofs`, and `cache` in `semantic_macro.cpp`). Only the compiled
  image of a macro that was judged in this run, and the results of that image,
  are kept: their key has the identity of that program, which names the check.
  So each run of the compiler that enforces lowers, judges and expands every
  macro it needs again, because no store could prove who judged its content.
  Such builds are slower, which is accepted until the stores say it.
- The schemes come from the running analysis. They are made anew for each
  check, because later declarations can still change them.
- The expression of a constant has no caller. Its value has to be `static`, and
  a lifetime that the code around it names means `static` in it.
- In a generic body a constant can be needed before `T` is known, as in
  `is_class<Cell<T>>()`. A body that only names such a type is judged without
  it. One that has a place or a value of it is not accepted. The same holds for
  a closure that a concept asks about before its body is analysed, as in
  `std::count_if(range, [](int& v) -> bool { ... })`. In a generic body only its
  instances define the closure, and the function that answers the concept can be
  in the finished program with that undefined closure. It is judged the same way.
- A runtime function or constructor that a constant does not reach is lowered
  as a signature, and evaluation stops where one is reached. The check relies on
  that (`recordStops`): nothing after such a call runs, so the callee needs
  nothing of the constant. Rust refuses the call in a `const fn` also where it
  is not reached.
- Every class and lambda that the constant names is lowered completely, also one
  that no constant can have an object of, such as a class with a base or virtual
  functions. The body is judged as at run time. The verifier only takes a
  signature where such a program lacks a body, and the evaluator refuses an
  object, a loan or a lambda when it comes to it, not for the path that it
  doesn't take.
- The evaluator can also interpret a body from its source, for constructs that
  staging does not lower. It does so only for a body that was judged. Otherwise
  the constant is refused.

A constant that the check refuses or cannot judge is an error, whoever asked for
it. Concepts, requirements and the choice of an overload take a failed
evaluation for a "no", and they may drop its message. If they did that here, a
valid program would silently take another branch. So `noteConstantRefusal` keeps
each such failure for the request, and `settleConstantRefusals` reports it if no
other error did. Three details matter:

- A reason of the language is still a "no", with the same answer from both
  checkers: the value is false, the operation does not exist, the evaluation
  fails or reaches a limit while it runs, or the body is not `constexpr`. A
  limit that is met while the code is prepared is no such reason: the constant
  might not take that path.
- An answer that was found with a refused constant is not kept for a later
  question, a worker or an editor (`bodyNeedSerial`).
- A constant that only makes something more exact may be missing without an
  error (`ConstexprInterpreter::dispensable`). This is so for the constant index
  of an array: without its value it can be any element, and the program checks
  it when it runs. It is also so for a concept that is asked about an open type
  of a generic body. No proof means there that the answer is not known yet, and
  each concrete type asks again. The code that answers such a question can need
  further constants, for an `if constexpr` for example. Those that depend on the
  open type are asked again too, so they are no error either. One that does not
  depend on it stays an error, because perhaps nobody asks for it again.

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

Two forms are refused with GTI-S2145 whatever they do, because the checker
cannot relate their lifetimes yet: a collection literal of a generic class that
names a lifetime (`collection_init`, a static call that does not show its
class), and a thread whose task holds a callable. Other static members of
generic classes do not exist (GTI-S2039). When they do, a program has to show
that the class of such a call keeps its lifetimes.

## What is temporary

Two checkers exist until the old one is removed. These parts serve only that
time, and nothing new should depend on them.

| Part | Goes when |
| --- | --- |
| The old lifetime rules GTI-S2017, GTI-S2045 and GTI-S2127 in semantic analysis, and `delegateBorrowRejections`, which drops their errors in favour of this checker | The new checker is the default and the comparison period is over |
| The loan checks in `mir.cpp` that an enforcing build leaves out | The same |
| Loan facts in MIR that only the old checker reads | The same |
| `MirLoan::storedField`, the one note on a loan that this checker takes over (see `body.h`) | Lowering names the field on the instruction that fills it |
| `BorrowCheckOptions`, which says what the checker decides in this compilation, the marker that a program still needs its proof, and the separate cache keys | The new checker is the only one |
| `past-refusals`, `beside-errors`, `callbacks` and `second` of `GTI_REGION_CHECK` | The same |
| The link comparison in `region_check_linked.cpp` and its records | They either replace the check of the whole program or are removed. Today they admit nothing |

### Proof and comparison code outside the checker

| Code | What it does | Stays |
| --- | --- | --- |
| `NativeRegionProof` and its issue in `frontend.cpp` | Ties an accepted report to the exact MIR it judged. Nothing else can make one | Yes. Its marker, `requiresNativeBorrowProof`, is then always set, so the marker goes |
| `optimizer.cpp` | Refuses marked MIR without its proof, or with that of another program, and hands the proof on | Yes, without the branch for MIR that has none |
| `lowered_program_builder.cpp`, `lowered_program_verifier.cpp`, `mir_optimization_verifier.cpp` | Replay what the optimizer claims from the judged source | Yes, without that branch |
| `mir.cpp`, `mir_program_verifier.cpp` | Leave out the loan checks of the old checker for marked MIR | No: the loan checks go, and with them the choice |
| `verified_macro_unit.cpp`, `mir_constant_evaluator.cpp` | Say what compile-time execution does with marked MIR | The rule stays, the choice goes |
| `driver/compiled_scalar_library.cpp`: `relationPositions` and the checker's name and rules version in a bundle's configuration | A library says which of its functions relate nothing, and which check it passed. A bundle is trusted build output, as an `.rmeta` file is in Rust: a damaged record is refused, a deliberately forged one is not noticed | Yes. Only the names of the modes go |
| `driver/build.cpp`, `driver/build_script.cpp`, `driver/checked_library.cpp`: the entries `region-check.*` of the cache keys | Keep the results of the two checkers apart | `regionRulesVersion` stays in the keys, the modes go |
| `driver/compilation.cpp`: `BuildRegionCheck` and `printRegionCheck` | Report the check beside a build that the old checker decides | `all` stays for compiler developers. The words for comparing go |
| `region_check_linked.cpp`, `region_link_records.h`, and what carries their rows: `application_records.cpp`, `compiled_module_archive.cpp`, `compiled_scalar_library.cpp` (`RegionSelectedNativeUnit`, `matchStagedRegionObjects`), `driver/compilation.cpp` (`bindApplicationRegionLinkSelection`) and `driver/build.cpp` | Compare the rows of the linked objects with the check of the whole program (`records`) | Only if they replace that check. Otherwise all of it goes |
| `scripts/region_check_breaks.py`, `region_place_rules_agree`, the programs in `tests/region_programs` | Show that each rule and each recheck is needed | Yes |
| `scripts/debug/rust_borrow_*.py` | Compare GTI with rustc | Yes. The columns for the old checker go |
| `scripts/debug/borrow_gate.py`, `borrow_replay.py`, `borrow_old_errors.py` and `GTI_REGION_PROOF` | Decide whether the new checker can become the default | No, they go after the switch |

GTI-S2046, GTI-S2060 and GTI-S2084 are not lifetime rules of the old checker.
They decide what a generic callable may return and what a thread may use, and
they stay.
