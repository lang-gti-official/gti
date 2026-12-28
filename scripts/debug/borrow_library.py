#!/usr/bin/env python3

"""Mistakes in the standard library itself. Does the checker of RFC 0021 see them?

    python3 scripts/debug/borrow_library.py --compiler GTI --library DIR [--only GLOB] [--jobs N]

`GTI` is a compiler with the new check, and `DIR` the `stdlib` directory that belongs to it.
Each program gives one owner of the library one more public function `peek`, in a private copy
of `DIR`, and calls it. The function makes a mistake that an author of the library could make,
or does the same without the mistake. No user program can stand in for them, since only the
library may name the operations below its owners.

Today's checker refuses most of the wrong functions, so the new check runs beside its errors.
Some refusals come before anything that could be checked: such a program is `not judged`, and
that is no proof. An accepted wrong function fails the run, and so does a rejected right one.

`borrow_breaks.py` uses the same programs.
"""

from __future__ import annotations

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from fnmatch import fnmatchcase
from pathlib import Path
import re
import shutil
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from debug import borrow_reports, region_check
from debug.rust_borrow_comparison import ACCEPT, REJECT, invoke

NOT_JUDGED, UNSUPPORTED, ELSEWHERE = "not judged", "unsupported", "rejected in another function"


@dataclass(frozen=True)
class Owner:
    file: str
    # The line that opens the class.
    line: str
    module: str
    # A local `o` in `main`, and the argument of `o.peek`.
    make: str
    # The element: its type, a borrow of it, a `mut` borrow, and what `T` must be.
    element: str
    borrow: str
    exclusive: str
    needs: str
    # A local `own` of the same type, and a borrow from it.
    own: str
    own_borrow: str
    # What ends every element, and what may move them or replaces the value.
    reset: str
    change: str
    argument: str = "3"


COPYABLE = " requires std::copyable<T>"
SLOT = "this.slots[this.head].get()"
OWNERS = {
    "unique_ptr": Owner(
        "std/detail/memory_core.gti", "export class unique_ptr<T> {", "memory",
        "mut std::unique_ptr<int> o = std::make_unique<int>(1);", "T",
        "gti_internal::unique_owner_borrow(this.owner)", "gti_internal::unique_owner_borrow_mut(this.owner)",
        COPYABLE, "mut unique_ptr<T> own{};", "*own", "this.reset();", "this.owner = nullptr;"),
    # It only lends what it owns read-only.
    "shared_ptr": Owner(
        "std/memory.gti", "class shared_ptr<T> {", "memory",
        "mut std::shared_ptr<int> o = std::make_shared<int>(1);", "T", "*this", "", COPYABLE,
        "mut shared_ptr<T> own{};", "*own", "this.reset();",
        "mut shared_ptr<T> other{}; this.swap(other); other.reset();"),
    "vector": Owner(
        "std/vector.gti", "export class vector<std::vector_element T> {", "vector",
        "mut std::vector<int> o{}; o.push_back(1);", "T", "this.data.read(0u64)", "this.data.read_mut(0u64)",
        COPYABLE, "mut vector<T> own{};", "own.front()", "this.data.clear();", "this.push_back(extra);"),
    "list": Owner(
        "std/list.gti", "export class list<T> {", "list", "mut std::list<int> o{}; o.push_back(1);", "T",
        "this.slots[this.head - 1].get()", "this.slots[this.head - 1].get()", COPYABLE,
        "mut list<T> own{};", "own.front()", "this.slots.clear();", "this.push_back(extra);"),
    "deque": Owner(
        "std/deque.gti", "export class deque<T> {", "deque", "mut std::deque<int> o{}; o.push_back(1);", "T",
        SLOT, SLOT, COPYABLE, "mut deque<T> own{};", "own.front()", "this.slots.clear();",
        "this.push_back(extra);"),
    "map": Owner(
        "std/map.gti", "export class map<K, V, Compare = std::less<K>> {", "map",
        "mut std::map<int, int> o{}; o[1] = 1;", "V", "this.nodes[this.root - 1]->entry.second",
        "this.nodes[this.root - 1]->entry.second", " requires std::copyable<V>",
        "mut unique_ptr<V> own{};", "*own", "this.nodes.clear();",
        "this.nodes.push_back(unique_ptr<detail::map_node<K, V>>());"),
    "optional": Owner(
        "std/optional.gti", "export class optional<std::move_constructible T> {", "optional",
        "mut std::optional<int> o = 1;", "T", "this.value()", "this.value()", COPYABLE,
        "mut optional<T> own{};", "own.value()", "this.reset();",
        "this.state = detail::optional_state<T>::empty;"),
    "string": Owner(
        "std/string.gti", "  export class string {", "string", 'mut std::string o = "ab";', "char",
        "this.at(0u64)", "this.at(0u64)", "", 'mut string own = "cd";', "own.at(0u64)", "this.data.clear();",
        "this.push_back(extra);", "'c'"),
}


