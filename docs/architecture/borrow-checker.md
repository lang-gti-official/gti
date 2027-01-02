# Borrow Checker With Lifetimes

The checker of [RFC 0021](https://github.com/lang-gti-official/rfcs) decides
from MIR and lifetime schemes alone whether a program uses a borrow after what
it borrows has changed or ended. It is the checker of every build.
`GTI_NATIVE_BORROW_CHECK=0` selects the earlier rules instead, and
`GTI_REGION_CHECK=1` beside it only reports. A program that finds any value of the
first but `0` and `1` stops with a message. This page says who decides what. The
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

### What an object shows when a body runs

Whatever a body counts on is proved for the types at the moment it runs. A
written call proves what the signature declares. A destructor runs without a
call, so whoever ends the object proves the same: what the class says of its
lifetimes, and what the classes of everything in it say. An assignment to a
field can have given the object a borrow since it was made, so the proof of its
constructor is not enough.

`TypeTable::ownedBounds` is the one list for both sides. A destructor counts on
it and on nothing else, and the end of a value proves it. MIR lists the
destructors of a cleanup on its own: `checkOwned` refuses a cleanup with one
that the list does not count, so a new kind of type cannot be forgotten.

| How the object ends | Who proves it |
| --- | --- |
| A variable, temporary, parameter or captured value, on every way out | `end` |
| A member, base, element or payload | The end of the whole value, because the list goes into it |
| Assigned over, also through a reference | `store` |
| Given to a function or container | The call. The function counts on it where it ends the value |
| Behind a reference | Nobody ends it there. Whoever owns it or assigns over it proves it |
| Seen as a base or interface that does not name its class | Whoever makes it one (`asBase`). A lifetime that the new type does not name has to outlive the reference, and has to be `static` for an owner. So nothing that is stored later can be too short for it |
| In the inline storage of an erased value | No such class has a borrow: semantic analysis refuses it there |
| Through a raw pointer, such as `std::destroy_at` | The body that ends it asks for what the class says, from the lifetimes in the pointer's type. Each caller proves that, and so does the end of an object whose destructor does it. Only after a cast to a type without them does the `unsafe` block answer |
| A mutable global | Nobody: it is never destroyed |

The release of a shared owner is not asked. `[[destroys_only(T)]]`, which only the
standard library can write, says that a function ends an object of `T`, or of a class
derived from it, that it gets without its type. It has two meanings:

- What the function runs through a pointer only destroys such an object, so its
  effects on globals are those of these destructors (`destroyers` in globals.cpp).
- Its callers are not asked what the class of `T` says of its lifetimes
  (`showCallables`).

`release_shared` needs the second and runs no pointer itself. `destroy_erased`,
which it calls for a polymorphic class, needs the first; it gets a bare address,
so the second changes nothing there. What the class says was proven when the
object was made, and a handle to a base that does not name a lifetime can only be
had if that one is `static`. Since then nobody could change the lifetimes behind
the counted owner, or whoever did was asked, as below.

Every other function call that writes a type argument, also one in a destructor,
is asked for all lifetimes of it.

A construction does not tie its own type argument to the type parameter of the body
that it is in: `End<F> e{};` alone is accepted for every `F`, and Rust refuses it if
`End` says that `F` outlives `static`. Harm needs a value with a real borrow. Where
that value meets the object, their lifetimes are related, and the need follows that
relation to somebody who can be asked. That also holds for a value that nobody
handed over: `shared_ptr::downcast<D>` makes one from a handle to a base, and
whoever gives something with a borrow to it relates the two.

For the release of a shared owner, an owner is of one of two kinds:

- **It fixes the lifetimes of its contents**, as a cell or a `mut` reference
  does. What its creation proved then holds for good, because nothing that ends
  sooner can be stored.
- **It lets them shorten**, as `std::unique_ptr`, `std::vector` and
  `std::optional` do. Then only the owner itself can change the contents, and
  the operation that ends them or the end of the owner asks again.

`RegionSchemes::solveVariance` decides from the fields which kind a class is, for
each of its lifetimes and type parameters. A type that lets a lifetime shorten and
can be changed through a shared handle would be a hole, with or without a
destructor.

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
  method, both lifetimes have to be the same. For `std::function_ref` this is a
  choice and no safety boundary: it refuses what Rust refuses for `dyn Fn`
  (`hasOtherSignature`). What a class of the user's own hides is decided by its
  fields, as in Rust. So a class with a raw pointer or an erased object has a
  direction if the `std::function_ptr` beside it is in a class of its own. If it
  is a field itself and takes the object too, the rule refuses code that is
  valid in Rust.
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
  type that is computed from others. The same holds for a lifetime of the
  signature. Any other lifetime can end with the body, and whatever `F` stands
  for outlives that. So `vector<F>` can be empty and make room for more
  (`outlastBody`).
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
- One thing is kept from one constant to the next of the same analyzer: what
  the check knows about the names of all declarations (`WrittenTypes`). Its key
  is all that it is made from, compared by value: the list of the declarations,
  the names of the program's variables, and the target.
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

A thread whose task holds a callable is refused with GTI-S2145 whatever it does,
because the checker cannot relate its lifetimes yet.

A collection literal calls `collection_init` and `collection_insert`, which the
program does not write. Both make the collection itself, so their result has
the lifetimes of the class. If they belong to a base of the collection, the
literal is refused with GTI-S2145. Other static members of generic classes do
not exist (GTI-S2039). When they do, a program has to show that the class of
such a call keeps its lifetimes.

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

### Places that ask which checker decides

The stages before the checker should not depend on who checks their result.
Until the old checker is removed, these places do. The tables are the work list
for that removal: take a row, keep what the sixth column says, delete the other
branch, and lower the count. `tests/borrow_mode_questions_test.py` compares the
tables with the source. It fails for a place that is missing and for a count
that is too low or too high, and the sum of all counts may only go down.

"New" is the branch for this checker, "old" the one for the old. A count is how
often the function names the mode, and "-" stands for declarations. A row that
only says "goes" hands the answer on. "Shown by" names a program in
`tests/region_programs` or below `tests`. With the check on, its answer, its
MIR or its error text changes if only this question is answered as for the old
checker. The unit cases that start with `region_` or `native_` came with their
question and were not tried like this.

| File | Function | Count | What differs | Changes | What stays | Shown by |
| --- | --- | --- | --- | --- | --- | --- |
| `semantic_analyzer_impl.h` | `nativeConstants` | 3 | The question itself: this analysis or the request that it works for uses the new checker | accepted programs | The function goes, each caller keeps its new branch | the rows below |
| `semantic_analyzer_impl.h` | `-` | 2 | The flags that hold the answer | nothing by itself | Goes with the function | the rows below |
| `semantic_analyzer_impl.h` | `ConstantSiteScope` | 1 | New: notes which expression asks for a constant, for the place of a refusal | only the error text | New | `constant_not_judged_in_a_requirement` came with it. Not tried apart |
| `semantic_analyzer.cpp` | `setNativeBorrowCheck` | 2 | Sets the flag | nothing by itself | Goes | the rows below |
| `semantic_analyzer.cpp` | `nativeBorrowCheck` | 2 | Returns the flag to `checkEdit` | accepted programs | Goes, see `checkEdit` | see `checkEdit` |
| `semantic_analyzer.cpp` | `freshRequest` | 2 | Hands the flag on | nothing by itself | Goes | the rows below |
| `semantic_analyzer.cpp` | `setProceduralVerificationCache` | 1 | New: keeps no store of verified macro programs, because its proofs do not name the checker that made them | only a cache | New, until a store has keys of its own for this check. Then neither | `region_constants_from_no_saved_expansion` |
| `semantic_body_analysis.cpp` | `resetRequestState` | 2 | Hands the flag on to the constants of a request | nothing by itself | Goes | the rows below |
| `semantic_body_analysis.cpp` | `visitVariableDecl` | 1 | Old: GTI-S2045 for a static field that is initialized with text or an object that borrows, because nothing follows the borrow. New: the check judges it | accepted programs | New, and the diagnostic goes | `static_field_borrows_global_text`, `static_field_borrows_mutable_global_text`, `ui/borrow/static_field_text_of_global` |
| `semantic_constexpr.cpp` | `stagedWorkerFor` | 2 | Hands the flag on | nothing by itself | Goes | the rows below |
| `semantic_constexpr.cpp` | `storedMacroProofs` | 1 | New: uses no stored proof of a macro program | only a cache | New, as for `setProceduralVerificationCache` | `region_constants_from_no_store` |
| `semantic_constexpr.cpp` | `executeStagedConstexpr` | 1 | New: a constant without a judged program is refused, and is not run from its source instead | accepted programs | New. The return before it goes | `constant_not_judged_beside_a_true_concept`, `constant_not_judged_drops_no_overload` |
| `semantic_constexpr.cpp` | `executeStagedConstexprOnce` | 2 | Hands the flag on to the results that a request shares | nothing by itself | Goes | the rows below |
| `semantic_constexpr.cpp` | `executeStagedConstexprOnce` | 2 | New: the program of a constant keeps the signature of what a constant cannot run (`constantSignatures`), so that the check sees all of it | accepted programs | New | `constant_can_reach_a_runtime_constructor`, `constant_lends_to_a_runtime_constructor`, `constant_beside_a_runtime_constructor` |
| `semantic_constexpr.cpp` | `executeStagedConstexprOnce` | 1 | New: says itself that the depth limit was reached, which the source interpreter did before | only the error text | New | `constant_that_could_not_be_judged` |
| `semantic_constexpr.cpp` | `executeStagedConstexprOnce` | 1 | New: judges the program of the constant before it runs | accepted programs | New | `constant_replaces_a_payload_it_read`, `constant_vector_of_views`, `constant_keeps_a_local`, `constant_reads_what_it_overwrote` |
| `semantic_constexpr.cpp` | `executeStagedConstexprOnce` | 1 | New: a constant whose MIR is not valid is an error with the reason | only the error text | New | none found |
| `semantic_constexpr.cpp` | `executeStagedConstexprOnce` | 1 | New: a result that borrows from what the program lacks is a reference that is not constant | only the error text | New | `ui/constexpr/static_borrows/runtime_source` |
| `semantic_constexpr.cpp` | `executeStagedConstexprOnce` | 1 | New: gives that refusal its text, which the old checker gives before the constant runs | only the error text | New | `ui/constexpr/static_borrows/runtime_source` |
| `semantic_constexpr.cpp` | `executeStagedConstexprOnce` | 1 | New: a call that the source does not write is reported at the operand before it | only the error text | New | `ui/constexpr/tryable/runtime_only_has_value` |
| `semantic_constexpr.cpp` | `executeStagedConstexprOnce` | 1 | New: leaves a conformance's own name out of a message | only the error text | New | `ui/constexpr/tryable/runtime_only_take_value`, `runtime_only_take_residual` in the same directory |
| `semantic_flow_analysis.cpp` | `closeConcreteProgramEffects` | 2 | Hands the flag on | nothing by itself | Goes | the rows above |
| `semantic_flow_analysis.cpp` | `runRawResultQuery` | 2 | Hands the flag on | nothing by itself | Goes | the rows above |
| `semantic_lifetime_contracts.cpp` | `validateReturnedReceiverRegion` | 1 | Old: GTI-S2127 for a result taken from a reference that a payload stores, unless it is the only reference and read-only. New: leaves each one to the check | accepted programs | New. `selectedOnlySharedReference` goes with the question | `ui/borrow/payload_reference_returns/two_payloads`, `mutable_payload` in the same directory |
| `semantic_macro.cpp` | `executeProceduralMacro` | 1 | New: uses no stored expansion | only a cache | New, as for `setProceduralVerificationCache`. That function already leaves the store away, so a difference shows only without both | `region_constants_from_no_saved_expansion` |
| `semantic_macro.cpp` | `makeMacroProbe` | 2 | Hands the flag on | nothing by itself | Goes | the rows above |
| `semantic_ownership_analysis.cpp` | `completeBorrowQueryOnce` | 2 | Hands the flag on | nothing by itself | Goes | the rows above |
| `semantic_ownership_analysis.cpp` | `textWithoutOwner` | 1 | New: the text of a call has no owner if the signature says `static` or no input can supply it. Old: only a literal has none | accepted programs | New | `text_of_a_call_in_an_optional` |
| `semantic_preamble.cpp` | `adoptPreambleState` | 2 | Hands the flag on | nothing by itself | Goes | the rows above |
| `semantic_preamble.cpp` | `checkResumed` | 1 | New: analyses the required bodies of a reused library before the program, for a constant that was refused without them | accepted programs | New | none found: `region_constants_missing_body_preamble` came with it and passes either way |
| `semantic_requirement_expressions.cpp` | `unevaluatedExpressionWorker` | 2 | Hands the flag on | nothing by itself | Goes | the rows above |
| `semantic_requirement_expressions.cpp` | `unevaluatedExpressionWorker` | 2 | New: the workers of an editor's question share what the check refused | accepted programs | New | none found: only an editor asks like this |
| `hir_lowering.cpp` | `-` | 1 | The member `constantSignatures` | nothing by itself | Goes: lowering for a constant always works like this | the rows below |
| `hir_lowering.cpp` | `Impl` | 2 | Takes `constantSignatures` from the scope | nothing by itself | Goes | the rows below |
| `hir_lowering.cpp` | `finishConstant` | 1 | Old: the program of a constant with a closure is not valid. New: it is | accepted programs | New | `constant_has_an_object_of_any_class`, `constant_has_a_wrong_closure_body` |
| `hir_lowering.cpp` | `finishConstant` | 1 | Old: names the first closure for the refusal | only the error text | New: the loop over the closures goes | none found |
| `hir_lowering.cpp` | `enqueueClass` | 1 | Old: a constant cannot name a union, a class with a base or virtual functions, or a capability. New: it can, and the evaluator refuses the objects | accepted programs | New: the condition goes | `constant_has_an_enum_of_a_class`, `constant_has_an_object_of_any_class` |
| `hir_lowering.cpp` | `enqueueConstructor` | 1 | New: keeps the signature of a constructor that is not constexpr | accepted programs | New | `constant_makes_an_object_of_a_class_it_names` |
| `hir_lowering.cpp` | `lowerExpression` | 1 | New: finishes the contracts of callable arguments itself, because a constant is lowered before the analysis does it | accepted programs | New | `constant_passes_a_function` |
| `mir_lowering.cpp` | `takeReachablePrefix` | 2 | Verifies the executable part with the rules for the new checker | accepted programs | New, and only one verifier is left to call | `native_verification_context` |
| `mir_lowering.cpp` | `lower` | 1 | New: uses and leaves no stored verification | only a cache | New, until the store has keys of its own for this check | `native_verification_context` |
| `mir_lowering.cpp` | `lowerVerified` | 2 | As in `takeReachablePrefix` | accepted programs | New | `native_verification_context` |
| `mir_lowering.cpp` | `lowerProgram` | 4 | Marks the program: it needs the check's proof, and it was lowered for a constant | accepted programs | The first mark goes, the second asks `stages` alone | `native_verification_context` |
| `mir_body_lowering.cpp` | `-` | 2 | The member that holds the answer | nothing by itself | Goes | the rows below |
| `mir_body_lowering.cpp` | `lowerBody` | 4 | Hands the answer on, twice | nothing by itself | Goes | the rows below |
| `mir_body_lowering.cpp` | `finishBodyVerification` | 1 | Hands the answer on to the verifier of a body | accepted programs | Goes with the loan checks of the verifier | `native_verification_context` |
| `mir_body_lowering.cpp` | `referentParentLoan` | 1 | New: a place behind a temporary's reference field has the temporary's loan as its parent | only the MIR | New | `reference_field_of_temporary` |
| `mir_body_lowering.cpp` | `referentParentLoan` | 1 | New: a place behind a captured reference has the loan of the capture as its parent | only the MIR | New | `closure_names_captured_borrower` |
| `mir_body_lowering.cpp` | `rejectBorrow` | 1 | Old: lowering refuses a borrow that loans cannot follow. New: it does not | accepted programs | New: the function and its calls go | `constructor_store_in_container` |
| `mir_body_lowering.cpp` | `forwardableBaseReferent` | 1 | New: a base may also get a reference to an object that borrows | accepted programs | New: the last condition goes | `base_gets_reference_to_borrowing_object` |
| `mir_body_lowering.cpp` | `joinSharedBindingLoans` | 1 | Old: where two branches meet, only some loans can be joined. New: all | accepted programs | New: `joinable` goes | none found, see below |
| `mir_body_lowering.cpp` | `joinSharedBindingLoans` | 1 | Old: a borrow that one branch adds needs a proof from the flow. New: none | accepted programs | New: `provenJoin` and the prefix flow go | `kept_in_a_branch` |
| `mir_body_lowering.cpp` | `joinRetainedScopes` | 1 | Old: a loan of one branch only is refused unless it is listed. New: it stays | accepted programs | New: `permittedDifference` goes | none found, see below |
| `mir_body_lowering.cpp` | `ensureDropObligation` | 1 | New: the place of a temporary text says that it borrows if the call found an owner | only the MIR | New | `text_of_a_getter_on_a_temporary` |
| `mir_body_lowering.cpp` | `placeForBorrowOrigin` | 1 | New: a global that a returned object borrows has its own type, for each object and not only for a complete set | only the MIR | New | `global_that_a_returned_object_borrows` |
| `mir_body_lowering.cpp` | `placeForValue` | 1 | New: the receiver of `pointer->method` is what the pointer names. Old: no valid MIR | only the MIR | New | `raw_method_keeps_argument` |
| `mir_body_lowering.cpp` | `placeForValue` | 1 | New: a reference field behind a raw pointer is read. Old: refused, because nothing would notice a borrow that ended | only the MIR | New | `reference_field_through_a_raw_pointer` |
| `mir_body_lowering.cpp` | `argumentOperand` | 1 | New: a closure lends a field of a captured object through a loan of its own | only the MIR | New | `closure_lends_field_of_capture` |
| `mir_body_lowering.cpp` | `prepareCallInput` | 1 | New: a temporary made from text that no loan names may be the receiver of a call. Old: no valid MIR | only the MIR | New | `text_of_a_getter_in_an_optional` |
| `mir_body_lowering.cpp` | `temporaryBorrowOperand` | 1 | The same for the borrow of that receiver | only the MIR | New | `text_of_a_getter_in_an_optional` |
| `mir_body_lowering.cpp` | `temporaryFieldOwner` | 1 | New: also finds the single owner of a temporary whose type is not the one of the place | only the MIR | New | `method_of_temporary_reference_field` |
| `mir_body_lowering.cpp` | `canonicalBorrowSource` | 1 | New: a field of a temporary is its own storage, not a part of what it borrows | only the MIR | New | `field_of_temporary_as_argument` |
| `mir_body_lowering.cpp` | `projectBorrowFields` | 1 | New: a closure only reads through a `mut` reference in an object that it captured to read | only the MIR | New | `closure_reads_captured_mut_payload` |
| `mir_body_lowering.cpp` | `borrowsCarrierStorage` | 1 | New: also for an enum that borrows. Old: names what the payload borrows | only the MIR | New | `constructor_stores_enum_payload`, `emplace_back_borrowing_alternative` |
| `mir_body_lowering.cpp` | `emitCall` | 1 | New: a returned reference without a known owner gets a loan on the address. Old: no valid MIR | only the MIR | New | `accessor_of_a_matched_payload` |
| `mir_body_lowering.cpp` | `emitCall` | 1 | Old: lowering stops if the result and the accessor note different owners | accepted programs | New: the condition goes | `views_of_elements_returned` |
| `mir_body_lowering.cpp` | `emitCall` | 1 | New: a borrow of a plain field does not note what the rest of the object borrows | only the MIR | New | `enum_local_borrows_plain_field` |
| `mir_body_lowering.cpp` | `emitCall` | 1 | New: a text result with a loan is marked as one that borrows | only the MIR | New | `text_of_a_getter_on_a_temporary` |
| `mir_body_lowering.cpp` | `emitCall` | 1 | New: each class and enum result of a call that can fail exists on success only. Old: a list of text views has no failure path | only the MIR | New | `project/native_borrow_list_results` |
| `mir_body_lowering.cpp` | `endSemanticLoans` | 1 | Old: lowering stops at the end of a loan that is not active. New: nothing to end | accepted programs | New: the rejection after it goes | `caller_answers_for_span_temporary_record`, `ui/borrow/closure_call_stored_argument_escape`: another text |
| `mir_body_lowering.cpp` | `normalizeSemanticLoanState` | 1 | The same at the end of a branch | accepted programs | New: the rejection after it goes | none found, see below |
| `mir_body_lowering.cpp` | `referenceOperand` | 1 | New: a reference field behind a call result keeps the address of the result | only the MIR | New | `reference_field_of_nested_element` |
| `mir_body_lowering.cpp` | `referenceOperand` | 1 | New: a place behind a temporary's reference field is selected through the temporary | only the MIR | New | `reference_field_of_temporary` |
| `mir_body_lowering.cpp` | `referenceOperand` | 1 | Old: a returned reference to an object needs a note of what the object borrows | accepted programs | New: the condition goes | none found, see below |
| `mir_body_lowering.cpp` | `markStoredCarrierBorrow` | 1 | New: a copied parameter that the constructor names again keeps its loan | only the MIR | New | `closure_names_captured_borrower` |
| `mir_body_lowering.cpp` | `lowerVariable` | 1 | Old: a variable that borrows and has no loan needs a known form of copy | accepted programs | New: the condition goes | none found, see below |
| `mir_body_lowering.cpp` | `lowerReturn` | 1 | Old: a returned reference needs a proof that it comes from the declared supplier | accepted programs | New: the proof and the rejection go, the `else` stays | `constructor_store_in_container` |
| `mir_body_lowering.cpp` | `lowerReturn` | 1 | New: returns the reference that a selected object stores, not the object | only the MIR | New | `stored_reference_of_a_selected_object_ok` |
| `mir_body_lowering.cpp` | `lowerReturn` | 1 | New: a local reference to what a temporary stores gets a loan of its own at the return | only the MIR | New | `returned_local_names_stored_reference` |
| `mir_body_lowering.cpp` | `lowerReturn` | 1 | Old: refuses a reference into a local object as a result taken from the receiver. New: left to the check | accepted programs | New: the condition goes | none found, see below |
| `mir_body_lowering.cpp` | `lowerReturn` | 1 | Old: a returned copy with several owners needs a known form | accepted programs | New: the condition goes | none found, see below |
| `optimizer.cpp` | `run` | 16 | New: needs the proof of exactly this program, hands it on, and verifies with the rules for the new checker. Old: verifies with the loan rules | accepted programs | New. The branches for a program without a proof go | `native_verification_context` |
| `optimization/pass.cpp` | `verifyEditedProgram` | 1 | Hands the answer on to the verifier | accepted programs | Goes with the loan checks of the verifier | see `mir_program_verifier.cpp` |
| `frontend.cpp` | `-` | 1 | The flag of a library analysis that is built apart | nothing by itself | Goes | the rows above |
| `frontend.cpp` | `run` | 2 | Hands the flag on to that analysis | nothing by itself | Goes | the rows above |
| `frontend.cpp` | `Frontend` | 4 | New: a complete analysis that keeps the proof and uses no stored body, instance, expression or verification | only a cache | New, until the stores have keys of their own for this check. The slow builds come from here in part | see `needsFreshAnalysis` |
| `frontend.cpp` | `checkExpanded` | 6 | Two keys of the library analysis that is used again, and the flag for it | only a cache | The keys lose the name of the checker, the flag goes | `region_constants_missing_body_preamble` |
| `frontend.cpp` | `lowerHir` | 1 | Old: takes the interfaces of packages instead of their bodies | only a cache | New, until a package carries what this check needs | none found |
| `frontend.cpp` | `verifyLowering` | 12 | New: lowers and verifies with the rules for this checker. If the MIR is not valid, the old checker runs once more to word the error | accepted programs | New. The second run (`explainInvalid`) has to go before the old checker can: some errors get their text only there | none found |
| `frontend.cpp` | `verifyLowering` | 4 | New: judges the program and reports the errors. It looks at the whole program, and not at a part that is lowered first | accepted programs | New | every program in `refuse` |
| `frontend.cpp` | `verifyLowering` | 1 | New: refuses a build that also has an observer, which could change what was judged | accepted programs | New, without the setting | none found |
| `frontend.cpp` | `retainNativeRegionProof` | 5 | New: verifies the final pair and issues the proof | accepted programs | New, without the setting | `native_verification_context` |
| `frontend.cpp` | `judgeWithImports` | 6 | New: judges an open file once more with the bodies of its imports if they decide its errors. The rules of its lowering and the hints of its errors are those of `verifyLowering` | errors in an editor | New, without the setting | `region_imported_bodies_and_the_proof` |
| `frontend.cpp` | `checkEdit` | 1 | Old: an edit of one body is judged by itself. New: the full analysis has to answer | only a cache | New, until the check can judge one body of an open document. The editor is slower until then | `tests/lsp/diagnostics/edited_body_lifetime_check.jsonl` |

Some questions could go before the old checker does. For the rows in
`mir_body_lowering.cpp` that say "none found, see below", 1649 test programs
got the same answer, text and MIR with the check on and the old condition: all
of `tests/region_programs` and `tests/ui/constexpr`, and 436 of
`tests/ui/borrow`. So the new checker may need no exception there. Run the
whole suite with the check on before you remove one.

Two other rows need work before their old branch can go. `explainInvalid` in
`verifyLowering` runs the old checker to word an error, and `checkEdit` has no
other way yet to answer an edit quickly.

For the verifiers, the proof and the driver, one row is enough. The tables
above say what stays of them.

| File | Count | What asks | What stays |
| --- | --- | --- | --- |
| `mir.cpp` | 61 | Whether the loan checks of a body run, which forms of a loan are allowed, and that marked MIR is verified only by who holds the proof | The loan checks go, and the structural checks stay. Then no function takes the answer |
| `mir_program_verifier.cpp` | 46 | The same for the whole program: of the questions to a program, 8 allow a form that only the new lowering writes, 3 leave out loan checks, 2 choose how failure edges are checked, 4 ask for the proof, and 4 allow a signature alone in a program that was lowered for a constant | A form that is allowed stays without the question, a loan check goes. The 4 for a constant stay |
| `mir_native_verification.h` | 14 | The type that stands for the answer, and the functions that take it | Goes, with `delegateBorrowRejections` |
| `mir_storage_effects.cpp` | 21 | Judges stores to persistent storage in both modes, for marked MIR only with the proof | Stays without the question |
| `mir_storage_effects.h` | 9 | Parameters for that | Go |
| `mir_borrow_audits.h` | 3 | The same | Go |
| `mir_borrow_audit_diagnostics.cpp` | 3 | The same | Goes |
| `mir_borrow_audit_diagnostics.h` | 3 | The same | Go |
| `mir_verification_support.h` | 5 | The same | Go |
| `mir_verification_queries.h` | 3 | Lets a test ask about places with the proof. The compiler never passes it | Goes |
| `mir_optimization_verifier.cpp` | 14 | Both programs of an optimization have to agree on the mark | Goes: there is one kind of program |
| `mir_thread_local.cpp` | 1 | New: a thread-local text may come from a call, and the check refuses one that ends. Shown by `thread_local_text_of_a_call` | New, without the question |
| `mir_constant_evaluator.cpp` | 8 | Old: verifies a program and runs it. New: runs only what the check accepted, and asks about objects that no constant supports when it meets them | New. `StagedMirProgram::lower` goes, `lowerNative` stays |
| `mir_body_verification_key.cpp` | 4 | The identity of a macro program names the checker | Stays as long as a store can hold results of the old one |
| `mir_staged_program_codec.cpp` | 4 | A marked program is never written to a store | Stays until the format can carry the mark |
| `native_region_proof.cpp` | 12 | Issues and uses the proof, only for marked MIR | Stays without the question |
| `lowered_program_builder.cpp` | 20 | Checks the optimized program against the proof. Old: against the loan rules | The branches for a program without a proof go |
| `lowered_program_verifier.cpp` | 9 | The same | The same |
| `include/gti/mir.h` | 6 | The two marks of a program | The first goes |
| `include/gti/mir_lowering.h` | 4 | The member of `MirLowerer` that holds the answer | Goes |
| `include/gti/semantic_analyzer.h` | 2 | Sets and returns the answer | Go |
| `include/gti/hir.h` | 1 | `constantSignatures` | Goes |
| `include/gti/frontend.h` | 8 | The setting, and that code is made only of a program with its proof | The setting goes, the proof stays |
| `include/gti/optimization/pass.h` | 5 | Hands the answer on to the verifier. Two of them let tests do the same | Goes |
| `include/gti/optimizer.h` | 3 | Carries the proof | Stays, and is then always there |
| `include/gti/native_region_proof.h` | 2 | The proof | Stays |
| `include/gti/lowered_program.h` | 1 | Carries the proof | Stays |
| `include/gti/lowered_program_builder.h` | 3 | Takes the proof | Stays |
| `include/gti/driver/compilation.h` | 9 | Carries the setting through the driver | Goes, except for a report |
| `include/gti/driver/build_script.h` | 3 | The same | The same |
| `driver/compilation.cpp` | 11 | New: takes package and application bodies from source, and asks for missing definitions | New, until a package carries what this check needs |
| `driver/build.cpp` | 8 | The keys of the cache name the checker. A report uses no earlier result | `regionRulesVersion` stays in the keys, the names of the checkers go |
| `driver/build_script.cpp` | 10 | The same for build scripts | The same |
| `driver/checked_library.cpp` | 2 | The same for libraries | The same |
| `driver/compiled_scalar_library.cpp` | 5 | The same for bundles, and the records to compare | The same |
| `cli/main.cpp` | 5 | Names the targets that a stopped build did not reach, for a report | Goes with the report |

### Rules that stay

GTI-S2046, GTI-S2060 and GTI-S2084 are not lifetime rules of the old checker.
They decide what a generic callable may return and what a thread may use, and
they stay.
