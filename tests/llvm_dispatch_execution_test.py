#!/usr/bin/env python3
"""Execute the bounded static-local dispatch slice and reject object transfers.

The default cost fixture is correctness-only. Opt-in --measure EVIDENCE prepares
artifacts and stops; --measure-review REVIEW --measure-host-plan PLAN resumes
only after independent artifact review and an approved platform host window.
Neither path infers allocation counts from source shape or process RSS.
The verified constructor-state plan and explicit destructor IDs establish the
positive traces. Virtual observations during destruction/rollback remain
rejections pending an explicit backend-neutral phase contract. No C++ result
defines that missing contract, and no proposed phase trace is accepted here.
The nested mutable-reference chain is source/MIR-valid and native-required;
existing C++ text-vocabulary rejections are recorded, not counted as passes.
The isolated generated copy through a Loan also retains its precise C++20/23
rejections while requiring verified source/MIR and native O0-O3 execution.
"""

import argparse
from dataclasses import asdict, dataclass
from datetime import datetime, timezone
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

from backend_execution import Endpoint, execute
from backend_modes import cpp_modes
from llvm_case_context import CaseContext
from llvm_evidence_manifest import build_context_sidecar, build_manifest


# The C++ comparators. The default correctness gate runs them only when the
# backend policy selects the C++ backend (tests/backend_modes.py); every
# case's LLVM observables are checked against its own independent expectation.
CPP_COMPARATORS = (
    Endpoint("cpp", "O3", "c++20"),
    Endpoint("cpp", "O3", "c++23"),
)
CPP_ENDPOINTS = CPP_COMPARATORS if cpp_modes() else ()

ENDPOINTS = (
    *CPP_ENDPOINTS,
    Endpoint("llvm", "O0"),
    Endpoint("llvm", "O3"),
)

SUCCESS_FILES = {
    "static-dispatch": "tests/fixtures/llvm_dispatch_execution.gti",
    "fresh-hierarchy-transfer": "tests/fixtures/llvm_dispatch_fresh_transfer.gti",
    "fresh-hierarchy-copy-view": "tests/fixtures/llvm_dispatch_fresh_copy_view.gti",
    "inline-hierarchy-fields": "tests/fixtures/llvm_dispatch_inline_fields.gti",
    "hierarchy-reference-results": "examples/llvm/borrowed-hierarchy-owners.gti",
    "nested-hierarchy-transfer": "examples/llvm/nested-hierarchy-transfer.gti",
    "dispatch-cost-correctness": "tests/fixtures/llvm_dispatch_execution_cost.gti",
    "shipped-example": "examples/llvm/inheritance-and-dispatch.gti",
    "polymorphic-owners": "tests/fixtures/llvm_dispatch_polymorphic_owners.gti",
    "virtual-signatures": "tests/fixtures/llvm_dispatch_virtual_signatures.gti",
    "fresh-publication": "tests/fixtures/llvm_dispatch_fresh_publication.gti",
    "inline-slots": "tests/fixtures/llvm_dispatch_inline_slots.gti",
    "owned-transfers": "tests/fixtures/llvm_dispatch_owned_transfers.gti",
    "consuming-receivers": "tests/fixtures/llvm_dispatch_consuming_receivers.gti",
    "closure-models": "tests/fixtures/llvm_dispatch_closure_models.gti",
    "abstract-phases": "tests/fixtures/llvm_dispatch_abstract_phases.gti",
    "temporary-receivers": "tests/fixtures/llvm_dispatch_temporary_receivers.gti",
    "replacements": "tests/fixtures/llvm_dispatch_replacements.gti",
    "hierarchy-arrays": "tests/fixtures/llvm_dispatch_hierarchy_arrays.gti",
    # A field default's closure is lowered by each body running that default;
    # its instances agree on captures, so the model relocates into its slot.
    "field-default-closure-former-reject": "tests/fixtures/constructor_callback_field.gti",
    "program-storage": "tests/fixtures/llvm_dispatch_program_storage.gti",
    "shared-polymorphic-owners": "tests/fixtures/llvm_dispatch_shared_owners.gti",
    "lifecycle-phases": "tests/fixtures/llvm_dispatch_lifecycle_phases.gti",
    "generated-empty-former-reject": "tests/fixtures/llvm_dispatch_generated_empty.gti",
    "hierarchy-payloads": "tests/fixtures/llvm_dispatch_hierarchy_payloads.gti",
    "owned-base-arguments": "tests/fixtures/llvm_owned_base_arguments.gti",
    "reference-base-arguments": "tests/fixtures/llvm_reference_base_arguments.gti",
    "payload-moves": "tests/fixtures/llvm_dispatch_payload_moves.gti",
    "borrowed-carriers": "tests/fixtures/llvm_dispatch_borrowed_carriers.gti",
    "moved-carriers": "tests/fixtures/llvm_dispatch_moved_carriers.gti",
    "virtual-text-relays": "tests/fixtures/llvm_dispatch_virtual_text_relays.gti",
    "selected-relays": "tests/fixtures/llvm_dispatch_selected_relays.gti",
    "returned-siblings": "tests/fixtures/llvm_dispatch_returned_siblings.gti",
    "exchanged-transfers": "tests/fixtures/llvm_dispatch_exchanged_transfers.gti",
    "upcast-carriers": "tests/fixtures/llvm_dispatch_upcast_carriers.gti",
}

# Sources that start threads compile under the concurrent execution profile.
CONCURRENT_CASES = frozenset({"thread-local-hierarchy-storage"})

LLVM_TRANSFER_ENDPOINTS = tuple(Endpoint("llvm", level) for level in ("O0", "O1", "O2", "O3"))
TRANSFER_ENDPOINTS = (
    *CPP_ENDPOINTS,
    *LLVM_TRANSFER_ENDPOINTS,
)

CPP_LIMITATIONS = {
    "hierarchy-reference-results": "verified MIR body is outside the complete C++ text vocabulary for '::__gti_program::__gti_entry'",
    "owner-reference-failure": "verified MIR body is outside the complete C++ text vocabulary for '::__gti_program::__gti_std::__gti_inst_718ceee65db96f7cff8e72a9aaae2e81296e2c764a42fcd20b2065657b3b2946_make_unique'",
    "owner-failure-before-reference": "verified MIR body is outside the complete C++ text vocabulary for '::__gti_program::__gti_std::__gti_inst_9b4fd897cb8f33db86aa01a47e6bff940990cacf41954d99f2fab99265c14d9c_make_unique'",
    "shared-owner-reference": "wrapping atomic read-modify-write",
    "shared-polymorphic-owners": "wrapping atomic read-modify-write",
    "inline-hierarchy-fields": "verified MIR body is outside the complete C++ text vocabulary for '::__gti_program::__gti_entry'",
    "inline-field-virtual-failure": "verified MIR body is outside the complete C++ text vocabulary for '::__gti_program::__gti_entry'",
    "inline-field-constructor-rollback": "verified MIR body is outside the complete C++ text vocabulary for '::__gti_program::__gti_entry'",
    "borrowed-mut-reference-chain": "outside the complete C++ text vocabulary",
    "fresh-hierarchy-copy-view": "generated copy/move construction lacks the complete generic destination and cleanup schedule",
    "owned-base-arguments": "outside the complete C++ text vocabulary",
    "reference-base-arguments": "outside the complete C++ text vocabulary",
}

# Known C++-backend divergences, not oracle evidence (ADR 031: C++ is not an
# oracle for a shape it does not represent correctly). The C++ backend runs
# GTI cleanup while the C++ object is still whole, so a base destructor or a
# constructor rollback dispatches to the most-derived override, into destroyed
# or unconstructed state. The owner selected the destructor's own class
# (2026-10-27); LLVM must produce each case's independent expected value. The
# divergent C++ result is pinned so that a C++ fix is reviewed here.
CPP_DIVERGENCES = {
    "lifecycle-phases": (2, ""),
    "lifecycle-phase-rollback": (70, "GTI-R0014"),
    "lifecycle-phase-wrong-cleanup": (70, "GTI-R0014"),
    "cleanup-helper-cycle-base-phase-former-reject": (1, ""),
}

SUCCESS_SOURCES = {
    # Verbatim former llvm_scalar_execution_test.py "polymorphic-owner"
    # rejection. Its removal there follows actual native O0/O3 success here.
    "fresh-local-virtual-call": "class Owner { public: virtual int read() { return 0; }  public: Owner() = default; }; int main() { Owner value{}; return value.read(); }",
    "nonobserving-cleanup-helper-cycle": """mut int observed = 0;
class Numeric {
  int value = 7;
public:
  Numeric() {}
  virtual int read() { return this.value; }
  int payload() { return this.value; }
  static int first(Numeric& value, int remaining) {
    if (remaining == 0) { return value.payload(); }
    return Numeric::second(value, remaining - 1);
  }
  static int second(Numeric& value, int remaining) {
    return Numeric::first(value, remaining);
  }
  ~Numeric() { observed = Numeric::first(this, 2); }
};
int main() { { Numeric value{}; } return observed == 7 ? 0 : 1; }
""",
    "scalar-state-virtual-control": """class Plain {
public:
  mut int value;
  Plain() : value(1) {}
  virtual int read() { return this.value; }
};
int main() { Plain first{}; return first.read() - 1; }
""",
}

ALIAS_ANCHOR = "mut Leaf value{7};"

ROLLBACK_MAIN = """// DISPATCH_LIFECYCLE_MAIN
int main() {
  expected_cleanup = 1221;
  Guard guard{};
  Leaf value{0};
  return 0;
}
"""

PLAIN = """class Plain {
public:
  mut int value;
  Plain() : value(1) {}
  virtual int read() { return this.value; }
};
"""

SUCCESS_SOURCES_CYCLE = """mut int observed = 0;
class Numeric {
  int value = 7;
public:
  Numeric() {}
  virtual int read() { return this.value; }
  int payload() { return this.value; }
  static int first(Numeric& value, int remaining) {
    if (remaining == 0) { return value.payload(); }
    return Numeric::second(value, remaining - 1);
  }
  static int second(Numeric& value, int remaining) {
    return Numeric::first(value, remaining);
  }
  ~Numeric() { observed = Numeric::first(this, 2); }
};
int main() { { Numeric value{}; } return observed == 7 ? 0 : 1; }
"""

TRANSFER_SUCCESS_SOURCES = {
    # Verbatim former rejections. Their normal exit1 is successful execution of
    # these source contracts, not a failed runtime check or a rewritten oracle.
    "generated-copy-former-reject": (PLAIN + "int main() { Plain first{}; Plain second = first; return second.read(); }\n", 1),
    "generated-move-former-reject": (PLAIN + "int main() { mut Plain first{}; Plain second = std::move(first); return second.read(); }\n", 1),
    "fresh-copy-former-cli-control": ("class Owner { public: virtual int read() { return 0; }  public: Owner() = default; }; int main() { Owner value{}; Owner copied = value; return copied.read(); }\n", 0),
    "nested-object-former-reject": (PLAIN + "struct Wrapper { Plain value = Plain();  public: Wrapper() = default; };\nint main() { Wrapper value{}; return value.value.read(); }\n", 1),
    "fresh-value-argument-former-reject": (PLAIN + "void take(Plain value) {}\nint main() { take(Plain()); return 0; }\n", 0),
    "fresh-return-former-reject": (PLAIN + "Plain make() { return Plain(); }\nint main() { Plain value = make(); return value.read(); }\n", 1),
    # Verbatim former rejection: a moved borrow carrier relocates as the
    # addresses it holds (owner decision 2026-10-28).
    "moved-borrow-carrier-former-reject": ("""interface Gauge { int read(); };
class Scaled : public Gauge {
  int value;
  int& scale;
public:
  Scaled(int value, int& scale) : value(value), scale(scale) {}
  int read() override { return this.value * this.scale; }
};
int main() { int scale = 3; Scaled first{2, scale}; Scaled moved = std::move(first); return moved.read(); }
""", 6),
    "local-return-former-reject": (PLAIN + "Plain make() { Plain local{}; return local; }\nint main() { Plain value = make(); return value.read(); }\n", 1),
    # An abstract phase that nothing observes installs no pure state.
    "pure-active-phase-former-reject": ("""class Base {
public:
  Base() {}
  virtual int read() = 0;
};
class Derived : public Base {
public:
  Derived() : Base() {}
  int read() override { return 1; }
};
int main() { Derived value{}; return value.read(); }
""", 1),
    # A destructor of a class nothing derives from runs under the object's
    # own complete state, so its dispatch observes nothing ambiguous.
    "destructor-virtual-observation-former-reject": ("""class Observed {
public:
  Observed() {}
  virtual int read() { return 1; }
  ~Observed() { int observed = this.read(); }
};
int main() { Observed value{}; return value.read() - 1; }
""", 0),
    "destructor-helper-observation-former-reject": ("""class Observed {
public:
  Observed() {}
  virtual int read() { return 1; }
  int observe() { return this.read(); }
  ~Observed() { int observed = this.observe(); }
};
int main() { Observed value{}; return value.read() - 1; }
""", 0),
    "read-borrow-cleanup-observation-former-reject": ("""class Observed {
public:
  Observed() {}
  virtual int read() { return 1; }
  static int through(Observed& value) { return value.read(); }
  ~Observed() { int observed = Observed::through(this); }
};
int main() { Observed value{}; return 0; }
""", 0),
    "mut-borrow-cleanup-observation-former-reject": ("""class Observed {
public:
  mut int value = 0;
  Observed() {}
  virtual void touch() mut { this.value += 1; }
  static void through(mut Observed& value) { value.touch(); }
  ~Observed() { Observed::through(this); }
};
int main() { Observed value{}; return 0; }
""", 0),
    "owned-destructor-observation-former-reject": ("""import std.memory;
class Observed {
public:
  Observed() {}
  virtual int read() { return 1; }
  ~Observed() { int observed = this.read(); }
};
int main() { auto owner = std::make_unique<Observed>(); return owner->read() - 1; }
""", 0),
    "cleanup-helper-cycle-observation-former-reject": (SUCCESS_SOURCES_CYCLE.replace(
        "return value.payload();", "return value.read();"), 0),
    # A constructor publishing an interface reference field stores the view.
    "stored-interface-reference": ("""interface Widget { int width(); };
class Button : public Widget {
  int size;
public:
  Button(int size) : size(size) {}
  int width() override { return this.size; }
};
class Measurer {
  Widget& target;
public:
  Measurer(Widget& target) : target(target) {}
  int twice() { return this.target.width() * 2; }
};
int main() {
  Button button = Button(7);
  Measurer measurer = Measurer(button);
  return measurer.twice() == 14 ? 0 : 1;
}
""", 0),
    # Copy assignment of a complete inert polymorphic object.
    "assignment-former-reject": (PLAIN + "int main() { mut Plain first{}; Plain second{}; first = second; return first.read(); }\n", 1),
    "array-former-reject": (PLAIN + "int main() { Plain values[1] = {Plain()}; return values[0].read(); }\n", 1),
    "global-former-reject": (PLAIN + "Plain value{};\nint main() { return value.read(); }\n", 1),
    "thread-local-former-reject": (PLAIN + "thread_local Plain value{};\nint main() { return value.read(); }\n", 1),
    "thread-local-copy-former-reject": (PLAIN + "Plain global{};\nthread_local Plain copy = global;\nint main() { return copy.read(); }\n", 1),
    # A function pointer field's generated copy is its code address: a
    # polymorphic object holding one copies into a local, a unique owner and
    # a by-copy capture with the generated logical-field copy.
    "function-pointer-field-copies": ("""import std.functional;
import std.memory;
interface Action { int64_t fire(int64_t x); };
using Step = std::function_ptr<int64_t(int64_t)>;
int64_t triple(int64_t x) { return x * 3; }
int64_t square(int64_t x) { return x * x; }
class Button : public Action {
  Step on_fire;
public:
  Button(Step on_fire) : on_fire(on_fire) {}
  int64_t fire(int64_t x) override { return this.on_fire(x); }
};
int main() {
  Button first = Button(Step(triple));
  Button copied = first;
  Action& view = copied;
  std::unique_ptr<Action> owner = std::upcast_unique<Action, Button>(std::make_unique<Button>(Button(Step(square))));
  auto captured = [first]() -> int64_t { return first.fire(int64_t(5)); };
  return view.fire(int64_t(2)) == 6 && owner->fire(int64_t(3)) == 9 && captured() == 15 ? 0 : 1;
}
""", 0),
    "global-copy-former-reject": (PLAIN + "Plain global{};\nint main() { Plain copy = global; return copy.read(); }\n", 1),
    # A moved owned local with active cleanup leaves through the return edge.
    "returned-owned-move": ("""mut int dropped = 0;
class Owned {
  int id;
public:
  Owned(int id) : id(id) {}
  ~Owned() { dropped = dropped * 10 + this.id; }
  virtual int read() { return this.id; }
};
Owned relay(Owned value) {
  mut Owned local = std::move(value);
  return std::move(local);
}
int main() {
  {
    Owned kept = relay(Owned(4));
    if (kept.read() != 4 || dropped != 0) { return 1; }
  }
  return dropped == 4 ? 0 : 2;
}
""", 0),
    # Restoring swap and exchange of complete locals of a polymorphic class
    # that nothing derives from relocate whole objects; the rule against
    # exchanging a polymorphic base does not reach them.
    "complete-polymorphic-swap": ("""import std.memory;
import std.utility;
interface Shape { int area(); };
class Gauge : public Shape {
  int side;
  std::unique_ptr<int> label;
public:
  Gauge(int side) : side(side), label(std::make_unique<int>(side + 1)) {}
  int code() { return *this.label; }
  int area() override { return this.side * this.side; }
};
int main() {
  mut Gauge first = Gauge(2);
  mut Gauge second = Gauge(3);
  std::swap(first, second);
  Shape& view = first;
  if (view.area() != 9 || second.area() != 4 || first.code() != 4) { return 1; }
  Gauge old = std::exchange(first, Gauge(5));
  Shape& again = first;
  return again.area() == 25 && old.area() == 9 && old.code() == 4 ? 0 : 2;
}
""", 0),
    # A function-pointer handle field is one code address: a polymorphic class
    # holding one copies it as bytes into a unique owner of its interface.
    "function-pointer-fields": ("""import std.memory;
import std.functional;
interface Action { int64_t fire(int64_t x); };
using Callback = std::function_ptr<int64_t(int64_t)>;
int64_t triple(int64_t x) { return x * 3; }
int64_t square(int64_t x) { return x * x; }
class Button : public Action {
  Callback on_fire;
  int64_t presses;
public:
  Button(Callback on_fire, int64_t presses) : on_fire(on_fire), presses(presses) {}
  int64_t fire(int64_t x) override { return this.on_fire(x) + this.presses; }
};
int main() {
  Button local = Button(Callback(triple), int64_t(1));
  std::unique_ptr<Action> owner =
      std::upcast_unique<Action, Button>(std::make_unique<Button>(Button(Callback(square), int64_t(2))));
  std::unique_ptr<Action> moved = std::move(owner);
  return local.fire(int64_t(2)) == 7 && moved->fire(int64_t(3)) == 11 ? 0 : 1;
}
""", 0),
    "heap-polymorphic-owner-former-reject": ("""import std.memory;
mut int dropped = 0;
class HeapValue {
  int value;
public:
  HeapValue(int value) : value(value) {}
  ~HeapValue() { dropped += this.value; }
  virtual int read() { return this.value; }
};
int main() {
  { auto owner = std::make_unique<HeapValue>(7);
    if (owner->read() != 7) { return 1; }
  }
  return dropped == 7 ? 0 : 2;
}
""", 0),
}