@dataclass(frozen=True)
class Change:
    """A program, and the function that one class of the library gets for it."""
    name: str
    expect: str
    file: str
    line: str
    function: str
    source: str


def _of_owner(name: str, o: Owner) -> list[Change]:
    e, head = o.element, f"  {o.element} peek({o.element} extra) mut{o.needs} "
    functions = [
        ("used_after_reset", REJECT, head + f"{{ {e}& kept = {o.borrow}; {o.reset} return kept; }}"),
        ("used_after_change", REJECT, head + f"{{ {e}& kept = {o.borrow}; {o.change} return kept; }}"),
        ("used_after_local_moved", REJECT,
         head + f"{{ {o.own} {e}& kept = {o.own_borrow}; {{ auto gone = std::move(own); }} return kept; }}"),
        ("local_returned", REJECT,
         f"  {e}& peek({e} extra) mut{o.needs} {{ {o.own} return {o.own_borrow}; }}"),
        ("copied_before_reset", ACCEPT, head + f"{{ {e} kept = {o.borrow}; {o.reset} return kept; }}")]
    if o.exclusive:
        functions += [
            ("lent_twice", REJECT, head + f"{{ mut {e}& kept = {o.exclusive}; mut {e}& other = {o.exclusive}; "
                                          "kept = other; return kept; }"),
            ("lent_once", ACCEPT, f"  mut {e}& peek({e} extra) mut{o.needs} {{ return {o.exclusive}; }}")]
    source = (f"import std.{o.module};\nint main() {{\n  {o.make}\n"
              f"  [[discard]] o.peek({o.argument});\n  return 0;\n}}\n")
    return [Change(f"{name}.{case}", expect, o.file, o.line, text + "\n", source) for case, expect, text in functions]


def _guards() -> list[Change]:
    """The value of a `mutex` is lent through a guard."""
    head = "  T peek(T extra) mut requires std::copyable<T> { mut auto guard = this.lock(); "
    source = ("//@ execution-profile: concurrent\nimport std.mutex;\nint main() {\n"
              "  mut std::mutex<int> o{1};\n  [[discard]] o.peek(3);\n  return 0;\n}\n")
    return [Change(f"mutex.{case}", expect, "std/mutex.gti", "class mutex<std::movable T> {", text + "\n", source)
            for case, expect, text in (
        ("used_after_unlock", REJECT, head + "T& kept = guard.get(); { auto gone = std::move(guard); } return kept; }"),
        ("lent_twice", REJECT, head + "mut T& kept = guard.get(); mut T& other = guard.get(); kept = other; return kept; }"),
        ("local_returned", REJECT, "  T& peek(T extra) mut requires std::copyable<T> "
                                   "{ mut auto guard = this.lock(); return guard.get(); }"),
        ("copied_before_unlock", ACCEPT, head + "T kept = guard.get(); { auto gone = std::move(guard); } return kept; }"),
        ("lent_once", ACCEPT, head + "mut T& kept = guard.get(); kept = extra; return kept; }"))]


UNIQUE = OWNERS["unique_ptr"]
CALLS_UNIQUE = _of_owner("unique_ptr", UNIQUE)[0].source
INLINE = ("std/polymorphic.gti", "export class inline_polymorphic<Interface, uint64_t Bytes, uint64_t Align> {")
CALLS_INLINE = """import std.polymorphic;
interface Shape { int sides(); };
class Square : public Shape { public: Square() {} int sides() override { return 4; } };
int main() {
  mut std::inline_polymorphic<Shape, 32, 8> o{};
  o.replace(Square());
  o.peek();
  return 0;
}
"""
READ, RESET = ("Interface& kept = gti_internal::polymorphic_storage_read(this.slot);",
               "gti_internal::polymorphic_storage_reset(this.slot);")
