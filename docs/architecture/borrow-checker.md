# Borrow Checker With Lifetimes

The checker of [RFC 0021](https://github.com/lang-gti-official/rfcs) decides
from MIR and lifetime schemes alone whether a program uses a borrow after what
it borrows has changed or ended. It is the only checker of loans, and no setting
turns it off. `GTI_REGION_CHECK=1` also prints what it decided. This page says
who decides what. The [build notes](build-and-driver.md) cover the caches and
records.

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

## What is left of the time with two checkers

| Part | Why it is still there |
| --- | --- |
| Early lifetime rules GTI-S2017, GTI-S2045 and GTI-S2127 in semantic analysis | They refuse a program before its MIR exists. Each goes by itself, once programs show that this checker refuses the same and that its message is as good |
| The loan walk in `mir.cpp` (`verifyMirLoanState`) | It only says what a debugger can read (`queryMirDebugAvailability`). It decides nothing about a program |
| `dropBorrowRejections` | Some checks of MIR still name a borrow rule. Their errors are dropped, because this checker decides |
| `MirLoan::storedField`, the one note on a loan that this checker takes over (see `body.h`) | Until lowering names the field on the instruction that fills it |
| `requiresNativeBorrowProof`, the marker that a program needs its proof | Lowering always sets it. MIR made by hand in a test has none |
| Stores of checked bodies, macro programs and expansions | None says that this checker judged what it holds, so none is used |
| `past-refusals`, `beside-errors`, `callbacks` and `second` of `GTI_REGION_CHECK`, and the link comparison in `region_check_linked.cpp` | For work on the checker |

### Rules that stay

GTI-S2046, GTI-S2060 and GTI-S2084 are not lifetime rules of a checker of loans.
They decide what a generic callable may return and what a thread may use.