def owned_base(prefix: str, held: str, argument: str, check: str,
               member: str = "", derived_member: str = "") -> str:
    """A derived constructor forwarding an owned value to its base constructor.

    These were UnstagedBaseInitializer rejection controls until MIR staged
    owned base arguments as prepared parameters; `check` reads the base."""
    return f"""{prefix}class Base {{
public:
  {held} held;
  Base({held} value) : held(std::move(value)) {{}}
  {member}
}};
class Derived : public Base {{
public:
  Derived({held} value) : Base(std::move(value)) {{}}
  {derived_member}
}};
int main() {{
  Derived value{{{argument}}};
  return {check} ? 0 : 1;
}}
"""


# MIR stages an owned base argument, moved in or created in place, as a
# prepared parameter that InitializeBase alone hands to the base constructor.
# The C++ backend does not represent that staging, so these stay LLVM-only.
OWNED_BASE_CPP_LIMITATION = "outside the complete C++ text vocabulary"

OWNED_BASE_SOURCES = {
    "owned-base-passive-move": """struct Counter {
  int count;
  Counter(int count) : count(count) {}
};
struct Holder<T> {
  T value;
  Holder(T value) : value(std::move(value)) {}
};
struct Derived<T> : public Holder<T> {
  Derived(T value) : Holder<T>(std::move(value)) {}
};
int main() { Derived<Counter> held{Counter(42)}; return held.value.count - 42; }
""",
    "owned-base-text": owned_base(
        "import std.string;\n", "std::string", 'std::string("ann")',
        'value.held.size() == std::size_t(3) && value.held.starts_with("ann")'),
    "owned-base-virtual": owned_base(
        "import std.string;\n", "std::string", 'std::string("ann")',
        'value.held.starts_with("ann") && read(value) == 2',
        member="virtual int tag() { return 1; }",
        derived_member="int tag() override { return 2; }").replace(
            "int main() {", "int read(Base& base) { return base.tag(); }\nint main() {"),
    "owned-base-vector": owned_base(
        "import std.vector;\n", "std::vector<int>", "three()",
        "value.held.size() == std::size_t(3) && value.held[std::size_t(2)] == 6").replace(
            "int main() {", "std::vector<int> three() {\n  mut std::vector<int> values{};\n"
            "  values.push_back(4);\n  values.push_back(5);\n  values.push_back(6);\n"
            "  return values;\n}\nint main() {"),
    "owned-base-unique": owned_base(
        "import std.memory;\n", "std::unique_ptr<int>", "std::make_unique<int>(9)",
        "value.held != nullptr && *value.held == 9"),
    "owned-base-cleanup": """mut int drops = 0;
class Noisy {
public:
  int id;
  Noisy(int id) : id(id) {}
  ~Noisy() { drops += 1; }
};
class Base {
public:
  Noisy held;
  Base(Noisy value) : held(std::move(value)) {}
};
class Derived : public Base {
public:
  Derived(Noisy value) : Base(std::move(value)) {}
};
int main() {
  {
    Derived value{Noisy(3)};
    if (value.held.id != 3 || drops != 0) { return 1; }
  }
  return drops == 1 ? 0 : 2;
}
""",
    # The form d21f4ec3f did not control: owned arguments created in the base
    # initializer itself, as a temporary or a call result.
    "owned-base-fresh": """import std.string;
mut int drops = 0;
class Noisy {
public:
  int id;
  Noisy(int id) : id(id) {}
  ~Noisy() { drops += 1; }
};
Noisy make(int id) { return Noisy(id); }
class Base {
public:
  Noisy first;
  std::string text;
  Base(Noisy first, std::string text) : first(std::move(first)), text(std::move(text)) {}
};
class Temporary : public Base {
public:
  Temporary() : Base(Noisy(3), std::string("ann")) {}
};
class Called : public Base {
public:
  Called(int id) : Base(make(id), std::string("bob")) {}
};
int main() {
  {
    Temporary first{};
    Called second{4};
    if (first.first.id != 3 || !first.text.starts_with("ann") ||
        second.first.id != 4 || !second.text.starts_with("bob") || drops != 0) { return 1; }
  }
  return drops == 2 ? 0 : 2;
}
""",
    # The lifecycle-dispatch rule with an owned base argument: the base phase
    # selects Base::code while the base constructor and destructor run.
    "owned-base-phases": """mut int64_t events = 0;
class Mark {
  int id;
public:
  Mark(int id) : id(id) {}
  Mark(Mark& other) = delete;
  Mark(Mark&& other) = default;
  ~Mark() { events = events * 10 + int64_t(this.id); }
  int value() { return this.id; }
};
class Base {
public:
  Mark held;
  Base(Mark held) : held(std::move(held)) { events = events * 10 + int64_t(this.code()); }
  ~Base() { events = events * 10 + int64_t(this.code()); }
  virtual int code() { return 1; }
};
class Derived : public Base {
public:
  Derived(Mark held) : Base(std::move(held)) { events = events * 10 + int64_t(this.code()); }
  ~Derived() { events = events * 10 + int64_t(this.code()); }
  int code() override { return 2; }
};
int observe(Base& base) { return base.code(); }
int main() {
  {
    Derived value{Mark(7)};
    if (events != 12 || observe(value) != 2 || value.held.value() != 7) { return 1; }
  }
  return events == 12217 ? 0 : 2;
}
""",
}

# A Guard checks the cleanup trace while a defined failure leaves main; a
# wrong trace raises a secondary failure. Each failure starts from a staged
# owned base argument.
OWNED_BASE_FAILURE_PRELUDE = """mut int64_t events = 0;
mut int live = 0;
class Mark {
  int id;
public:
  Mark(int id) : id(id) { live += 1; }
  Mark(Mark& other) = delete;
  Mark(Mark&& other) = default;
  ~Mark() { live -= 1; events = events * 10 + int64_t(this.id); }
  int value() { return this.id; }
};
class Guard {
public:
  ~Guard() {
    if (events != EXPECTED_TRACE || live != 0) { int zero = 0; int checked_cleanup = 1 / zero; }
  }
public:
  Guard() = default;
};
"""

OWNED_BASE_FAILURES = {
    # A later argument fails: the earlier prepared parameter is dropped once.
    "owned-base-argument-failure": ("""class Base {
public:
  Mark first;
  int count;
  Base(Mark first, int count) : first(std::move(first)), count(count) {}
};
class Derived : public Base {
public:
  Derived(Mark first, int divisor) : Base(std::move(first), 120 / divisor) {}
};
int main() {
  Guard guard{};
  int divisor = 0;
  Derived value{Mark(5), divisor};
  return value.count;
}
""", "5", "Base(std::move(first), 120 / divisor)"),
    # The base constructor fails after taking its owned parameter: it drops
    # what it built, and the derived constructor drops nothing twice.
    "owned-base-constructor-failure": ("""class Base {
public:
  Mark first;
  Mark second;
  Base(Mark first, int divisor) : first(std::move(first)), second(Mark(120 / divisor)) {}
};
class Derived : public Base {
public:
  Mark own;
  Derived(Mark first, int divisor) : Base(std::move(first), divisor), own(Mark(3)) {}
};
int main() {
  Guard guard{};
  int divisor = 0;
  Derived value{Mark(1), divisor};
  return value.own.value();
}
""", "1", "second(Mark(120 / divisor))"),
    # A derived field fails after the base is built: the completed base rolls
    # back, its destructor first, and the derived destructor never runs.
    "owned-base-derived-rollback": ("""class Base {
public:
  Mark first;
  Mark second;
  Base(Mark first) : first(std::move(first)), second(Mark(2)) {}
  ~Base() { events = events * 10 + 9; }
};
class Derived : public Base {
public:
  Mark own;
  Derived(Mark first, int divisor) : Base(std::move(first)), own(Mark(120 / divisor)) {}
  ~Derived() { events = events * 10 + 8; }
};
int main() {
  Guard guard{};
  int divisor = 0;
  Derived value{Mark(1), divisor};
  return value.own.value();
}
""", "921", "own(Mark(120 / divisor))"),
    # A forwarded class reference: the base constructor reads through it,
    # builds an owned field, then fails and drops only that field.
    "reference-base-constructor-failure": ("""class Point {
public:
  int x;
  int y;
  Point(int x, int y) : x(x), y(y) {}
};
class Base {
public:
  Mark first;
  Mark second;
  Base(Point& point, int divisor) : first(Mark(point.x)), second(Mark(120 / divisor)) {}
};
class Derived : public Base {
public:
  Derived(Point& point, int divisor) : Base(point, divisor) {}
};
int main() {
  Guard guard{};
  Point point{3, 4};
  int divisor = 0;
  Derived value{point, divisor};
  return value.first.value();
}
""", "3", "second(Mark(120 / divisor))"),
    # A derived field fails after a base built from a forwarded reference: the
    # base rolls back, its destructor first.
    "reference-base-derived-rollback": ("""class Point {
public:
  int x;
  int y;
  Point(int x, int y) : x(x), y(y) {}
};
class Base {
public:
  Mark first;
  Base(Point& point) : first(Mark(point.x)) {}
  ~Base() { events = events * 10 + 9; }
};
class Derived : public Base {
public:
  Mark own;
  Derived(Point& point, int divisor) : Base(point), own(Mark(point.y / divisor)) {}
  ~Derived() { events = events * 10 + 8; }
};
int main() {
  Guard guard{};
  Point point{3, 4};
  int divisor = 0;
  Derived value{point, divisor};
  return value.own.value();
}
""", "93", "own(Mark(point.y / divisor))"),
}


def owned_base_wrong_cleanup(name: str) -> str:
    return name.removesuffix("-failure") + "-wrong-cleanup"


REJECTIONS = {
    "reject-move-construction": PLAIN + "int main() { mut Plain first{}; Plain second = Plain(std::move(first)); return second.read(); }\n",
    "reject-base-assignment": PLAIN + """class Derived : public Plain { public: Derived() = default; };
void replace(mut Plain& destination, Plain& source) { destination = source; }
int main() { mut Derived first{}; Derived second{}; replace(first, second); return first.read(); }
""",
    # Arrays publish fresh elements in place; copying or passing a whole
    # hierarchy array still transports its objects.
    "reject-array-copy": PLAIN + "int main() { Plain values[1] = {Plain()}; Plain copied[1] = values; return copied[0].read(); }\n",
    "reject-array-argument": PLAIN + "int sum(Plain values[1]) { return values[0].read(); }\nint main() { Plain values[1] = {Plain()}; return sum(values); }\n",
    # A payload alternative publishes its fields in place; copying the enum or
    # returning a payload value by value still transports its objects.
    "reject-payload-copy": PLAIN + "enum Mark { none, held(Plain value) };\nint main() { Mark first = Mark::held(Plain()); Mark second = first; switch (second) { case Mark::held(auto& value): return value.read(); case Mark::none: return 0; } }\n",
    "reject-payload-return": PLAIN + "enum Mark { none, held(Plain value) };\nMark make() { return Mark::held(Plain()); }\nint main() { Mark mark = make(); switch (mark) { case Mark::held(auto& value): return value.read(); case Mark::none: return 0; } }\n",
    # An element of a fixed array is selected through a checked index; a copy
    # of it is not yet planned, on either backend.
    "reject-element-copy": PLAIN + "Plain values[2] = {Plain(), Plain()};\nint main() { Plain copy = values[1]; return copy.read(); }\n",
    # MIR stages owned base arguments and forwarded class or enum references,
    # but still leaves these base initializers unstaged: an owned argument
    # beside a reference formal, a borrow carrier passed by value and an array
    # of owning elements passed by value. No InitializeBase runs the base
    # constructor, so LLVM refuses the constructor instead of leaving its base
    # unconstructed.
    "reject-unstaged-base-array": """class Mark {
public:
  int id;
  Mark(int id) : id(id) {}
  ~Mark() {}
};
class Base {
public:
  Mark[2] held;
  Base(Mark[2] held) : held(std::move(held)) {}
};
class Derived : public Base {
public:
  Derived(Mark[2] held) : Base(std::move(held)) {}
};
int main() { mut Mark[2] marks = {Mark(1), Mark(2)}; Derived value{std::move(marks)}; return value.held[1].id - 2; }
""",
    "reject-unstaged-base-owned-with-reference": """class Mark {
public:
  int id;
  Mark(int id) : id(id) {}
  ~Mark() {}
};
class Base {
public:
  Mark held;
  int seen;
  Base(Mark held, int& counter) : held(std::move(held)), seen(counter) {}
};
class Derived : public Base {
public:
  Derived(Mark held, int& counter) : Base(std::move(held), counter) {}
};
int main() { int counter = 5; Derived value{Mark(1), counter}; return value.seen - 5; }
""",
    "reject-unstaged-base-carrier": """class Window {
public:
  int& scale;
  Window(int& s) : scale(s) {}
  int read() { return this.scale; }
};
class Base {
public:
  int total;
  Base(Window window) : total(window.read()) {}
};
class Derived : public Base {
public:
  Derived(Window window) : Base(window) {}
};
int main() { int scale = 7; Window window{scale}; Derived value{window}; return value.total - 7; }
""",
    # A pure member selected while a constructor that never hands the object to
    # other code runs is unobservable; this phase is not, so it stays gated.
    "reject-observed-pure-phase": """class Base {
public:
  Base() { int observed = this.describe(); }
  virtual int read() = 0;
  virtual int describe() { return 2; }
};
class Derived : public Base {
public:
  Derived() : Base() {}
  int read() override { return 1; }
};
int main() { Derived value{}; return value.read(); }
""",
}

# Former destructor-observation rejections. A base destructor runs under its
# own class (owner decision, 2026-10-27), directly, through a helper or a
# terminating helper cycle, and during constructor rollback.
LIFECYCLE_FORMER_REJECTS = {
    "cleanup-helper-cycle-base-phase-former-reject": (SUCCESS_SOURCES[
        "nonobserving-cleanup-helper-cycle"].replace(
            "return value.payload();", "return value.read();").replace(
            "int main() { { Numeric value{}; } return observed == 7 ? 0 : 1; }",
            "class Wider : public Numeric {\npublic:\n  Wider() : Numeric() {}\n"
            "  int read() override { return 8; }\n};\n"
            "int main() { { Wider value{}; } return observed == 7 ? 0 : 1; }"), 0),
    "base-destructor-observation-former-reject": ("""class Base {
public:
  Base() {}
  virtual int read() { return 1; }
  ~Base() { int observed = this.read(); }
};
class Derived : public Base {
public:
  Derived() : Base() {}
  int read() override { return 2; }
};
int main() { Derived value{}; return value.read() - 2; }
""", 0),
    "base-helper-observation-former-reject": ("""class Base {
public:
  Base() {}
  virtual int read() { return 1; }
  static int through(Base& value) { return value.read(); }
  ~Base() { int observed = Base::through(this); }
};
class Derived : public Base {
public:
  Derived() : Base() {}
  int read() override { return 2; }
};
int main() { Derived value{}; return 0; }
""", 0),
}
LIFECYCLE_ROLLBACK_FORMER_REJECT = """class Base {
public:
  Base() {}
  virtual int read() { return 1; }
  ~Base() { int observed = this.read(); }
};
class Derived : public Base {
  int quotient;
public:
  Derived(int divisor) : Base(), quotient(12 / divisor) {}
  int read() override { return 2; }
};
int main() { Derived value{0}; return value.read(); }
"""