CHANGES = [change for name, owner in OWNERS.items() for change in _of_owner(name, owner)] + _guards() + [
    Change("unique_ptr.swapped_while_borrowed", REJECT, UNIQUE.file, UNIQUE.line,
           """  T peek(T extra) mut requires std::copyable<T> {
    mut gti_internal::unique_owner<T> empty = nullptr;
    T& kept = gti_internal::unique_owner_borrow(this.owner);
    gti_internal::unique_owner_swap(this.owner, empty);
    empty = nullptr;
    return kept;
  }
""", CALLS_UNIQUE)] + [
    Change(f"inline_polymorphic.{case}", expect, *INLINE,
           f"  void look(Interface& value) {{}}\n  void peek() mut {{ {READ} {body} }}\n", CALLS_INLINE)
    for case, expect, body in (("used_after_reset", REJECT, RESET + " this.look(kept);"),
                               ("used_before_reset", ACCEPT, "this.look(kept); " + RESET))]


def changed(library: Path, copy: Path, change: Change) -> Path:
    """A copy of `library` in which the class of `change` has its function."""
    shutil.copytree(library, copy)
    source = (copy / change.file).read_text(encoding="utf-8")
    start = source.find(change.line + "\n")
    public = source.find("public:\n", start)
    if start < 0 or public < 0:
        raise SystemExit(f"error: {change.file} of the library has no `{change.line.strip()}` to change")
    public += len("public:\n")
    (copy / change.file).write_text(source[:public] + change.function + source[public:], encoding="utf-8")
    return copy


def environment(copy: Path) -> list[str]:
    return [f"{region_check.ENVIRONMENT},beside-errors", f"GTI_STDLIB_PATH={copy}"]


def judge(compiler: Path, library: Path, change: Change, work: Path) -> tuple[str, str]:
    """What the check says about the function, and why."""
    copy, file = work / f"{change.name}.library", work / f"{change.name}.gti"
    file.write_text(change.source, encoding="utf-8")
    try:
        _, output = invoke(["/usr/bin/env", *environment(changed(library, copy, change)), str(compiler), file.name,
                            *borrow_reports.profile(change.source), "--emit-mir", "-o", f"{change.name}.mir"], work, 60)
    finally:
        shutil.rmtree(copy, ignore_errors=True)
    try:
        report = region_check.read(output)
    except region_check.NotJudged as error:
        refused = re.search(r"^region-check NOT JUDGED: (.*)", output, re.M)
        return NOT_JUDGED, refused[1] if refused else str(error)
    mine = [r for r in report.rejections if r.function.endswith("peek")]
    if mine:
        return REJECT, ", ".join(sorted({r.kind for r in mine}))
    verdicts = {verdict for body, verdict in report.bodies.values() if body.endswith("peek")}
    if verdicts - {"accepted"}:
        return UNSUPPORTED, ""
    # The report names only what is not accepted. `main` calls `peek`, so it was there to judge.
    return (ELSEWHERE, "") if report.rejections else (ACCEPT, "")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--library", type=Path, required=True)
    parser.add_argument("--only", action="append")
    parser.add_argument("--jobs", type=int, default=2)
    args = parser.parse_args()
    chosen = [c for c in CHANGES if not args.only or any(fnmatchcase(c.name, p) for p in args.only)]
    counts: Counter[tuple[str, str]] = Counter()
    with tempfile.TemporaryDirectory(prefix="gti-borrow-library-") as scratch, ThreadPoolExecutor(args.jobs) as pool:
        found = pool.map(lambda c: judge(args.compiler.resolve(), args.library.resolve(), c, Path(scratch)), chosen)
        failed = 0
        for change, (verdict, why) in zip(chosen, found):
            wrong = verdict not in (change.expect, NOT_JUDGED, UNSUPPORTED)
            failed += wrong
            counts[change.expect, verdict] += 1
            print(f"{'WRONG' if wrong else 'ok' if verdict == change.expect else 'open'}\t{change.name}\t"
                  f"must {change.expect}\t{verdict}\t{why}")
    for expect in (REJECT, ACCEPT):
        print(f"must {expect}: " + (", ".join(f"{n} {v}" for (e, v), n in counts.items() if e == expect) or "none"))
    return 1 if failed or not chosen else 0


if __name__ == "__main__":
    sys.exit(main())