SOURCE_REJECTIONS = {
    "reject-source-return-local-view": PLAIN + "Plain& invalid() { Plain local{}; return local; }\nint main() { return invalid().read(); }\n",
    "reject-source-mutable-return-readonly": PLAIN + "mut Plain& invalid(Plain& value) { return value; }\nint main() { Plain value{}; return invalid(value).read(); }\n",
    "reject-source-deleted-copy": """class NoCopy {
public:
  NoCopy() {}
  NoCopy(NoCopy&) = delete;
  virtual int read() { return 0; }
};
int main() { NoCopy first{}; NoCopy second{first}; return second.read(); }
""",
    "reject-source-use-after-move": PLAIN + "int main() { mut Plain first{}; Plain second = std::move(first); return first.read(); }\n",
    "reject-source-mutable-view-from-readonly": PLAIN + """int main() {
  Plain value{};
  mut Plain& invalid = value;
  return invalid.read();
}
""",
    "reject-source-virtual-signature-mismatch": """interface Reader { int read(); };
class Wrong : public Reader { public: bool read() override { return true; }  public: Wrong() = default; };
int main() { Wrong value{}; return 0; }
""",
    "reject-source-unresolved-override": """interface Reader { int read(); };
class Missing : public Reader { public: int read() override;  public: Missing() = default; };
int main() { Missing value{}; return value.read(); }
""",
    # A relocated carrier never holds a live borrow of its own storage: a
    # carrier cannot borrow storage of the object it is built into, and a
    # carrier's referent cannot move while the carrier lives.
    "reject-source-self-borrowing-carrier": """interface Gauge { int read(); };
class Scaled : public Gauge {
  int value;
  int& scale;
public:
  Scaled(int value, int& scale) : value(value), scale(scale) {}
  int read() override { return this.value * this.scale; }
};
class Bundle {
  int scale;
  Scaled scaled;
public:
  Bundle() : scale(3), scaled(Scaled(2, this.scale)) {}
};
int main() { Bundle first{}; Bundle moved = std::move(first); return 0; }
""",
    # A view a virtual call returns keeps its owner borrowed: it cannot
    # escape that owner, and the owner cannot change while the view lives.
    "reject-source-virtual-view-escape": """import std.string;
class Base {
public:
  std::string text;
  Base() : text(std::string("ann")) {}
  virtual std::string_view name() { return this.text.view(); }
};
std::string_view escape() {
  Base local{};
  Base& view = local;
  return view.name();
}
int main() { return int(escape().size()); }
""",
    "reject-source-virtual-view-owner-mutation": """import std.string;
class Base {
public:
  mut std::string text;
  Base() : text(std::string("ann")) {}
  virtual std::string_view name() { return this.text.view(); }
  void grow() mut { this.text.append("!"); }
};
int main() {
  mut Base owner{};
  Base& view = owner;
  std::string_view name = view.name();
  owner.grow();
  return int(name.size());
}
""",
    "reject-source-moved-carrier-referent": """interface Gauge { int read(); };
class Small : public Gauge {
  int value;
public:
  Small(int value) : value(value) {}
  int read() override { return this.value; }
};
class Viewer {
  Gauge& gauge;
public:
  Viewer(Gauge& gauge) : gauge(gauge) {}
  int read() { return this.gauge.read(); }
};
int main() {
  mut Small small{4};
  Viewer viewer{small};
  Small moved = std::move(small);
  return viewer.read();
}
""",
    # A restoring exchange or swap of a polymorphic class that another class
    # derives from is a source error for now: through a base view it would
    # replace the dispatch state of the enclosing derived object.
    "reject-source-exchange-base-view": """import std.utility;
class Base {
public:
  int value;
  Base(int value) : value(value) {}
  virtual int read() { return this.value; }
};
class Derived : public Base {
public:
  Derived(int value) : Base(value) {}
  int read() override { return this.value * 100; }
};
int replace(mut Base& view) {
  Base old = std::exchange(view, Base(5));
  return old.read() + view.read();
}
int main() { mut Derived value = Derived(3); return replace(value) + value.read(); }
""",
    "reject-source-swap-base-view": """import std.utility;
class Base {
public:
  int value;
  Base(int value) : value(value) {}
  virtual int read() { return this.value; }
};
class Left : public Base {
public:
  Left(int value) : Base(value) {}
  int read() override { return this.value * 100; }
};
class Right : public Base {
public:
  Right(int value) : Base(value) {}
  int read() override { return this.value * 10000; }
};
void flip(mut Base& first, mut Base& second) { std::swap(first, second); }
int main() {
  mut Left left = Left(3);
  mut Right right = Right(4);
  flip(left, right);
  return left.read() + right.read();
}
""",
    # An interface view of a carrier borrows the carrier object, so the
    # carrier cannot move while the view lives.
    "reject-source-upcast-carrier-move": """import std.utility;
interface Gauge { int read(); };
class Scaled : public Gauge {
  int value;
  int& scale;
public:
  Scaled(int v, int& s) : value(v), scale(s) {}
  int read() override { return this.value * this.scale; }
};
int main() {
  int scale = 3;
  Scaled direct{2, scale};
  Gauge& view = direct;
  Scaled moved = std::move(direct);
  return view.read() + moved.read();
}
""",
}

SOURCE_REJECTION_CODES = {
    "reject-source-exchange-base-view": "GTI-S2018",
    "reject-source-swap-base-view": "GTI-S2018",
    "reject-source-upcast-carrier-move": "GTI-S2017",
    "reject-source-deleted-copy": "GTI-S2020",
    "reject-source-use-after-move": "GTI-S2018",
    "reject-source-self-borrowing-carrier": "GTI-S2045",
    "reject-source-moved-carrier-referent": "GTI-S2017",
    "reject-source-virtual-view-escape": "GTI-S2045",
    "reject-source-virtual-view-owner-mutation": "GTI-S2017",
}


def invoke(command: list[str], root: Path, env: dict[str, str]) -> subprocess.CompletedProcess:
    return subprocess.run(command, cwd=root, env=env, text=True,
                          capture_output=True, check=False, timeout=240)


def assert_source_mir(gti: Path, root: Path, work: Path, source: Path,
                      env: dict[str, str]) -> None:
    """A pending backend shape must not be mistaken for a source rejection."""
    destination = work / "source.mir"
    result = invoke([str(gti), str(source), "--emit-mir", "-O0", "-o", str(destination)], root, env)
    if result.returncode != 0 or not destination.is_file():
        raise AssertionError(f"source/MIR rejection in {source}: {result}")
    with destination.open(encoding="utf-8") as stream:
        header = stream.readline().strip()
    if not header.startswith("mir-v") or "valid=1" not in header:
        raise AssertionError(f"unverified source MIR for {source}: {header}")


def expected_failure(result, source: Path, line: int) -> bool:
    return (result.returncode == 70 and not result.stdout
            and f"{source.name}:{line}: runtime error[GTI-R0002]: division_by_zero in integer_division" in result.stderr
            and "GTI-R0014" not in result.stderr)


def execute_case(gti: Path, root: Path, work: Path, name: str,
                 source: Path, env: dict[str, str], *,
                 failure_needle: str | None = None,
                 expected_exit: int = 0,
                 cpp_limitation: str | None = None,
                 endpoints: tuple[Endpoint, ...] = ENDPOINTS,
                 cpp_divergence: tuple[int, str] | None = None) -> None:
    observables = []
    if cpp_limitation:
        mir_case = work / f"{name}-source-mir"
        mir_case.mkdir()
        assert_source_mir(gti, root, mir_case, source, env)
    failure_line = None
    if failure_needle is not None:
        matches = [index for index, line in enumerate(source.read_text(encoding="utf-8").splitlines(), 1)
                   if failure_needle in line]
        if len(matches) != 1:
            raise AssertionError(f"{name}: failure source needle is not unique")
        failure_line = matches[0]
    for endpoint in endpoints:
        case = work / f"{name}-{endpoint.backend}-{endpoint.optimization}-{endpoint.standard or 'native'}"
        result = execute(gti, root, case, source, endpoint, env,
                         concurrent=name in CONCURRENT_CASES)
        if cpp_limitation and endpoint.backend == "cpp":
            match = re.search(r"backend diagnostics saved at ([^\n]+)", result.stderr)
            detail = Path(match[1]).read_text(encoding="utf-8") if match else ""
            if cpp_limitation == "wrapping atomic read-modify-write":
                supported_rejection = ("GTI-B0003" in result.stderr
                                       and cpp_limitation in result.stderr)
            else:
                supported_rejection = ("GTI-B0001" in result.stderr
                                       and cpp_limitation in detail)
            if result.compile_returncode != 65 or not supported_rejection:
                raise AssertionError(f"{name}: C++ comparator status changed; review coverage: {result}")
            print(f"{name} {endpoint.standard}: C++ comparator REJECTED (not execution evidence)", flush=True)
            print(f"command: {result.command}\n{result.stderr}\n{detail}", flush=True)
            continue
        if cpp_divergence and endpoint.backend == "cpp":
            if (result.error or result.returncode != cpp_divergence[0]
                    or cpp_divergence[1] not in result.stderr):
                raise AssertionError(f"{name}: pinned C++ divergence changed; review coverage: {result}")
            print(f"{name} {endpoint.standard}: C++ comparator DIVERGES as pinned (known C++ backend defect, "
                  f"not execution evidence)", flush=True)
            continue
        if result.error:
            raise AssertionError(f"{name} {endpoint}: {result}")
        if failure_needle is None:
            if result.observable != (expected_exit, "", ""):
                raise AssertionError(f"{name} {endpoint}: {result}")
        elif not expected_failure(result, source, failure_line):
            raise AssertionError(f"{name} {endpoint}: {result}")
        observables.append(result.observable)
    if len(set(observables)) != 1:
        raise AssertionError(f"{name}: backend observable/source-attribution drift: {observables}")
    levels = "/".join(endpoint.optimization for endpoint in endpoints if endpoint.backend == "llvm")
    if cpp_limitation:
        print(f"{name}: verified source/MIR and native {levels} passed; C++ failures retained", flush=True)
    elif cpp_divergence:
        print(f"{name}: native {levels} passed its independent expectation; C++ divergence pinned", flush=True)
    else:
        outcome = f"normal exit {expected_exit}" if failure_needle is None else "source-attributed failure exit 70"
        comparators = "C++20/23 O3 and " if any(endpoint.backend == "cpp" for endpoint in endpoints) else ""
        print(f"{name}: {comparators}native {levels} passed ({outcome})", flush=True)


# The lifetime check has no proof for a base initializer without its
# instruction, so it refuses these programs before the backend sees them. The
# earlier borrow checker leaves them to the backend. Both have to refuse them.
UNSTAGED_BASE = "reject-unstaged-base-"
UNSTAGED_BASE_DIAGNOSTICS = (
    "error[GTI-S2145]: Cannot prove the lifetime requirements of Derived::constructor.",
    "The checker could not resolve a base initializer without its instruction.",
)


def reject_unstaged_base_lifetimes(gti: Path, root: Path, case: Path, name: str,
                                   source: Path, env: dict[str, str]) -> None:
    for mode in ("O0", "O3"):
        output = case / f"lifetimes-{mode}"
        sentinel = b"existing dispatch artifact\n"
        output.write_bytes(sentinel)
        result = invoke([str(gti), str(source), "--backend", "llvm", f"-{mode}", "-o", str(output)],
                        root, env | {"GTI_NATIVE_BORROW_CHECK": "1"})
        if (result.returncode != 65 or output.read_bytes() != sentinel
                or any(text not in result.stderr for text in UNSTAGED_BASE_DIAGNOSTICS)
                or "GTI-B" in result.stderr):
            raise AssertionError(f"{name} {mode}: the lifetime check changed: {result}")


def reject_case(gti: Path, root: Path, work: Path, name: str,
                text: str, env: dict[str, str]) -> None:
    case = work / name
    case.mkdir()
    source = case / f"{name}.gti"
    source.write_text(text, encoding="utf-8")
    if name.startswith(UNSTAGED_BASE):
        reject_unstaged_base_lifetimes(gti, root, case, name, source, env)
        env = env | {"GTI_NATIVE_BORROW_CHECK": "0"}
    assert_source_mir(gti, root, case, source, env)
    for mode in ("O0", "O3"):
        for existing in (False, True):
            output = case / f"program-{mode}-{'existing' if existing else 'absent'}"
            sentinel = b"existing dispatch artifact\n"
            if existing:
                output.write_bytes(sentinel)
            result = invoke([str(gti), str(source), "--backend", "llvm", f"-{mode}", "-o", str(output)], root, env)
            preserved = output.is_file() and output.read_bytes() == sentinel if existing else not output.exists()
            if result.returncode != 65 or "GTI-B0003" not in result.stderr or not preserved:
                raise AssertionError(f"{name} {mode} existing={existing}: {result}")
            expected = ("DestructorDispatchObservation" if "observation" in name
                        else "UnstagedBaseInitializer" if name.startswith(UNSTAGED_BASE)
                        else "PureDispatchState" if name == "reject-observed-pure-phase"
                        else "PolymorphicTransfer")
            if f"Shape.{expected}" not in result.stderr:
                raise AssertionError(f"{name}: rejection did not exercise {expected}: {result}")
            if list(case.rglob("*.o")) or list(case.rglob("*.obj")):
                raise AssertionError(f"{name}: rejected native source published an object")
    print(f"{name}: verified source, native O0/O3 rejection and artifact preservation passed", flush=True)


# This opt-in path deliberately shares the source/execution harness, not the
# default correctness gate. Preparation never authorizes runtime sampling.
MEASURE_SCHEMA = 1
# The opt-in measurement keeps its required C++ source comparators.
MEASURE_ENDPOINTS = (Endpoint("llvm", "O3"), *CPP_COMPARATORS)
MEASURE_VARIANTS = ("direct", "dynamic", "startup", "control")
MEASURE_ENVIRONMENT = (
    "PATH", "GTI_CXX", "CXX", "CC", "GTI_RUNTIME_LIBRARY", "GTI_RUNTIME_INCLUDE",
    "GTI_STDLIB_PATH", "SDKROOT", "MACOSX_DEPLOYMENT_TARGET", "CPATH",
    "CPLUS_INCLUDE_PATH", "LIBRARY_PATH", "LD_LIBRARY_PATH", "LD_PRELOAD", "LD_AUDIT",
    "DYLD_LIBRARY_PATH", "DYLD_FRAMEWORK_PATH", "DYLD_FALLBACK_LIBRARY_PATH",
    "DYLD_INSERT_LIBRARIES", "ASAN_OPTIONS", "UBSAN_OPTIONS", "NO_COLOR",
)


def measure_hash(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def measure_json(path: Path, value) -> None:
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def measure_digest(value) -> str:
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(",", ":")).encode()).hexdigest()


def measure_now() -> str:
    return datetime.now(timezone.utc).isoformat()


def measure_endpoint(endpoint: Endpoint) -> str:
    return f"{endpoint.backend}-{endpoint.optimization}-{endpoint.standard or 'native'}"


def measure_options(arguments) -> dict:
    return {"count_per_receiver": arguments.measure_count,
            "sample_rounds": arguments.measure_samples,
            "target_batch_seconds": arguments.measure_target_seconds,
            "max_batch_repetitions": arguments.measure_max_batch}


def measure_sources(count: int) -> tuple[dict[str, str], dict]:
    def expected(amount: int) -> int:
        cycles, remainder = divmod(count, 256)
        return cycles * (32640 + 256 * amount) + remainder * (remainder - 1) // 2 + remainder * amount

    # Each monotone subtotal (including the perturbed target) stays in int32.
    if count < 256 or max(expected(amount) for amount in (3, 4, 7)) > 2147483647:
        raise ValueError("measurement count must be >=256 with every subtotal in signed int32")
    prefix = """// Generated matched successful-execution source contracts; no noinline/FFI escape.
interface Step { int apply(int value); };
class Offset : public Step {
  int amount;
public:
  Offset(int amount) : amount(amount) {}
  int exact(int value) { return value + this.amount; }
  int apply(int value) override { return this.exact(value); }
};
class Seven : public Step {
public:
  int exact(int value) { return value + 7; }
  int apply(int value) override { return this.exact(value); }
public:
  Seven() = default;
};
int direct_offset_sum(Offset& step, int count) {
  mut int total = 0;
  for (mut int index = 0; index < count; index++) { total += step.exact(index & 255); }
  return total;
}
int direct_seven_sum(Seven& step, int count) {
  mut int total = 0;
  for (mut int index = 0; index < count; index++) { total += step.exact(index & 255); }
  return total;
}
int dynamic_sum(Step& step, int count) {
  mut int total = 0;
  for (mut int index = 0; index < count; index++) { total += step.apply(index & 255); }
  return total;
}
"""
    sources = {}
    for variant in MEASURE_VARIANTS:
        if variant == "startup":
            body = "return offset.exact(0) == 3 && seven.exact(0) == 7 ? 0 : 1;"
        else:
            first = "direct_offset_sum" if variant == "direct" else "dynamic_sum"
            second = "direct_seven_sum" if variant == "direct" else "dynamic_sum"
            body = (f"int first = {first}(offset, {count});\n"
                    f"  int second = {second}(seven, {count});\n"
                    f"  return first == {expected(3)} && second == {expected(7)} ? 0 : 1;")
        selected = prefix
        if variant == "control":
            # Change the actual virtual result, NOT the expected checksum. The
            # unchanged oracle must detect the extra one on every Offset call.
            selected = selected.replace("return this.exact(value);", "return this.exact(value) + 1;", 1)
        sources[variant] = selected + "int main() {\n  Offset offset{3};\n  Seven seven{};\n  " + body + "\n}\n"
    return sources, {"count_per_receiver": count, "receiver_amounts": [3, 7],
                     "expected_subtotals": [expected(3), expected(7)],
                     "perturbed_first_subtotal": expected(4),
                     "logical_virtual_calls_per_dynamic_execution": 2 * count,
                     "runtime_arguments": [], "success_exit": 0, "control_exit": 1}


def measure_capture(command: list[str], root: Path, env: dict[str, str], prefix: Path,
                    *, resources: bool = False, timeout: int = 240) -> dict:
    actual = list(command)
    stats = prefix.with_suffix(".resources.txt")
    if resources:
        if sys.platform == "darwin":
            actual = ["/usr/bin/time", "-l", "-o", str(stats), *command]
        elif sys.platform.startswith("linux"):
            actual = ["/usr/bin/time", "-v", "-o", str(stats), *command]
        else:
            raise RuntimeError("measurement resource accounting requires macOS or Linux /usr/bin/time")
    command_log = prefix.with_suffix(".command.json")
    measure_json(command_log, {"command": command, "invocation": actual, "phase": "started"})
    started = time.perf_counter()
    result = subprocess.run(actual, cwd=root, env=env, text=True, capture_output=True,
                            check=False, timeout=timeout)
    elapsed = time.perf_counter() - started
    stdout, stderr = prefix.with_suffix(".stdout"), prefix.with_suffix(".stderr")
    stdout.write_text(result.stdout, encoding="utf-8")
    stderr.write_text(result.stderr, encoding="utf-8")
    record = {"command": command, "invocation": actual, "returncode": result.returncode,
              "stdout": str(stdout), "stderr": str(stderr)}
    if resources:
        raw = stats.read_text(encoding="utf-8")
        match = (re.search(r"(\d+)\s+maximum resident set size", raw) if sys.platform == "darwin"
                 else re.search(r"Maximum resident set size \(kbytes\):\s*(\d+)", raw))
        if not match:
            raise AssertionError(f"missing per-invocation maximum RSS: {stats}")
        record.update(wall_seconds=elapsed, peak_rss_bytes=int(match[1]) * (1 if sys.platform == "darwin" else 1024),
                      resources=str(stats), rss_scope="platform time per-invocation maximum; not simultaneous process-tree RSS")
    measure_json(command_log, record)
    return record


def measure_tool(path: str, root: Path, env: dict[str, str], prefix: Path,
                 version_arguments: tuple[str, ...] = ("--version",)) -> dict:
    # Keep the invocation spelling: resolving clang++ to clang changes its link-driver mode.
    executable = shutil.which(path)
    if executable is None:
        raise RuntimeError(f"measurement tool not found: {path}")
    record = measure_capture([executable, *version_arguments], root, env, prefix)
    return {"path": executable, "sha256": measure_hash(Path(executable)), "version": record}


def measure_host(root: Path, env: dict[str, str], work: Path) -> dict:
    work.mkdir(parents=True, exist_ok=True)
    host = {"system": platform.system(), "release": platform.release(), "machine": platform.machine(),
            "platform": platform.platform(), "python": sys.version}
    if sys.platform == "darwin":
        cpu = measure_capture(["/usr/sbin/sysctl", "-a"], root, env, work / "host-cpu")
        host["cpu"] = "\n".join(line for line in Path(cpu["stdout"]).read_text(encoding="utf-8").splitlines()
                                  if line.startswith(("hw.model:", "hw.ncpu:", "hw.physicalcpu:", "hw.memsize:",
                                                      "hw.optional.", "machdep.cpu.brand_string:", "machdep.cpu.features:",
                                                      "machdep.cpu.leaf7_features:")))
        host["cpu_probe"] = cpu
        host["power"] = [measure_capture(["/usr/bin/pmset", "-g", mode], root, env, work / f"power-{mode}")
                         for mode in ("custom", "batt")]
    elif sys.platform.startswith("linux"):
        text = Path("/proc/cpuinfo").read_text(encoding="utf-8").split("\n\n", 1)[0]
        host["cpu"] = "\n".join(line for line in text.splitlines()
                                  if line.split(":", 1)[0].strip() in {"vendor_id", "cpu family", "model", "model name", "stepping", "flags"})
        host["logical_cpus"] = os.cpu_count()
        host["power"] = {str(path): path.read_text(encoding="utf-8").strip()
                         for path in Path("/sys/devices/system/cpu").glob("cpu[0-9]*/cpufreq/scaling_governor")}
    else:
        raise RuntimeError("measurement supports only the coordinated macOS arm64/Linux x86_64 host ABIs")
    host["fingerprint_sha256"] = measure_digest({key: value for key, value in host.items()
                                                if key not in {"python", "power", "cpu_probe"}})
    return host


def measure_inspect(executable: Path, root: Path, env: dict[str, str], work: Path, tools: dict) -> dict:
    disassembler = tools["disassembler"]["path"]
    command = ([disassembler, "-tvV", str(executable)] if Path(disassembler).name == "otool"
               else [disassembler, "-d", "--no-show-raw-insn", str(executable)])
    disassembly = measure_capture(command, root, env, work / "disassembly")
    if disassembly["returncode"] != 0:
        raise AssertionError(f"disassembly failed: {disassembly}")
    file_record = measure_capture([tools["file"]["path"], str(executable)], root, env, work / "binary-format")
    size_command = [tools["size"]["path"], "-m" if sys.platform == "darwin" else "-A", str(executable)]
    sizes = measure_capture(size_command, root, env, work / "sections")
    sections = []
    for line in Path(sizes["stdout"]).read_text(encoding="utf-8").splitlines():
        match = (re.match(r"\s*Section\s+(\S+):\s*(\d+)", line) if sys.platform == "darwin"
                 else re.match(r"\s*(\.\S+)\s+(\d+)\s+", line))
        if match:
            sections.append({"name": match[1], "bytes": int(match[2])})
    symbols, tables, table_bytes = None, None, None
    usable_symbol_sizes = False
    table_size_reason = "no size-bearing symbol tool available"
    if tools.get("nm"):
        symbols = measure_capture([tools["nm"]["path"], "-S", "--defined-only", str(executable)],
                                  root, env, work / "symbols")
        table_size_reason = f"symbol inspection failed (exit {symbols['returncode']}); no table-size evidence"
        if symbols["returncode"] == 0:
            tables = []
            for line in Path(symbols["stdout"]).read_text(encoding="utf-8").splitlines():
                match = re.match(r"\s*[0-9a-fA-F]+\s+([0-9a-fA-F]+)\s+\S\s+(\S+)", line)
                reported_size = int(match[1], 16) if match else None
                usable_symbol_sizes |= reported_size is not None and reported_size > 0
                fields = line.split()
                name = fields[-1] if fields else ""
                if "__gti_dispatch_table_" in name or name.lstrip("_").startswith("ZTV"):
                    tables.append({"symbol": name, "reported_bytes": reported_size,
                                   "bytes": reported_size if reported_size and reported_size > 0 else None})
            if not usable_symbol_sizes:
                table_size_reason = "symbol tool supplied no usable nonzero sizes (all-zero, empty or unavailable metadata); table bytes unknown"
            elif any(row["bytes"] is None for row in tables):
                table_size_reason = "recognized table symbols lack usable nonzero sizes; partial totals are not size evidence"
            else:
                table_bytes = sum(row["bytes"] for row in tables)
                table_size_reason = ("sum of all recognized nonzero table sizes" if tables
                                     else "no recognized table symbols; nonzero sizes elsewhere establish usable symbol-size metadata")
    return {"disassembly": disassembly, "binary_format": file_record, "section_tool": sizes,
            "sections": sections, "executable_bytes": executable.stat().st_size,
            "text_bytes": sum(row["bytes"] for row in sections if row["name"] in {".text", "__text"}) if sections else None,
            "unwind_bytes": sum(row["bytes"] for row in sections if row["name"] in {
                ".eh_frame", ".eh_frame_hdr", ".gcc_except_table", "__eh_frame", "__unwind_info", "__gcc_except_tab"}) if sections else None,
            "table_symbols": tables, "dispatch_table_bytes": table_bytes,
            "dispatch_table_bytes_reason": table_size_reason, "symbol_size_metadata_usable": usable_symbol_sizes,
            "symbol_tool": symbols,
            "size_scope": "named text/unwind sections; all size-bearing GTI dispatch-table/C++ vtable symbols, including linked runtime; null means unavailable, not zero"}


def measure_expect(record: dict, expected: int) -> None:
    if (record["returncode"] != expected or Path(record["stdout"]).read_text(encoding="utf-8")
            or Path(record["stderr"]).read_text(encoding="utf-8")):
        raise AssertionError(f"measurement correctness/control failure: {record}")


def measure_prepare(gti: Path, root: Path, work: Path, env: dict[str, str], arguments) -> None:
    if work.exists() and any(work.iterdir()):
        raise RuntimeError("preparation requires a new/empty evidence directory; existing artifacts are never overwritten")
    work.mkdir(parents=True, exist_ok=True)
    metadata = work / "metadata"
    metadata.mkdir()
    sources, inputs = measure_sources(arguments.measure_count)
    measure_json(work / "inputs.json", inputs)
    toolchain = {"gti": measure_tool(str(gti), root, env, metadata / "gti-version"),
                 "cxx": measure_tool(env.get("GTI_CXX") or env.get("CXX") or "c++", root, env, metadata / "cxx-version")}
    tools = {}
    disassembler = shutil.which("llvm-objdump") or shutil.which("otool" if sys.platform == "darwin" else "objdump")
    if not disassembler:
        raise RuntimeError("preparation requires a native disassembler; no source-only proof fallback")
    for name, selected in (("disassembler", disassembler), ("file", "file"), ("size", "size")):
        tools[name] = measure_tool(selected, root, env, metadata / f"{name}-version")
    tools["time"] = {"path": "/usr/bin/time", "sha256": measure_hash(Path("/usr/bin/time")),
                     "version": "platform resource utility; identity bound by binary hash and OS"}
    nm = shutil.which("llvm-nm") or (shutil.which("nm") if sys.platform.startswith("linux") else None)
    if nm:
        tools["nm"] = measure_tool(nm, root, env, metadata / "nm-version")
    target = measure_capture([toolchain["cxx"]["path"], "-dumpmachine"], root, env, metadata / "native-target")
    toolchain["native_target"] = target
    toolchain["llvm_target_policy"] = "host target, generic CPU, empty feature string; no --target/CPU/features overrides"
    policy = root / "src/compiler/llvm/session.cpp"
    toolchain["llvm_target_policy_source"] = {"path": str(policy), "sha256": measure_hash(policy)}
    runtime = Path(env.get("GTI_RUNTIME_LIBRARY", str(gti.parent / "libgti_runtime.a")))
    if not runtime.is_file():
        raise RuntimeError(f"measurement requires a hash-bound runtime archive: {runtime}")
    toolchain["runtime_library"] = {"path": str(runtime.resolve()), "sha256": measure_hash(runtime)}
    host = measure_host(root, env, metadata)
    source_directory = work / "sources"
    source_directory.mkdir()
    programs = {}
    mir_targets = set()
    for variant, text in sources.items():
        source = source_directory / f"{variant}.gti"
        source.write_text(text, encoding="utf-8")
        mir_work = source_directory / f"{variant}-mir"
        mir_work.mkdir()
        mir = mir_work / "source.mir"
        emitted = measure_capture([str(gti), str(source), "--emit-mir", "-O0", "-o", str(mir)],
                                  root, env, mir_work / "emit")
        if emitted["returncode"] != 0 or not mir.is_file():
            raise AssertionError(f"measurement source/MIR rejection: {emitted}")
        with mir.open(encoding="utf-8") as stream:
            header = stream.readline().strip()
            target_line = stream.readline().strip()
        if not header.startswith("mir-v") or "valid=1" not in header:
            raise AssertionError(f"measurement source MIR is not verified: {mir}: {header}")
        if not target_line.startswith("target "):
            raise AssertionError(f"measurement source MIR lacks sealed target identity: {mir}")
        mir_targets.add(target_line)
    if len(mir_targets) != 1:
        raise AssertionError("measurement sources disagree on sealed target identity")
    toolchain["sealed_mir_target"] = next(iter(mir_targets))
    for endpoint in MEASURE_ENDPOINTS:
        label = measure_endpoint(endpoint)
        programs[label] = {}
        for variant in MEASURE_VARIANTS:
            case = work / label / variant
            case.mkdir(parents=True)
            source = source_directory / f"{variant}.gti"
            executable = case / "program"
            command = [str(gti), str(source), "--backend", endpoint.backend, "-O3", "--verbose",
                       "--cxx", toolchain["cxx"]["path"], "-o", str(executable)]
            if endpoint.standard:
                command += ["--std", endpoint.standard, "--keep-cpp"]
            build = measure_capture(command, root, env, case / "build", resources=True)
            if build["returncode"] != 0 or not executable.is_file():
                raise AssertionError(f"measurement build failed: {build}")
            correctness = measure_capture([str(executable)], root, env, case / "correctness")
            measure_expect(correctness, 1 if variant == "control" else 0)
            programs[label][variant] = {"source": str(source), "executable": str(executable),
                                        "build": build, "correctness": correctness,
                                        "inspection": measure_inspect(executable, root, env, case, tools)}
            for identity in (*toolchain.values(), *tools.values()):
                if isinstance(identity, dict) and "path" in identity and measure_hash(Path(identity["path"])) != identity["sha256"]:
                    raise RuntimeError(f"toolchain changed during preparation: {identity['path']}")
            for source_variant, text in sources.items():
                if (source_directory / f"{source_variant}.gti").read_text(encoding="utf-8") != text:
                    raise RuntimeError("measurement source changed during preparation")
    snapshot = measure_capture(["git", "rev-parse", "HEAD"], root, env, metadata / "source-head")
    dirty = measure_capture(["git", "diff", "--binary", "HEAD"], root, env, metadata / "source-diff")
    bound_files = {path.resolve() for path in work.rglob("*") if path.is_file()}
    bound_files.add(Path(__file__).resolve())
    for identity in (*toolchain.values(), *tools.values()):
        if isinstance(identity, dict) and "path" in identity:
            bound_files.add(Path(identity["path"]).absolute())
    request = {
        "schema": MEASURE_SCHEMA, "phase": "prepared-no-runtime-timing", "prepared_at_utc": measure_now(),
        "root": str(root), "options": measure_options(arguments), "inputs": inputs,
        "inputs_sha256": measure_hash(work / "inputs.json"), "toolchain": toolchain, "tools": tools,
        "host": host, "programs": programs,
        "harness_workspace_snapshot": {"head": snapshot, "diff": dirty,
                                       "scope": "current harness/workspace only; NOT the source/build identity of the compiler executable"},
        "compiler_build_provenance": {"status": "unavailable-pending-independent-review",
                                      "scope": "binary hash/version alone do not establish compiler source HEAD, build flags or host optimization; external build ledger required"},
        "environment": {name: env.get(name) for name in MEASURE_ENVIRONMENT},
        "environment_sha256": measure_digest(env),
        "artifacts": [{"path": str(path), "sha256": measure_hash(path)} for path in sorted(bound_files)],
        "contract": {
            "matched_source": "same scalar arithmetic, two receiver amounts, iteration counts and checksum/status checks; direct calls exact(), virtual apply() forwards exact()",
            "timing": "execution-only whole-process wall batches include launch, pipes/wait and harness checks, not loop-only/CPU time; startup is separate and never subtracted; RSS invocations are separate; no performance acceptance thresholds",
            "build_resources": "per-build wall includes GTI and native compiler/linker through platform time; maximum RSS is per-invocation platform accounting, not summed children or simultaneous process-tree peak",
            "environment": "full inherited environment is hash-bound, not sanitized; only selected toolchain/loader/sanitizer values are disclosed",
            "abi": "same-backend source-cost comparison, not identical physical ABI; LLVM checked/status propagation and C++ exception/adaptation/failure contracts differ",
            "allocation": "NOT MEASURED: no provider counter in this slice; source shape/RSS cannot establish zero allocations; scoped provider evidence remains an acceptance prerequisite",
            "proof_boundary": "the reviewer, not a regex or symbol-presence check, establishes executed normal-path control/data flow; an unused generic indirect body is insufficient",
            "fallback": "if LLVM O3 folds/devirtualizes the hosted normal workload, STOP: a separately approved same-planner test consumer is a prerequisite, not an unchecked fallback"},
        "review_requirements": {
            "schema": MEASURE_SCHEMA, "approval_scope": "artifact-control-flow-review",
            "approval_requirement": "separate external review must explicitly set approved=true; this request is NOT approval",
            "request_sha256": "SHA256 of this exact review-request.json", "reviewer": "independent human/coordinator identity",
            "reviewed_at_utc": "ISO8601 UTC", "artifact_proofs": "one entry for every endpoint/direct and endpoint/dynamic",
            "contract_acknowledgements": ["source_inputs_and_target_change_control", "same_backend_not_identical_failure_abi", "unavailable_allocations_not_zero"],
            "compiler_build_evidence": {"source_head": "exact compiler build-source commit, independent of harness_workspace_snapshot",
                                        "build_type": "Release, RelWithDebInfo or MinSizeRel",
                                        "binary_sha256": "must match toolchain.gti.sha256",
                                        "build_log": "{path: absolute retained external build/flags log or ledger, sha256: exact content hash}; reviewer establishes its binding to this source/build/binary"},
            "classifications": ["retained-dispatch", "matched-direct", "optimized-source-contract"],
            "references": "{line: one-based disassembly stdout line, text: that exact line}; mechanical validation checks only references, never approves semantics",
            "each_proof": ["classification", "normal_path_description", "normal_path (nonempty list of references)", "status_success (reference)"],
            "retained_dispatch_proof": ["loop_header", "backedge", "indirect_call", "result_publication", "result_read", "checksum_consumption", "indirect_result_flow_description", "logical_calls_per_execution"],
            "result_read": "identify actual load or register use and explain exact result transport; do not claim a memory load when optimization kept the value in registers",
            "native_requirement": "llvm-O3-native/dynamic MUST be retained-dispatch, reachable from hosted entry on the normal successful path, with consumed checksum and status-success control",
            "cpp_requirement": "C++20/23 are required source comparators; optimized-source-contract explicitly makes NO retained dispatch-cost claim",
            "host_plan": {"schema": MEASURE_SCHEMA, "approval_scope": "runtime-sampling",
                          "approval_requirement": "separate external plan with approved=true",
                          "required_fields": ["request_sha256", "review_sha256", "host_fingerprint_sha256", "approved_by",
                                              "reservation", "uncontended=true", "power_policy", "valid_from_utc", "valid_until_utc"]}}}
    measure_json(work / "review-request.json", request)
    print(f"Prepared correctness/control, build resources and disassembly: {work / 'review-request.json'}", flush=True)
    print("STOPPED before runtime timing. Independent artifact review and a separate approved host window are required.", flush=True)


def measure_verify_artifacts(request: dict) -> None:
    for artifact in request["artifacts"]:
        path = Path(artifact["path"])
        if not path.is_file() or measure_hash(path) != artifact["sha256"]:
            raise RuntimeError(f"stale measurement artifact; new preparation/review required: {path}")


def measure_reference(reference: dict, lines: list[str], label: str) -> None:
    line = reference.get("line") if isinstance(reference, dict) else None
    if type(line) is not int or line < 1 or line > len(lines) or reference.get("text") != lines[line - 1]:
        raise RuntimeError(f"invalid disassembly reference: {label}")


def measure_review(request: dict, request_hash: str, path: Path) -> dict:
    review = json.loads(path.read_text(encoding="utf-8"))
    if (review.get("schema") != MEASURE_SCHEMA or review.get("approved") is not True
            or review.get("approval_scope") != "artifact-control-flow-review"
            or review.get("request_sha256") != request_hash or not review.get("reviewer")
            or not review.get("reviewed_at_utc")):
        raise RuntimeError("missing/stale independent artifact review; no automatic approval or timing fallback")
    reviewed = measure_utc(review["reviewed_at_utc"])
    if not measure_utc(request["prepared_at_utc"]) <= reviewed <= datetime.now(timezone.utc):
        raise RuntimeError("artifact review must follow exact preparation and may not be future-dated")
    acknowledgements = review.get("contract_acknowledgements", {})
    if any(acknowledgements.get(key) is not True for key in (
            "source_inputs_and_target_change_control", "same_backend_not_identical_failure_abi", "unavailable_allocations_not_zero")):
        raise RuntimeError("artifact reviewer has not acknowledged the source/control, failure-ABI and allocation boundaries")
    compiler = review.get("compiler_build_evidence", {})
    build_log = compiler.get("build_log", {})
    if (compiler.get("binary_sha256") != request["toolchain"]["gti"]["sha256"]
            or compiler.get("build_type") not in {"Release", "RelWithDebInfo", "MinSizeRel"}
            or not isinstance(compiler.get("source_head"), str)
            or not re.fullmatch(r"(?:[0-9a-fA-F]{40}|[0-9a-fA-F]{64})", compiler["source_head"])
            or not isinstance(build_log, dict) or not isinstance(build_log.get("path"), str)
            or not Path(build_log["path"]).is_absolute() or not isinstance(build_log.get("sha256"), str)):
        raise RuntimeError("missing exact external compiler source/optimized-build/binary/log provenance; workspace HEAD is not compiler build evidence")
    measure_verify_artifacts({"artifacts": [build_log]})
    proofs = review.get("artifact_proofs", {})
    for label, variants in request["programs"].items():
        for variant in ("direct", "dynamic"):
            key = f"{label}/{variant}"
            proof = proofs.get(key, {})
            allowed = {"matched-direct", "optimized-source-contract"} if variant == "direct" else {"retained-dispatch", "optimized-source-contract"}
            if (proof.get("classification") not in allowed or not proof.get("normal_path_description")
                    or not isinstance(proof.get("normal_path"), list) or not proof["normal_path"]):
                raise RuntimeError(f"missing explicit hosted-normal-path artifact review: {key}")
            lines = Path(variants[variant]["inspection"]["disassembly"]["stdout"]).read_text(encoding="utf-8").splitlines()
            for index, reference in enumerate(proof["normal_path"]):
                measure_reference(reference, lines, f"{key}/normal_path/{index}")
            measure_reference(proof.get("status_success"), lines, f"{key}/status_success")
            if label == "llvm-O3-native" and variant == "dynamic" and proof["classification"] != "retained-dispatch":
                raise RuntimeError("LLVM hosted workload has no reviewed retained indirect execution; same-planner consumer prerequisite remains open")
            if proof["classification"] == "retained-dispatch":
                for role in ("loop_header", "backedge", "indirect_call", "result_publication", "result_read", "checksum_consumption"):
                    measure_reference(proof.get(role), lines, f"{key}/{role}")
                if (not proof.get("indirect_result_flow_description") or proof.get("logical_calls_per_execution")
                        != request["inputs"]["logical_virtual_calls_per_dynamic_execution"]):
                    raise RuntimeError(f"missing reviewed result/checksum/call-count proof: {key}")
    return review


def measure_utc(value: str) -> datetime:
    result = datetime.fromisoformat(value.replace("Z", "+00:00"))
    if result.tzinfo is None or result.utcoffset().total_seconds() != 0:
        raise RuntimeError("approval times must carry an explicit UTC timezone")
    return result


def measure_host_plan(path: Path, request: dict, request_hash: str, review_hash: str) -> dict:
    plan = json.loads(path.read_text(encoding="utf-8"))
    if (plan.get("schema") != MEASURE_SCHEMA or plan.get("approved") is not True
            or plan.get("approval_scope") != "runtime-sampling" or plan.get("request_sha256") != request_hash
            or plan.get("review_sha256") != review_hash or plan.get("uncontended") is not True
            or plan.get("host_fingerprint_sha256") != request["host"]["fingerprint_sha256"]
            or not all(plan.get(key) for key in ("approved_by", "reservation", "power_policy", "valid_from_utc", "valid_until_utc"))):
        raise RuntimeError("missing/stale external uncontended-host approval; artifact review does not reserve a host")
    now = datetime.now(timezone.utc)
    if not measure_utc(plan["valid_from_utc"]) <= now <= measure_utc(plan["valid_until_utc"]):
        raise RuntimeError("runtime sampling is outside the explicitly approved host window")
    return plan


def measure_dispersion(values: list[float]) -> dict:
    middle = statistics.median(values)
    quartiles = statistics.quantiles(values, n=4, method="inclusive")
    return {"samples": len(values), "median_seconds": middle, "min_seconds": min(values),
            "max_seconds": max(values), "mad_seconds": statistics.median(abs(value - middle) for value in values),
            "iqr_seconds": quartiles[2] - quartiles[0]}


def measure_sample(executable: str, root: Path, env: dict[str, str], repetitions: int,
                   deadline: datetime) -> dict:
    started = time.perf_counter_ns()
    for _ in range(repetitions):
        remaining = (deadline - datetime.now(timezone.utc)).total_seconds()
        if remaining <= 0:
            raise RuntimeError("approved host window ended during runtime sampling")
        result = subprocess.run([executable], cwd=root, env=env, capture_output=True, check=False, timeout=min(240, remaining))
        if (result.returncode, result.stdout, result.stderr) != (0, b"", b""):
            raise AssertionError(f"timed artifact changed observable: {executable}: {result}")
    elapsed = (time.perf_counter_ns() - started) / 1e9
    return {"command": [executable], "repetitions": repetitions, "batch_wall_seconds": elapsed,
            "per_process_wall_seconds": elapsed / repetitions}


def measure_run(gti: Path, root: Path, work: Path, env: dict[str, str], arguments) -> None:
    request_path = work / "review-request.json"
    request_hash = measure_hash(request_path)
    request = json.loads(request_path.read_text(encoding="utf-8"))
    if (request.get("schema") != MEASURE_SCHEMA or request.get("phase") != "prepared-no-runtime-timing"
            or request.get("root") != str(root) or request.get("options") != measure_options(arguments)
            or request["toolchain"]["gti"]["path"] != str(gti)
            or request.get("environment") != {name: env.get(name) for name in MEASURE_ENVIRONMENT}
            or request.get("environment_sha256") != measure_digest(env)):
        raise RuntimeError("prepared source/options/compiler/environment identity changed; prepare and review again")
    review_path, host_path = arguments.measure_review.resolve(), arguments.measure_host_plan.resolve()
    review_hash, host_hash = measure_hash(review_path), measure_hash(host_path)
    measure_verify_artifacts(request)
    review = measure_review(request, request_hash, review_path)
    host_plan = measure_host_plan(host_path, request, request_hash, review_hash)
    deadline = measure_utc(host_plan["valid_until_utc"])
    run = work / ("run-" + datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S%fZ"))
    run.mkdir()
    host = measure_host(root, env, run)
    if host["fingerprint_sha256"] != request["host"]["fingerprint_sha256"]:
        raise RuntimeError("measurement host changed; preparation and host approval must be repeated")
    report = {"schema": MEASURE_SCHEMA, "started_at_utc": measure_now(), "status": "in-progress",
              "request_sha256": request_hash, "review": {"path": str(review_path), "sha256": review_hash},
              "host_plan": {"path": str(host_path), "sha256": host_hash, "reservation": host_plan["reservation"]},
              "host": host, "options": request["options"], "pilots": [], "warmups": [], "samples": [],
              "compiler_build_evidence": review["compiler_build_evidence"],
              "runtime_rss": {}, "summaries": {}, "allocation": request["contract"]["allocation"],
              "interpretation": request["contract"], "artifact_classifications": {
                  key: proof["classification"] for key, proof in review["artifact_proofs"].items()}}

    bound_artifacts = [*request["artifacts"], review["compiler_build_evidence"]["build_log"]]
    artifact_stats = {artifact["path"]: (Path(artifact["path"]).stat().st_size,
                                        Path(artifact["path"]).stat().st_mtime_ns,
                                        Path(artifact["path"]).stat().st_ctime_ns) for artifact in bound_artifacts}

    def validate(*, full: bool = False) -> None:
        if (measure_hash(request_path) != request_hash or measure_hash(review_path) != review_hash
                or measure_hash(host_path) != host_hash):
            raise RuntimeError("review/request/host approval changed during sampling; measurements invalid")
        # Do not heat the compiler/binary caches by rehashing the whole evidence
        # set between samples. Full hashes bracket sampling; metadata changes
        # invalidate the run immediately, even if a file is later restored.
        for path, initial in artifact_stats.items():
            current = Path(path).stat()
            if (current.st_size, current.st_mtime_ns, current.st_ctime_ns) != initial:
                raise RuntimeError(f"artifact changed during sampling: {path}")
        if full:
            measure_verify_artifacts({"artifacts": bound_artifacts})
        measure_host_plan(host_path, request, request_hash, review_hash)

    try:
        labels = list(request["programs"])
        batches = {}
        validate(full=True)
        for label in labels:
            variants = request["programs"][label]
            # Recheck exact prepared native observables, including the changed
            # virtual-target control, before calibration. No compilation here.
            for variant in MEASURE_VARIANTS:
                result = measure_capture([variants[variant]["executable"]], root, env, run / f"check-{label}-{variant}")
                measure_expect(result, 1 if variant == "control" else 0)
            pilots = {}
            for variant in ("direct", "dynamic", "startup"):
                pilot = measure_sample(variants[variant]["executable"], root, env, 1, deadline)
                report["pilots"].append({"endpoint": label, "variant": variant, **pilot})
                pilots[variant] = pilot["per_process_wall_seconds"]
            common = min(arguments.measure_max_batch,
                         max(1, math.ceil(arguments.measure_target_seconds / min(pilots["direct"], pilots["dynamic"]))))
            batches[label] = {"direct": common, "dynamic": common,
                              "startup": min(arguments.measure_max_batch, max(1, math.ceil(arguments.measure_target_seconds / pilots["startup"])))}
        report["batch_repetitions"] = batches
        report["calibration_scope"] = "fixed source inputs/builds; shared direct/dynamic process repetitions, capped, duration target only (not a performance threshold)"
        for warmup, rounds in ((True, 2), (False, arguments.measure_samples)):
            for round_index in range(rounds):
                validate()
                endpoint_order = labels if round_index % 2 == 0 else list(reversed(labels))
                for endpoint_index, label in enumerate(endpoint_order):
                    order = ["direct", "dynamic", "startup"]
                    if (round_index + endpoint_index) % 2:
                        order.reverse()
                    for variant in order:
                        sample = measure_sample(request["programs"][label][variant]["executable"], root, env, batches[label][variant], deadline)
                        report["warmups" if warmup else "samples"].append({"round": round_index,
                            "endpoint": label, "variant": variant, "order_in_round": len(report["warmups" if warmup else "samples"]), **sample})
                measure_json(run / "results.json", report)
        for label in labels:
            report["summaries"][label] = {}
            for variant in ("direct", "dynamic", "startup"):
                values = [sample["per_process_wall_seconds"] for sample in report["samples"]
                          if sample["endpoint"] == label and sample["variant"] == variant]
                report["summaries"][label][variant] = measure_dispersion(values)
                validate()
                rss = measure_capture([request["programs"][label][variant]["executable"]], root, env,
                                      run / f"runtime-rss-{label}-{variant}", resources=True,
                                      timeout=min(240, max(0.001, (deadline - datetime.now(timezone.utc)).total_seconds())))
                measure_expect(rss, 0)
                report["runtime_rss"][f"{label}/{variant}"] = rss
            summary = report["summaries"][label]
            summary["dynamic_to_direct_process_median_ratio"] = summary["dynamic"]["median_seconds"] / summary["direct"]["median_seconds"]
        validate(full=True)
        report["host_after_sampling"] = measure_host(root, env, run / "after-sampling")
        if report["host_after_sampling"]["fingerprint_sha256"] != host["fingerprint_sha256"]:
            raise RuntimeError("host CPU/OS identity changed during sampling")
        report.update(status="measured-not-performance-acceptance", finished_at_utc=measure_now())
    except BaseException as error:
        report.update(status="invalid-or-incomplete", error=str(error), finished_at_utc=measure_now())
        raise
    finally:
        measure_json(run / "results.json", report)
    print(f"Execution-only samples and dispersion retained: {run / 'results.json'}", flush=True)
    print("No speedup/parity/zero-allocation or acceptance claim is made; inspect contracts, review and missing provider evidence.", flush=True)


def measure_main(gti: Path, root: Path, env: dict[str, str], arguments) -> None:
    if arguments.cases:
        raise ValueError("--measure and --case are separate opt-in workflows")
    if arguments.measure_samples < 9 or arguments.measure_max_batch < 1 or arguments.measure_max_batch > 64:
        raise ValueError("measurement requires >=9 sample rounds and 1..64 maximum process repetitions")
    if not math.isfinite(arguments.measure_target_seconds) or not 0.1 <= arguments.measure_target_seconds <= 5.0:
        raise ValueError("calibration batch target must be finite and in 0.1..5 seconds")
    measure_sources(arguments.measure_count)
    if bool(arguments.measure_review) != bool(arguments.measure_host_plan):
        raise ValueError("runtime timing requires BOTH independent --measure-review and external --measure-host-plan")
    work = arguments.measure.resolve()
    if arguments.measure_review:
        measure_run(gti, root, work, env, arguments)
    else:
        measure_prepare(gti, root, work, env, arguments)



@dataclass(frozen=True)
class DispatchCase:
    source_text: str
    context: CaseContext
    kind: str
    expected_exit: int = 0
    failure_needle: str | None = None
    cpp_limitation: str | None = None
    endpoints: tuple[Endpoint, ...] = ENDPOINTS
    cpp_divergence: tuple[int, str] | None = None

    @property
    def is_control(self) -> bool:
        return self.kind in {"backend-rejection", "source-rejection"}

    def sidecar_record(self) -> dict:
        endpoints = (tuple(endpoint for endpoint in ENDPOINTS if endpoint.backend == "llvm")
                     if self.is_control else self.endpoints)
        expectation = {"kind": self.kind, "expected_exit": self.expected_exit,
                       "failure_needle": self.failure_needle,
                       "cpp_limitation": self.cpp_limitation}
        if self.cpp_divergence:
            expectation["cpp_divergence"] = {"exit": self.cpp_divergence[0],
                                             "stderr": self.cpp_divergence[1]}
        if self.kind == "backend-rejection":
            expectation.update(diagnostic="GTI-B0003", verified_source_mir=True,
                               artifact_preservation="absent-and-existing", no_object_publication=True)
            if self.context.identity.startswith(UNSTAGED_BASE):
                expectation["lifetime_check_diagnostics"] = list(UNSTAGED_BASE_DIAGNOSTICS)
        elif self.kind == "source-rejection":
            expectation.update(diagnostic="GTI-S", forbidden_diagnostic="GTI-B0003",
                               exact_code=SOURCE_REJECTION_CODES.get(self.context.identity),
                               artifact_preservation="existing")
        elif self.kind == "wrong-cleanup-trace":
            expectation.update(required_diagnostics=["GTI-R0014", "primary [GTI-R0002]"],
                               original_source_attribution=True, positive_failure_oracle_must_reject=True)
        elif self.kind == "defined-failure":
            expectation.update(required_diagnostic="GTI-R0002", forbidden_diagnostic="GTI-R0014",
                               original_source_attribution=True)
        if not self.is_control:
            expectation.update(stdout="", stderr="" if self.kind == "success" else "source-attributed-failure")
        return {
            "context": self.context.record(),
            "role": "expected-rejection-control" if self.is_control else "positive-admission",
            "observation": {
                "endpoints": [asdict(endpoint) for endpoint in endpoints],
                "setup": {"cwd": "repository-root", "environment": "copy-inherited",
                          "environment_overrides": {"NO_COLOR": "1"}, "argv": [],
                          "extra_native_inputs": [], "build_timeout": 240,
                          "run_timeout": None if self.is_control else 15},
                "expectation": expectation,
            },
        }


def dispatch_cases(root: Path) -> dict[str, DispatchCase]:
    """One byte/role authority for default execution and evidence listing."""
    cases = {}

    def add(name, source, kind="success", origin=None, expected_exit=0,
            failure_needle=None, cpp_limitation=None, endpoints=ENDPOINTS):
        if name in cases:
            raise ValueError(f"duplicate dispatch case: {name}")
        context = CaseContext(
            provider="llvm_dispatch_execution", identity=name,
            source=origin or f"inline/{name}.gti",
            source_sha256=hashlib.sha256(source.encode("utf-8")).hexdigest(),
            source_kind="repository" if origin else "inline",
            materialized_name=f"{name}.gti",
            execution_profile="concurrent" if name in CONCURRENT_CASES else "single-threaded",
            loading="repository-source" if origin else "materialized-source-with-inherited-compiler-environment",
            observation="dispatch-rejection-control" if kind in {"backend-rejection", "source-rejection"}
                        else "dispatch-native-and-supported-comparator-execution",
            unresolved=("host-target-applicability", "effective-compiler-environment",
                        "implicit-toolchain-runtime", "compiler-build-source-identity"))
        cases[name] = DispatchCase(source, context, kind, expected_exit,
                                   failure_needle, cpp_limitation, endpoints,
                                   CPP_DIVERGENCES.get(name))

    promotion_source = r'''
import std.vector;
import std.string;
mut int calls = 0;
mut int expected_calls = 62;
interface Area { int area(); };
class Square : public Area {
  int side;
public:
  Square(int side) : side(side) {}
  int area() override { calls++; return this.side * this.side; }
};
class Circle : public Area {
  int radius;
public:
  Circle(int radius) : radius(radius) {}
  int area() override { calls++; return 3 * this.radius * this.radius; }
};
class Audit {
public:
  Audit() {}
  ~Audit() { int checked = 1 / (calls == expected_calls ? 1 : 0); }
};
int sum_areas(Area& item, int count) {
  mut int sum = 0;
  for (mut int i = 0; i < count; i++) { sum += item.area() + i % 7; }
  return sum;
}
int main(int argc, std::vector<std::string> argv) {
  Audit audit{};
  Square square{argc + 1};
  Circle circle{argc + 2};
  int first = sum_areas(circle, 31);
  int second = sum_areas(square, 31);
  int expected = 31 * (3 * (argc + 2) * (argc + 2) + (argc + 1) * (argc + 1)) + 174;
  return first + second == expected && calls == 62 ? 0 : 1;
}
'''
    add("guarded-polymorphic-sums", promotion_source)
    promotion_failure = promotion_source.replace(
        "this.side * this.side", "this.side / (this.side - 2)").replace(
        "expected_calls = 62", "expected_calls = 32")
    add("guarded-polymorphic-sum-failure", promotion_failure,
        kind="defined-failure", expected_exit=70,
        failure_needle="this.side / (this.side - 2)")
    add("guarded-polymorphic-wrong-cleanup", promotion_failure.replace(
        "expected_calls = 32", "expected_calls = 33"),
        kind="wrong-cleanup-trace", expected_exit=70,
        failure_needle="this.side / (this.side - 2)")

    for name, relative in SUCCESS_FILES.items():
        add(name, (root / relative).read_text(encoding="utf-8"), origin=relative,
            cpp_limitation=CPP_LIMITATIONS.get(name),
            endpoints=TRANSFER_ENDPOINTS if name.startswith("fresh-hierarchy-") or name in {"inline-hierarchy-fields", "hierarchy-reference-results", "nested-hierarchy-transfer", "polymorphic-owners", "virtual-signatures", "fresh-publication", "inline-slots", "owned-transfers", "consuming-receivers", "closure-models", "abstract-phases", "temporary-receivers", "replacements", "hierarchy-arrays", "field-default-closure-former-reject", "program-storage", "shared-polymorphic-owners", "lifecycle-phases", "generated-empty-former-reject", "hierarchy-payloads", "payload-moves", "borrowed-carriers", "moved-carriers", "owned-base-arguments", "reference-base-arguments", "virtual-text-relays", "selected-relays", "returned-siblings", "exchanged-transfers", "upcast-carriers"} else ENDPOINTS)
    for name, source in SUCCESS_SOURCES.items():
        add(name, source)
    for name, (source, expected_exit) in TRANSFER_SUCCESS_SOURCES.items():
        add(name, source, expected_exit=expected_exit, endpoints=TRANSFER_ENDPOINTS)
    for name, source in OWNED_BASE_SOURCES.items():
        add(name, source, endpoints=TRANSFER_ENDPOINTS, cpp_limitation=OWNED_BASE_CPP_LIMITATION)
    for name, (body, trace, needle) in OWNED_BASE_FAILURES.items():
        add(name, OWNED_BASE_FAILURE_PRELUDE.replace("EXPECTED_TRACE", trace) + body,
            "defined-failure", expected_exit=70, failure_needle=needle,
            endpoints=TRANSFER_ENDPOINTS, cpp_limitation=OWNED_BASE_CPP_LIMITATION)
        add(owned_base_wrong_cleanup(name),
            OWNED_BASE_FAILURE_PRELUDE.replace("EXPECTED_TRACE", trace + "0") + body,
            "wrong-cleanup-trace", expected_exit=70, failure_needle=needle,
            endpoints=LLVM_TRANSFER_ENDPOINTS)
    source = (root / SUCCESS_FILES["static-dispatch"]).read_text(encoding="utf-8")
    nested = (root / SUCCESS_FILES["nested-hierarchy-transfer"]).read_text(encoding="utf-8")
    nested_failure = nested.replace("// NESTED_TRANSFER_MAIN", """
class Guard {
public:
  ~Guard() {
    if (events != 321) { int zero = 0; int checked_cleanup = 1 / zero; }
  }
public:
  Guard() = default;
};
""").replace("int main() {", "int main() { Guard guard{};").replace(
        "read(last.inner.second) != 2) { return 2; }",
        "read(last.inner.second) != 2) { return 2; }\n    int zero = 0; return 120 / zero;")
    add("nested-transfer-failure", nested_failure, "defined-failure", expected_exit=70,
        failure_needle="return 120 / zero;", endpoints=TRANSFER_ENDPOINTS)
    add("nested-transfer-wrong-cleanup", nested_failure.replace("events != 321", "events != 312"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle="return 120 / zero;",
        endpoints=TRANSFER_ENDPOINTS)
    reference = (root / SUCCESS_FILES["hierarchy-reference-results"]).read_text(encoding="utf-8")
    reference_prefix, _ = reference.split("// REFERENCE_RESULTS_MAIN\n", 1)
    add("shared-owner-reference", reference_prefix + """
int main() {
  {
    auto first = std::make_shared<Record>();
    {
      auto second = first.clone();
      if (second->read_view().read() != 7 || second->root_view().root_value() != 31) { return 1; }
    }
    if (events != 12 || first->leaf.read() != 7) { return 2; }
  }
  return events == 1234 ? 0 : 3;
}
""", endpoints=TRANSFER_ENDPOINTS, cpp_limitation=CPP_LIMITATIONS["shared-owner-reference"])
    add("reject-source-reset-retained-view", reference_prefix + """
int main() {
  mut auto owner = std::make_unique<Record>();
  Reader& view = owner->read_view();
  owner.reset();
  return view.read();
}
""", "source-rejection")
    owner_failure = reference_prefix + """
class Guard {
public:
  ~Guard() {
    if (events != 1234) { int divisor = 0; int checked_cleanup = 1 / divisor; }
  }
public:
  Guard() = default;
};
int main() {
  Guard guard{};
  auto owner = std::make_unique<Record>();
  return owner->leaf.fail(0);
}
"""
    add("owner-reference-failure", owner_failure, "defined-failure", expected_exit=70,
        failure_needle="return 120 / divisor;", endpoints=TRANSFER_ENDPOINTS,
        cpp_limitation=CPP_LIMITATIONS["owner-reference-failure"])
    add("owner-failure-before-reference", owner_failure.replace(
        "return owner->leaf.fail(0);", "return owner->checked_view(0).read();"),
        "defined-failure", expected_exit=70, failure_needle="checked_before_view = 120 / divisor;",
        endpoints=TRANSFER_ENDPOINTS, cpp_limitation=CPP_LIMITATIONS["owner-failure-before-reference"])
    add("owner-reference-wrong-cleanup", owner_failure.replace("events != 1234", "events != 1235"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle="return 120 / divisor;",
        endpoints=LLVM_TRANSFER_ENDPOINTS)
    if source.count(ALIAS_ANCHOR) != 1:
        raise AssertionError("borrowed-view anchor is not unique")
    add("borrowed-dispatch", source.replace(ALIAS_ANCHOR, ALIAS_ANCHOR + '\n    {\n      Reader& view = value;\n      if (view.read(1) != 11) { return 6; }\n      if (via_reader(view, 2) != 12) { return 7; }\n      Reader& second = view;\n      if (via_reader(second, 3) != 13) { return 8; }\n    }\n    {\n      mut Root& root_view = value;\n      if (root_view.base_value() != 7) { return 9; }\n      root_view.set_base(9);\n      if (root_view.base_value() != 9) { return 10; }\n      root_view.set_base(7);\n    }\n    {\n      mut Writer& view = value;\n      via_writer(view, 23);\n    }\n    if (!via_truth(value, true)) { return 11; }\n'))
    add("borrowed-mut-reference-chain", source.replace(ALIAS_ANCHOR, ALIAS_ANCHOR + '\n    {\n      mut Writer& view = value;\n      { mut Writer& second = view; via_writer(second, 23); }\n    }\n    if (!via_truth(value, true)) { return 6; }\n'),
        cpp_limitation=CPP_LIMITATIONS["borrowed-mut-reference-chain"])
    lifecycle_origin = "tests/fixtures/llvm_dispatch_execution_lifecycle.gti"
    lifecycle = (root / lifecycle_origin).read_text(encoding="utf-8")
    marker = "// DISPATCH_LIFECYCLE_MAIN\n"
    if lifecycle.count(marker) != 1:
        raise AssertionError("lifecycle main marker is not unique")
    add("virtual-failure-cleanup", lifecycle, "defined-failure", lifecycle_origin, 70,
        "return 120 / divisor;")
    move_anchor = "  Leaf value{7};"
    if lifecycle.count(move_anchor) != 1:
        raise AssertionError("fresh move failure anchor is not unique")
    add("generated-move-virtual-failure",
        lifecycle.replace(move_anchor, "  Leaf original{7};\n  Leaf value = std::move(original);"),
        "defined-failure", expected_exit=70, failure_needle="return 120 / divisor;",
        endpoints=TRANSFER_ENDPOINTS)
    add("constructor-rollback", lifecycle.split(marker, 1)[0] + ROLLBACK_MAIN,
        "defined-failure", expected_exit=70, failure_needle="quotient(12 / divisor)")
    prefix = lifecycle.split(marker, 1)[0]
    add("inline-field-virtual-failure", prefix + """
struct Holder { mut Leaf leaf{7};  public: Holder() = default; };
int main() {
  Guard guard{};
  Holder holder{};
  return invoke_failure(holder.leaf, 0);
}
""", "defined-failure", expected_exit=70, failure_needle="return 120 / divisor;",
        endpoints=TRANSFER_ENDPOINTS, cpp_limitation=CPP_LIMITATIONS["inline-field-virtual-failure"])
    add("inline-field-constructor-rollback", prefix + """
struct Holder {
  mut Leaf first{7};
  mut Leaf second;
  Holder() : second(Leaf(0)) {}
  ~Holder() { record(9); }
};
int main() {
  expected_cleanup = 1231221321;
  Guard guard{};
  Holder holder{};
  return 0;
}
""", "defined-failure", expected_exit=70, failure_needle="quotient(12 / divisor)",
        endpoints=TRANSFER_ENDPOINTS, cpp_limitation=CPP_LIMITATIONS["inline-field-constructor-rollback"])
    add("inline-field-wrong-cleanup-trace",
        cases["inline-field-constructor-rollback"].source_text.replace(
            "expected_cleanup = 1231221321;", "expected_cleanup = 1231221322;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle="quotient(12 / divisor)",
        endpoints=LLVM_TRANSFER_ENDPOINTS)
    anchor = "mut int expected_cleanup = 1234321;"
    if lifecycle.count(anchor) != 1:
        raise AssertionError("cleanup oracle mutation anchor is not unique")
    add("cleanup-oracle-wrong-trace", lifecycle.replace(anchor, "mut int expected_cleanup = 1234322;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle="return 120 / divisor;")
    owners = (root / SUCCESS_FILES["polymorphic-owners"]).read_text(encoding="utf-8")
    owners_marker = "// POLYMORPHIC_OWNERS_MAIN\n"
    if owners.count(owners_marker) != 1:
        raise AssertionError("polymorphic owner main marker is not unique")
    owners_prefix = owners.split(owners_marker, 1)[0]
    owner_failure = owners_prefix + """int main() {
  expected_cleanup = 1263549;
  Guard guard{};
  std::unique_ptr<Reader> first = make_reader(false);
  std::unique_ptr<Root> owner = std::upcast_unique<Root, Leaf>(std::make_unique<Leaf>(6));
  return invoke_failure(*owner, 0);
}
"""
    add("polymorphic-owner-virtual-failure", owner_failure, "defined-failure",
        expected_exit=70, failure_needle="return 120 / divisor;", endpoints=TRANSFER_ENDPOINTS)
    add("polymorphic-owner-wrong-cleanup",
        owner_failure.replace("expected_cleanup = 1263549;", "expected_cleanup = 1263548;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle="return 120 / divisor;",
        endpoints=TRANSFER_ENDPOINTS)
    add("polymorphic-owner-constructor-rollback", owners_prefix + """int main() {
  expected_cleanup = 149;
  Guard guard{};
  std::unique_ptr<Reader> first = make_reader(false);
  std::unique_ptr<Reader> failed = std::upcast_unique<Reader, Leaf>(std::make_unique<Leaf>(0));
  return 0;
}
""", "defined-failure", expected_exit=70, failure_needle="payload(12 / payload)",
        endpoints=TRANSFER_ENDPOINTS)
    signatures = (root / SUCCESS_FILES["virtual-signatures"]).read_text(encoding="utf-8")
    signatures_marker = "// VIRTUAL_SIGNATURES_MAIN\n"
    if signatures.count(signatures_marker) != 1:
        raise AssertionError("virtual signature main marker is not unique")
    signature_failure = signatures.split(signatures_marker, 1)[0] + """int main() {
  expected_cleanup = 3;
  Guard guard{};
  mut Box box{};
  Tracked held{3};
  Shape& shape = box;
  Point failed = shape.corner(0);
  return failed.x;
}
"""
    signature_needle = "return Point(this.origin.x * 12 / scale"
    add("virtual-signature-failure", signature_failure, "defined-failure",
        expected_exit=70, failure_needle=signature_needle, endpoints=TRANSFER_ENDPOINTS)
    add("virtual-signature-wrong-cleanup",
        signature_failure.replace("expected_cleanup = 3;", "expected_cleanup = 4;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=signature_needle,
        endpoints=TRANSFER_ENDPOINTS)
    publication = (root / SUCCESS_FILES["fresh-publication"]).read_text(encoding="utf-8")
    publication_marker = "// FRESH_PUBLICATION_MAIN\n"
    if publication.count(publication_marker) != 1:
        raise AssertionError("fresh publication main marker is not unique")
    publication_prefix = publication.split(publication_marker, 1)[0]
    temporary_failure = publication_prefix + """int main() {
  expected_cleanup = 12634;
  Guard guard{};
  return Leaf(2).fail(0);
}
"""
    add("fresh-temporary-virtual-failure", temporary_failure, "defined-failure",
        expected_exit=70, failure_needle="return 120 / divisor;", endpoints=TRANSFER_ENDPOINTS)
    add("fresh-temporary-wrong-cleanup",
        temporary_failure.replace("expected_cleanup = 12634;", "expected_cleanup = 12635;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle="return 120 / divisor;",
        endpoints=TRANSFER_ENDPOINTS)
    add("fresh-return-constructor-rollback", publication_prefix + """int main() {
  expected_cleanup = 121434;
  Guard guard{};
  Leaf held = make(3);
  Leaf failed = make(0);
  return failed.read() + held.read();
}
""", "defined-failure", expected_exit=70, failure_needle="payload(12 / payload)",
        endpoints=TRANSFER_ENDPOINTS)
    slots = (root / SUCCESS_FILES["inline-slots"]).read_text(encoding="utf-8")
    slots_marker = "// INLINE_SLOTS_MAIN\n"
    if slots.count(slots_marker) != 1:
        raise AssertionError("inline slot main marker is not unique")
    slot_failure = slots.split(slots_marker, 1)[0] + """int main() {
  expected_cleanup = 3;
  Guard guard{};
  mut GaugeSlot boxed{};
  boxed.replace(Logged(std::string("ab"), 3));
  mut GaugeSlot faulty{};
  faulty.replace(Faulty(0));
  return drive(faulty, 1) + drive(boxed, 1);
}
"""
    slot_needle = "int sample(int tick) mut override { return 120 / this.divisor; }"
    add("inline-slot-virtual-failure", slot_failure, "defined-failure",
        expected_exit=70, failure_needle=slot_needle, endpoints=TRANSFER_ENDPOINTS)
    add("inline-slot-wrong-cleanup",
        slot_failure.replace("expected_cleanup = 3;", "expected_cleanup = 4;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=slot_needle,
        endpoints=TRANSFER_ENDPOINTS)
    owned = (root / SUCCESS_FILES["owned-transfers"]).read_text(encoding="utf-8")
    owned_marker = "// OWNED_TRANSFERS_MAIN\n"
    if owned.count(owned_marker) != 1:
        raise AssertionError("owned transfer main marker is not unique")
    owned_failure = owned.split(owned_marker, 1)[0] + """int main() {
  expected_cleanup = 54;
  Guard guard{};
  Badge held = Badge(std::string("x"), 4);
  return divide(Badge(std::string("yy"), 5), 0) + held.code();
}
"""
    owned_needle = "int divide(Badge badge, int divisor) { return badge.code() / divisor; }"
    add("owned-transfer-failure", owned_failure, "defined-failure",
        expected_exit=70, failure_needle=owned_needle, endpoints=TRANSFER_ENDPOINTS)
    add("owned-transfer-wrong-cleanup",
        owned_failure.replace("expected_cleanup = 54;", "expected_cleanup = 55;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=owned_needle,
        endpoints=TRANSFER_ENDPOINTS)
    consuming = (root / SUCCESS_FILES["consuming-receivers"]).read_text(encoding="utf-8")
    consuming_marker = "// CONSUMING_RECEIVERS_MAIN\n"
    if consuming.count(consuming_marker) != 1:
        raise AssertionError("consuming receiver main marker is not unique")
    consuming_failure = consuming.split(consuming_marker, 1)[0] + """int main() {
  expected_cleanup = 68991;
  Guard guard{};
  Task held = Task(1, std::string("x"), 1);
  Runner runner = Runner(boxed(6, 0), 700);
  return std::move(runner).run(8) + held.rank();
}
"""
    consuming_needle = "return (input + taken.read() * 10 + int(this.label.size())) / this.divisor;"
    add("consuming-receiver-failure", consuming_failure, "defined-failure",
        expected_exit=70, failure_needle=consuming_needle, endpoints=TRANSFER_ENDPOINTS)
    add("consuming-receiver-wrong-cleanup",
        consuming_failure.replace("expected_cleanup = 68991;", "expected_cleanup = 68992;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=consuming_needle,
        endpoints=TRANSFER_ENDPOINTS)
    closures = (root / SUCCESS_FILES["closure-models"]).read_text(encoding="utf-8")
    closures_marker = "// CLOSURE_MODELS_MAIN\n"
    if closures.count(closures_marker) != 1:
        raise AssertionError("closure model main marker is not unique")
    closure_failure = closures.split(closures_marker, 1)[0] + """int main() {
  expected_cleanup = 748;
  Guard guard{};
  auto first = std::make_unique<Token>(8);
  std::unique_ptr<Callback> kept = boxed(
      [owned = std::move(first)](int input) -> int { return input + owned->read(); });
  auto second = std::make_unique<Token>(4);
  auto held = retained(
      [owned = std::move(second)](int input) -> int { return 840 / (input - owned->read()); });
  Token last = Token(7);
  Callback& view = held;
  return view.call(4) + kept->call(1) + last.read();
}
"""
    closure_needle = "return 840 / (input - owned->read());"
    add("closure-model-failure", closure_failure, "defined-failure",
        expected_exit=70, failure_needle=closure_needle, endpoints=TRANSFER_ENDPOINTS)
    add("closure-model-wrong-cleanup",
        closure_failure.replace("expected_cleanup = 748;", "expected_cleanup = 749;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=closure_needle,
        endpoints=TRANSFER_ENDPOINTS)
    phases = (root / SUCCESS_FILES["abstract-phases"]).read_text(encoding="utf-8")
    phases_marker = "// ABSTRACT_PHASES_MAIN\n"
    if phases.count(phases_marker) != 1:
        raise AssertionError("abstract phase main marker is not unique")
    phase_failure = phases.split(phases_marker, 1)[0] + """int main() {
  expected_cleanup = 12384;
  Guard guard{};
  Square square = Square(3);
  return square.ratio(0);
}
"""
    phase_needle = "int ratio(int divisor) { return this.area() / divisor; }"
    add("abstract-phase-failure", phase_failure, "defined-failure",
        expected_exit=70, failure_needle=phase_needle, endpoints=TRANSFER_ENDPOINTS)
    add("abstract-phase-wrong-cleanup",
        phase_failure.replace("expected_cleanup = 12384;", "expected_cleanup = 12385;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=phase_needle,
        endpoints=TRANSFER_ENDPOINTS)
    temporaries = (root / SUCCESS_FILES["temporary-receivers"]).read_text(encoding="utf-8")
    temporaries_marker = "// TEMPORARY_RECEIVERS_MAIN\n"
    if temporaries.count(temporaries_marker) != 1:
        raise AssertionError("temporary receiver main marker is not unique")
    temporary_failure = temporaries.split(temporaries_marker, 1)[0] + """int main() {
  expected_cleanup = 62;
  Guard guard{};
  Source kept = Source(2);
  return joined(false, 0) + kept.share(1);
}
"""
    temporary_needle = "virtual int share(int divisor) { return 60 / divisor; }"
    add("temporary-receiver-failure", temporary_failure, "defined-failure",
        expected_exit=70, failure_needle=temporary_needle, endpoints=TRANSFER_ENDPOINTS)
    add("temporary-receiver-wrong-cleanup",
        temporary_failure.replace("expected_cleanup = 62;", "expected_cleanup = 63;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=temporary_needle,
        endpoints=TRANSFER_ENDPOINTS)
    replacements = (root / SUCCESS_FILES["replacements"]).read_text(encoding="utf-8")
    replacements_marker = "// REPLACEMENTS_MAIN\n"
    if replacements.count(replacements_marker) != 1:
        raise AssertionError("replacement main marker is not unique")
    replacement_failure = replacements.split(replacements_marker, 1)[0] + """int main() {
  expected_cleanup = 72;
  Guard guard{};
  mut Square square = Square(2);
  Square kept = Square(7);
  square = make(0);
  return square.area() + kept.area();
}
"""
    replacement_needle = "Square make(int side) { return Square(12 / side); }"
    add("replacement-failure", replacement_failure, "defined-failure",
        expected_exit=70, failure_needle=replacement_needle, endpoints=TRANSFER_ENDPOINTS)
    add("replacement-wrong-cleanup",
        replacement_failure.replace("expected_cleanup = 72;", "expected_cleanup = 73;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=replacement_needle,
        endpoints=TRANSFER_ENDPOINTS)
    for name, (source, expected_exit) in LIFECYCLE_FORMER_REJECTS.items():
        add(name, source, expected_exit=expected_exit, endpoints=TRANSFER_ENDPOINTS)
    add("rollback-virtual-observation-former-reject", LIFECYCLE_ROLLBACK_FORMER_REJECT,
        "defined-failure", expected_exit=70,
        failure_needle="Derived(int divisor) : Base(), quotient(12 / divisor) {}",
        endpoints=TRANSFER_ENDPOINTS)
    captures_origin = "tests/fixtures/llvm_dispatch_hierarchy_captures.gti"
    captures = (root / captures_origin).read_text(encoding="utf-8")
    captures_marker = "// CAPTURES_MAIN\n"
    if captures.count(captures_marker) != 1:
        raise AssertionError("capture main marker is not unique")
    # The C++ backend does not represent these closure environments; each
    # program checks its own results and destructor IDs, so native O0-O3 need
    # no C++ comparator.
    add("hierarchy-captures", captures, origin=captures_origin,
        endpoints=LLVM_TRANSFER_ENDPOINTS)
    # A failure inside the closure ends both captures once, in reverse
    # declaration order, while unwinding.
    capture_failure = captures.split(captures_marker, 1)[0] + """int main() {
  expected_cleanup = 21;
  Guard guard{};
  return both(0);
}
"""
    capture_needle = "int read(int divisor) override { return this.scale * 12 / divisor; }"
    add("hierarchy-capture-failure", capture_failure, "defined-failure",
        expected_exit=70, failure_needle=capture_needle, endpoints=LLVM_TRANSFER_ENDPOINTS)
    add("hierarchy-capture-wrong-cleanup",
        capture_failure.replace("expected_cleanup = 21;", "expected_cleanup = 12;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=capture_needle,
        endpoints=LLVM_TRANSFER_ENDPOINTS)
    transfers_origin = "tests/fixtures/llvm_dispatch_closure_transfers.gti"
    transfers = (root / transfers_origin).read_text(encoding="utf-8")
    transfers_marker = "// TRANSFERS_MAIN\n"
    if transfers.count(transfers_marker) != 1:
        raise AssertionError("closure transfer main marker is not unique")
    # The C++ backend does not represent these copies and moves either; each
    # program checks its own results and destructor IDs.
    add("closure-transfers", transfers, origin=transfers_origin,
        endpoints=LLVM_TRANSFER_ENDPOINTS)
    # A failure in a closure holding a moved closure ends the inner capture
    # once while unwinding.
    transfer_failure = transfers.split(transfers_marker, 1)[0] + """int main() {
  expected_cleanup = 4;
  Guard guard{};
  return nested(0);
}
"""
    transfer_needle = "auto second = [inner = std::move(first)](int d) -> int { return inner() / d; };"
    add("closure-transfer-failure", transfer_failure, "defined-failure",
        expected_exit=70, failure_needle=transfer_needle, endpoints=LLVM_TRANSFER_ENDPOINTS)
    add("closure-transfer-wrong-cleanup",
        transfer_failure.replace("expected_cleanup = 4;", "expected_cleanup = 44;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=transfer_needle,
        endpoints=LLVM_TRANSFER_ENDPOINTS)
    thread_local_origin = "tests/fixtures/llvm_dispatch_thread_local_hierarchy.gti"
    add("thread-local-hierarchy-storage",
        (root / thread_local_origin).read_text(encoding="utf-8"),
        origin=thread_local_origin, endpoints=LLVM_TRANSFER_ENDPOINTS)
    payloads = (root / SUCCESS_FILES["hierarchy-payloads"]).read_text(encoding="utf-8")
    payloads_marker = "// PAYLOADS_MAIN\n"
    if payloads.count(payloads_marker) != 1:
        raise AssertionError("payload main marker is not unique")
    payload_failure = payloads.split(payloads_marker, 1)[0] + """int main() {
  expected_cleanup = 45;
  Guard guard{};
  Square kept = Square(5);
  Slot both = Slot::pair(Square(4), make(0));
  return measure(both) + kept.area();
}
"""
    payload_needle = "Square make(int side) { return Square(12 / side); }"
    add("hierarchy-payload-failure", payload_failure, "defined-failure",
        expected_exit=70, failure_needle=payload_needle, endpoints=TRANSFER_ENDPOINTS)
    add("hierarchy-payload-wrong-cleanup",
        payload_failure.replace("expected_cleanup = 45;", "expected_cleanup = 46;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=payload_needle,
        endpoints=TRANSFER_ENDPOINTS)
    moves = (root / SUCCESS_FILES["payload-moves"]).read_text(encoding="utf-8")
    moves_marker = "// PAYLOAD_MOVES_MAIN\n"
    if moves.count(moves_marker) != 1:
        raise AssertionError("payload move main marker is not unique")
    # A failure after a consuming value() moved its object out ends that
    # object once on the failure path, after an earlier one was destroyed.
    add("payload-move-failure", moves.split(moves_marker, 1)[0] + """int main() {
  int32_t kept = present(3);
  return unwrap(2, 0) + kept;
}
""", "defined-failure", expected_exit=70,
        failure_needle="return sample(taken) / divisor;",
        endpoints=TRANSFER_ENDPOINTS)
    lifecycle = (root / SUCCESS_FILES["lifecycle-phases"]).read_text(encoding="utf-8")
    lifecycle_marker = "// LIFECYCLE_MAIN\n"
    if lifecycle.count(lifecycle_marker) != 1:
        raise AssertionError("lifecycle main marker is not unique")
    lifecycle_rollback = lifecycle.split(lifecycle_marker, 1)[0] + """int main() {
  expected_cleanup = 241241;
  Guard guard{};
  Mid kept{};
  Leaf failed{0};
  return failed.read() + kept.read();
}
"""
    lifecycle_needle = "Leaf(int divisor) : Mid(), quotient(12 / divisor) {}"
    add("lifecycle-phase-rollback", lifecycle_rollback, "defined-failure",
        expected_exit=70, failure_needle=lifecycle_needle, endpoints=TRANSFER_ENDPOINTS)
    add("lifecycle-phase-wrong-cleanup",
        lifecycle_rollback.replace("expected_cleanup = 241241;", "expected_cleanup = 241242;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=lifecycle_needle,
        endpoints=TRANSFER_ENDPOINTS)
    shared = (root / SUCCESS_FILES["shared-polymorphic-owners"]).read_text(encoding="utf-8")
    shared_marker = "// SHARED_OWNERS_MAIN\n"
    if shared.count(shared_marker) != 1:
        raise AssertionError("shared owner main marker is not unique")
    shared_failure = shared.split(shared_marker, 1)[0] + """int main() {
  expected_cleanup = 76;
  Guard guard{};
  auto keep = std::make_shared<Square>(6);
  std::shared_ptr<Shape> shape =
      std::upcast_shared<Shape, Square>(std::make_shared<Square>(7));
  return shape->area(0) + keep->code();
}
"""
    shared_needle = "int area(int scale) override { return this.side * this.side / scale; }"
    add("shared-polymorphic-owner-failure", shared_failure, "defined-failure",
        expected_exit=70, failure_needle=shared_needle, endpoints=TRANSFER_ENDPOINTS,
        cpp_limitation="wrapping atomic read-modify-write")
    add("shared-polymorphic-owner-wrong-cleanup",
        shared_failure.replace("expected_cleanup = 76;", "expected_cleanup = 77;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=shared_needle,
        endpoints=TRANSFER_ENDPOINTS, cpp_limitation="wrapping atomic read-modify-write")
    storage = (root / SUCCESS_FILES["program-storage"]).read_text(encoding="utf-8")
    storage_marker = "// PROGRAM_STORAGE_MAIN\n"
    if storage.count(storage_marker) != 1:
        raise AssertionError("program storage main marker is not unique")
    add("program-storage-failure", storage.split(storage_marker, 1)[0] + """Square broken = scaled(0);

int main() { return broken.area() + square.area(); }
""", "defined-failure", expected_exit=70,
        failure_needle="Square scaled(int divisor) { return Square(12 / divisor); }",
        endpoints=TRANSFER_ENDPOINTS)
    arrays = (root / SUCCESS_FILES["hierarchy-arrays"]).read_text(encoding="utf-8")
    arrays_marker = "// HIERARCHY_ARRAYS_MAIN\n"
    if arrays.count(arrays_marker) != 1:
        raise AssertionError("hierarchy array main marker is not unique")
    arrays_prefix = arrays.split(arrays_marker, 1)[0]
    array_failure = arrays_prefix + """int main() {
  expected_cleanup = 14;
  Guard guard{};
  Square kept = Square(4);
  Square squares[3] = {Square(1), make(0), Square(3)};
  return squares[0].area() + kept.area();
}
"""
    array_field_failure = arrays_prefix + """int main() {
  expected_cleanup = 54;
  Guard guard{};
  Square kept = Square(4);
  Rack rack = Rack(5, 0);
  return rack.row[0].area() + kept.area();
}
"""
    array_field_first_failure = array_field_failure.replace(
        "row({Square(side), make(divisor)})", "row({make(divisor), Square(side)})"
    ).replace("expected_cleanup = 54;", "expected_cleanup = 4;")
    array_needle = "Square make(int side) { return Square(12 / side); }"
    add("hierarchy-array-failure", array_failure, "defined-failure",
        expected_exit=70, failure_needle=array_needle, endpoints=TRANSFER_ENDPOINTS)
    add("hierarchy-array-wrong-cleanup",
        array_failure.replace("expected_cleanup = 14;", "expected_cleanup = 15;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=array_needle,
        endpoints=TRANSFER_ENDPOINTS)
    add("hierarchy-array-field-failure", array_field_failure, "defined-failure",
        expected_exit=70, failure_needle=array_needle, endpoints=TRANSFER_ENDPOINTS)
    add("hierarchy-array-field-wrong-cleanup",
        array_field_failure.replace("expected_cleanup = 54;", "expected_cleanup = 55;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=array_needle,
        endpoints=TRANSFER_ENDPOINTS)
    add("hierarchy-array-field-first-failure", array_field_first_failure, "defined-failure",
        expected_exit=70, failure_needle=array_needle, endpoints=TRANSFER_ENDPOINTS)
    add("hierarchy-array-field-first-wrong-cleanup",
        array_field_first_failure.replace("expected_cleanup = 4;", "expected_cleanup = 5;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=array_needle,
        endpoints=TRANSFER_ENDPOINTS)
    siblings = (root / SUCCESS_FILES["returned-siblings"]).read_text(encoding="utf-8")
    siblings_marker = "// RETURNED_SIBLINGS_MAIN\n"
    if siblings.count(siblings_marker) != 1:
        raise AssertionError("returned sibling main marker is not unique")
    # The sibling's cleanup fails after the returned local was relocated into
    # the caller's storage: the callee's failure path destroys it, once.
    sibling_failure = siblings.split(siblings_marker, 1)[0] + """mut int32_t expected_cleanup = 0;

class Guard {
public:
  Guard() {}
  ~Guard() {
    // A wrong trace creates a SECOND failure while unwinding.
    int32_t checked_cleanup = 1 / (trace == expected_cleanup ? 1 : 0);
  }
};

int main() {
  expected_cleanup = 430291;
  Guard guard{};
  Obj result = build(1, 0);
  return 0;
}
"""
    sibling_needle = "~Base() { note(9 / this.divisor); }"
    add("returned-sibling-failure", sibling_failure, "defined-failure",
        expected_exit=70, failure_needle=sibling_needle, endpoints=TRANSFER_ENDPOINTS)
    add("returned-sibling-wrong-cleanup",
        sibling_failure.replace("expected_cleanup = 430291;", "expected_cleanup = 430292;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=sibling_needle,
        endpoints=TRANSFER_ENDPOINTS)
    exchanges = (root / SUCCESS_FILES["exchanged-transfers"]).read_text(encoding="utf-8")
    exchanges_marker = "// EXCHANGED_TRANSFERS_MAIN\n"
    if exchanges.count(exchanges_marker) != 1:
        raise AssertionError("exchanged transfer main marker is not unique")
    # A replacement that fails before its exchange leaves the element in
    # place; the earlier exchanged-out object and the element end once each.
    exchange_failure = exchanges.split(exchanges_marker, 1)[0] + """int main() {
  expected_cleanup = 15;
  Guard guard{};
  mut std::vector<Square> row{};
  row.push_back(Square(1));
  Square old = std::exchange(row[std::size_t(0)], Square(5));
  Square broken = std::exchange(row[std::size_t(0)], make(0));
  return old.area() + broken.area();
}
"""
    exchange_needle = "Square make(int side) { return Square(12 / side); }"
    add("exchanged-transfer-failure", exchange_failure, "defined-failure",
        expected_exit=70, failure_needle=exchange_needle, endpoints=TRANSFER_ENDPOINTS)
    add("exchanged-transfer-wrong-cleanup",
        exchange_failure.replace("expected_cleanup = 15;", "expected_cleanup = 16;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=exchange_needle,
        endpoints=TRANSFER_ENDPOINTS)
    lambda_exchange_failure = exchange_failure.replace(
        "int main() {", "int main() {\n  auto worker = []() -> int {").replace(
        "  return old.area() + broken.area();\n}",
        "  return old.area() + broken.area();\n  };\n  return worker();\n}")
    add("lambda-exchanged-transfer-failure", lambda_exchange_failure,
        "defined-failure", expected_exit=70, failure_needle=exchange_needle,
        endpoints=TRANSFER_ENDPOINTS)
    add("lambda-exchanged-transfer-wrong-cleanup",
        lambda_exchange_failure.replace("expected_cleanup = 15;", "expected_cleanup = 16;"),
        "wrong-cleanup-trace", expected_exit=70, failure_needle=exchange_needle,
        endpoints=TRANSFER_ENDPOINTS)
    for name, source in REJECTIONS.items():
        add(name, source, "backend-rejection")
    for name, source in SOURCE_REJECTIONS.items():
        add(name, source, "source-rejection")
    return cases


def evidence_cases(root: Path) -> dict[str, str]:
    return {name: case.source_text for name, case in dispatch_cases(root).items() if not case.is_control}


def evidence_profiles(root: Path) -> dict[str, tuple[str, ...]]:
    profiles = {
        "base-interface-adjustments": ("static-dispatch", "shipped-example",
                                       "inline-hierarchy-fields", "nested-object-former-reject",
                                       "inline-field-virtual-failure", "inline-field-constructor-rollback",
                                       "inline-field-wrong-cleanup-trace",
                                       "abstract-phases", "abstract-phase-failure",
                                       "abstract-phase-wrong-cleanup",
                                       "pure-active-phase-former-reject",
                                       "destructor-virtual-observation-former-reject",
                                       "destructor-helper-observation-former-reject",
                                       "read-borrow-cleanup-observation-former-reject",
                                       "mut-borrow-cleanup-observation-former-reject",
                                       "owned-destructor-observation-former-reject",
                                       "cleanup-helper-cycle-observation-former-reject",
                                       "stored-interface-reference"),
        "mut-borrow-scalar-bool": ("borrowed-dispatch", "borrowed-mut-reference-chain",
                                  "hierarchy-reference-results", "owner-reference-failure",
                                  "owner-reference-wrong-cleanup", "shared-owner-reference",
                                  "owner-failure-before-reference", "replacements",
                                  "borrowed-carriers", "selected-relays", "upcast-carriers"),
        "virtual-invocation": ("fresh-local-virtual-call", "scalar-state-virtual-control",
                               "static-dispatch", "dispatch-cost-correctness",
                               "guarded-polymorphic-sums", "guarded-polymorphic-sum-failure",
                               "guarded-polymorphic-wrong-cleanup",
                               "virtual-signatures", "virtual-signature-failure",
                               "virtual-signature-wrong-cleanup", "temporary-receivers",
                               "temporary-receiver-failure",
                               "temporary-receiver-wrong-cleanup",
                               "virtual-text-relays", "selected-relays"),
        "dispatch-lifecycle": ("virtual-failure-cleanup", "constructor-rollback",
                               "cleanup-oracle-wrong-trace", "nonobserving-cleanup-helper-cycle"),
        "fresh-local-generated-transfers": (
            "fresh-hierarchy-transfer", "fresh-hierarchy-copy-view",
            "nested-hierarchy-transfer", "nested-transfer-failure", "nested-transfer-wrong-cleanup",
            "generated-copy-former-reject", "generated-move-former-reject",
            "fresh-copy-former-cli-control", "generated-move-virtual-failure",
            "owned-transfers", "owned-transfer-failure", "owned-transfer-wrong-cleanup",
            "local-return-former-reject", "returned-owned-move",
            "hierarchy-arrays", "hierarchy-payloads", "moved-carriers",
            "moved-borrow-carrier-former-reject", "complete-polymorphic-swap",
            "function-pointer-fields",
            "returned-siblings",
            "returned-sibling-failure", "returned-sibling-wrong-cleanup",
            "exchanged-transfers", "exchanged-transfer-failure",
            "exchanged-transfer-wrong-cleanup", "lambda-exchanged-transfer-failure",
            "lambda-exchanged-transfer-wrong-cleanup"),
        "fresh-publication": (
            "fresh-publication", "fresh-return-former-reject",
            "fresh-value-argument-former-reject",
            "fresh-temporary-virtual-failure", "fresh-temporary-wrong-cleanup",
            "fresh-return-constructor-rollback"),
        "inline-polymorphic-slot": (
            "inline-slots", "inline-slot-virtual-failure", "inline-slot-wrong-cleanup",
            "field-default-closure-former-reject"),
        "consuming-receivers": (
            "consuming-receivers", "consuming-receiver-failure",
            "consuming-receiver-wrong-cleanup"),
        "hierarchy-replacement": (
            "replacements", "replacement-failure", "replacement-wrong-cleanup",
            "assignment-former-reject"),
        "hierarchy-arrays": (
            "hierarchy-arrays", "hierarchy-array-failure", "hierarchy-array-wrong-cleanup",
            "hierarchy-array-field-failure", "hierarchy-array-field-wrong-cleanup",
            "hierarchy-array-field-first-failure", "hierarchy-array-field-first-wrong-cleanup",
            "array-former-reject"),
        "program-hierarchy-storage": (
            "program-storage", "program-storage-failure", "global-former-reject",
            "thread-local-former-reject", "thread-local-copy-former-reject",
            "global-copy-former-reject"),
        "thread-local-hierarchy-storage": ("thread-local-hierarchy-storage",),
        "closure-transfers": (
            "closure-transfers", "closure-transfer-failure", "closure-transfer-wrong-cleanup"),
        "hierarchy-payloads": (
            "hierarchy-payloads", "hierarchy-payload-failure", "hierarchy-payload-wrong-cleanup",
            "payload-moves", "payload-move-failure"),
        "hierarchy-captures": (
            "hierarchy-captures", "hierarchy-capture-failure", "hierarchy-capture-wrong-cleanup"),
        "lifecycle-dispatch": (
            "lifecycle-phases", "lifecycle-phase-rollback", "lifecycle-phase-wrong-cleanup",
            "generated-empty-former-reject", "base-destructor-observation-former-reject",
            "base-helper-observation-former-reject",
            "cleanup-helper-cycle-base-phase-former-reject",
            "rollback-virtual-observation-former-reject"),
        "polymorphic-ownership": (
            "polymorphic-owners", "function-pointer-field-copies",
            "heap-polymorphic-owner-former-reject",
            "polymorphic-owner-virtual-failure", "polymorphic-owner-wrong-cleanup",
            "polymorphic-owner-constructor-rollback", "closure-models",
            "closure-model-failure", "closure-model-wrong-cleanup",
            "shared-polymorphic-owners", "shared-polymorphic-owner-failure",
            "shared-polymorphic-owner-wrong-cleanup"),
    }
    profiles["staged-base-initializers"] = (
        "owned-base-arguments", "reference-base-arguments", *OWNED_BASE_SOURCES,
        *OWNED_BASE_FAILURES,
        *(owned_base_wrong_cleanup(name) for name in OWNED_BASE_FAILURES))
    cases = evidence_cases(root)
    if {name for members in profiles.values() for name in members} != set(cases):
        raise AssertionError("dispatch profiles differ from default positive execution sources")
    return profiles


def evidence_manifest(root: Path) -> dict:
    origins = {name: case.context.source for name, case in dispatch_cases(root).items()
               if not case.is_control and case.context.source_kind == "repository"}
    return build_manifest("llvm_dispatch_execution", evidence_cases(root), evidence_profiles(root), origins,
                          execution_profiles={"thread-local-hierarchy-storage": "concurrent"})


def evidence_partition_policy(root: Path) -> dict[str, str]:
    del root
    return {"cases": "positive-admission", "controls": "expected-rejection-control"}


def evidence_context(root: Path) -> dict:
    cases = dispatch_cases(root)
    return build_context_sidecar(
        evidence_manifest(root),
        {name: case.sidecar_record() for name, case in cases.items() if not case.is_control},
        {name: case.sidecar_record() for name, case in cases.items() if case.is_control},
        partition_policy=evidence_partition_policy(root))


def main() -> None:
    if len(sys.argv) == 3 and sys.argv[1] == "--list-evidence":
        print(json.dumps(evidence_manifest(Path(sys.argv[2]).resolve()), sort_keys=True))
        return
    names = ("guarded-polymorphic-sums", "guarded-polymorphic-sum-failure",
             "guarded-polymorphic-wrong-cleanup", *SUCCESS_FILES, *SUCCESS_SOURCES, *TRANSFER_SUCCESS_SOURCES, "borrowed-dispatch", "borrowed-mut-reference-chain",
             "virtual-failure-cleanup", "generated-move-virtual-failure", "constructor-rollback", "cleanup-oracle-wrong-trace",
             "inline-field-virtual-failure", "inline-field-constructor-rollback",
             "inline-field-wrong-cleanup-trace", *REJECTIONS,
             "owner-reference-failure", "owner-reference-wrong-cleanup",
             "shared-owner-reference", "reject-source-reset-retained-view",
             "owner-failure-before-reference",
             "nested-transfer-failure", "nested-transfer-wrong-cleanup",
             "polymorphic-owner-virtual-failure", "polymorphic-owner-wrong-cleanup",
             "polymorphic-owner-constructor-rollback",
             "virtual-signature-failure", "virtual-signature-wrong-cleanup",
             "fresh-temporary-virtual-failure", "fresh-temporary-wrong-cleanup",
             "fresh-return-constructor-rollback",
             "inline-slot-virtual-failure", "inline-slot-wrong-cleanup",
             "owned-transfer-failure", "owned-transfer-wrong-cleanup",
             "consuming-receiver-failure", "consuming-receiver-wrong-cleanup",
             "closure-model-failure", "closure-model-wrong-cleanup",
             "abstract-phase-failure", "abstract-phase-wrong-cleanup",
             "temporary-receiver-failure", "temporary-receiver-wrong-cleanup",
             "replacement-failure", "replacement-wrong-cleanup",
             "hierarchy-array-failure", "hierarchy-array-wrong-cleanup",
             "hierarchy-array-field-failure", "hierarchy-array-field-wrong-cleanup",
            "hierarchy-array-field-first-failure", "hierarchy-array-field-first-wrong-cleanup",
             "returned-sibling-failure", "returned-sibling-wrong-cleanup",
             "exchanged-transfer-failure", "exchanged-transfer-wrong-cleanup",
             "lambda-exchanged-transfer-failure", "lambda-exchanged-transfer-wrong-cleanup",
             "program-storage-failure",
             "shared-polymorphic-owner-failure", "shared-polymorphic-owner-wrong-cleanup",
             *LIFECYCLE_FORMER_REJECTS, "rollback-virtual-observation-former-reject",
             "lifecycle-phase-rollback", "lifecycle-phase-wrong-cleanup",
             "hierarchy-payload-failure", "hierarchy-payload-wrong-cleanup",
             "payload-move-failure",
             *OWNED_BASE_SOURCES, *OWNED_BASE_FAILURES,
             *(owned_base_wrong_cleanup(name) for name in OWNED_BASE_FAILURES),
             "hierarchy-captures", "hierarchy-capture-failure", "hierarchy-capture-wrong-cleanup",
             "closure-transfers", "closure-transfer-failure", "closure-transfer-wrong-cleanup",
             "thread-local-hierarchy-storage", *SOURCE_REJECTIONS)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("gti", type=Path)
    parser.add_argument("root", type=Path)
    parser.add_argument("--case", action="append", choices=names, dest="cases")
    parser.add_argument("--measure", type=Path, metavar="EVIDENCE_DIR",
                        help="opt-in: prepare persistent artifacts and STOP; separate review+host approval unlock sampling")
    parser.add_argument("--measure-review", type=Path, help="independent artifact-bound coordinator review JSON")
    parser.add_argument("--measure-host-plan", type=Path, help="separate approved uncontended-host sampling window JSON")
    parser.add_argument("--measure-count", type=int, default=8_000_000)
    parser.add_argument("--measure-samples", type=int, default=9)
    parser.add_argument("--measure-target-seconds", type=float, default=0.5)
    parser.add_argument("--measure-max-batch", type=int, default=32)
    arguments = parser.parse_args()
    gti, root = arguments.gti.resolve(), arguments.root.resolve()
    selected = set(arguments.cases or names)
    env = os.environ.copy()
    env["NO_COLOR"] = "1"
    if arguments.measure:
        measure_main(gti, root, env, arguments)
        return
    if arguments.measure_review or arguments.measure_host_plan:
        parser.error("--measure-review/--measure-host-plan require --measure")
    specifications = dispatch_cases(root)
    if set(specifications) != set(names):
        raise AssertionError("dispatch selection differs from its shared case authority")
    with tempfile.TemporaryDirectory(prefix="gti-llvm-dispatch-") as temporary:
        work = Path(temporary)
        for name, specification in specifications.items():
            if name not in selected:
                continue
            if specification.kind == "backend-rejection":
                reject_case(gti, root, work, name, specification.source_text, env)
                continue
            if specification.kind == "source-rejection":
                case = work / name
                case.mkdir()
                source = case / specification.context.materialized_name
                source.write_text(specification.source_text, encoding="utf-8")
                for mode in ("O0", "O3"):
                    output = case / f"program-{mode}"
                    sentinel = b"existing source-rejection artifact\n"
                    output.write_bytes(sentinel)
                    result = invoke([str(gti), str(source), "--backend", "llvm",
                                     f"-{mode}", "-o", str(output)], root, env)
                    if (result.returncode != 65 or "GTI-S" not in result.stderr
                            or (name in SOURCE_REJECTION_CODES and
                                SOURCE_REJECTION_CODES[name] not in result.stderr)
                            or "GTI-B0003" in result.stderr
                            or output.read_bytes() != sentinel):
                        raise AssertionError(f"{name} {mode}: {result}")
                print(f"{name}: source rejection and artifact preservation passed", flush=True)
                continue
            if specification.context.source_kind == "repository":
                source = root / specification.context.source
                if source.read_text(encoding="utf-8") != specification.source_text:
                    raise AssertionError(f"dispatch source changed during execution: {source}")
            else:
                source = work / specification.context.materialized_name
                source.write_text(specification.source_text, encoding="utf-8")
            if specification.kind == "wrong-cleanup-trace":
                line = next(index for index, value in enumerate(specification.source_text.splitlines(), 1)
                            if specification.failure_needle in value)
                for endpoint in specification.endpoints:
                    case = work / f"{name}-{endpoint.backend}-{endpoint.optimization}-{endpoint.standard or 'native'}"
                    result = execute(gti, root, case, source, endpoint, env,
                                     concurrent=name in CONCURRENT_CASES)
                    if (endpoint.backend == "cpp" and specification.cpp_limitation
                            == "wrapping atomic read-modify-write"):
                        if (result.compile_returncode != 65 or "GTI-B0003" not in result.stderr
                                or specification.cpp_limitation not in result.stderr):
                            raise AssertionError(f"{name}: C++ wrapping rejection changed: {result}")
                        continue
                    divergence = specification.cpp_divergence
                    if divergence and endpoint.backend == "cpp":
                        if (result.error or result.returncode != divergence[0]
                                or divergence[1] not in result.stderr):
                            raise AssertionError(f"{name}: pinned C++ divergence changed: {result}")
                        continue
                    if (result.error or result.returncode != 70 or result.stdout
                            or "GTI-R0014" not in result.stderr
                            or "primary [GTI-R0002]" not in result.stderr
                            or f"{source.name}:{line}" not in result.stderr
                            or expected_failure(result, source, line)):
                        raise AssertionError(f"controlled wrong trace failed to discriminate: {endpoint}: {result}")
                print(f"{name}: secondary failure reproduced; positive oracle rejects the mutation", flush=True)
            else:
                execute_case(gti, root, work, name, source, env,
                             expected_exit=specification.expected_exit,
                             failure_needle=specification.failure_needle,
                             cpp_limitation=specification.cpp_limitation,
                             endpoints=specification.endpoints,
                             cpp_divergence=specification.cpp_divergence)


if __name__ == "__main__":
    main()
