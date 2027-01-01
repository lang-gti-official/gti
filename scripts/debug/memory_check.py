"""Runs a GTI program under AddressSanitizer to see whether a borrow outlives its owner.

A verdict that agrees with rustc is still only two opinions. This is a third one that
reads no types: the program is built with the IR `gti` emits, instrumented, and run.

AddressSanitizer knows when heap storage ends and when a function returns. GTI's IR does
not say where a block ends, and neither does its MIR, so a local that ends before its
function would go unnoticed. `watch` therefore writes the end into the source: an object
declared before the local poisons the local's storage when it is destroyed, which is just
after the local is. A local that is moved from ends at the move, unless the program
assigns to it again. A parameter that is passed by value ends when its function returns,
which is after the function has destroyed it. The program that the compilers judge never
contains any of this.

A program need not exit with 0, so whoever runs one says which status is right.

Not seen, whatever the program does:

    a temporary that ends with its expression
    a write that changes a borrowed value in place (the wrong value may still show it)
    a wrong borrow that this run does not read through

`memory_check.py --compiler GTI --clang CLANG` runs programs whose answer is known: for
every way in which it sees a fault one with that fault, and right ones that are close to it.

It needs clang with AddressSanitizer of an LLVM no older than the one `gti` uses, and the
runtime library beside `gti`.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import os
from pathlib import Path
import re
import subprocess
import tempfile
from typing import Callable, Iterable

CLEAN, BAD_ACCESS, WRONG_VALUE, NOT_RUN = "clean", "bad access", "wrong value", "not run"

RUNTIME = """
#include <sanitizer/asan_interface.h>
#include <stdint.h>
static struct { const void *scope, *at; uint64_t size; } ended[64];
/* The calls that have not returned from a function with a watched parameter, and what ends
   with each. The function destroys its parameters after its variables, so the storage of a
   parameter may only end when the function returns. */
static _Thread_local struct { int count; struct { const void *at; uint64_t size; } ends[16]; } calls[256];
static _Thread_local int depth;
/* The storage of arguments whose calls returned. Past the end the oldest one lives again. */
static _Thread_local struct { const void *at; uint64_t size; } arguments[256];
static _Thread_local unsigned made;
/* A block that is entered again reuses its storage, and the scope object is then where it
   was. In another call the old storage stays dead. */
void gti_scope_begin(int id, const void *scope) {
  if (ended[id].at && ended[id].scope == scope) {
    __asan_unpoison_memory_region(ended[id].at, ended[id].size);
    ended[id].at = 0;
  }
  ended[id].scope = scope;
}
void gti_scope_end(int id, const void *at, uint64_t size) {
  ended[id].at = at;
  ended[id].size = size;
  __asan_poison_memory_region(at, size);
}
void gti_argument_begin(void) {}
void gti_argument_moved(const void *at, uint64_t size) { __asan_poison_memory_region(at, size); }
void gti_argument_end(const void *at, uint64_t size) {
  if (!depth || depth > 256 || calls[depth - 1].count == 16)
    return; /* It is not seen to end. The rest of an async function may run in another call. */
  int next = calls[depth - 1].count++;
  calls[depth - 1].ends[next].at = at;
  calls[depth - 1].ends[next].size = size;
}
void gti_call_begin(void) {
  if (depth++ < 256)
    calls[depth - 1].count = 0;
}
void gti_call_end(void) {
  if (depth-- <= 256)
    for (int i = 0; i < calls[depth].count; ++i) {
      if (arguments[made % 256].at)
        __asan_unpoison_memory_region(arguments[made % 256].at, arguments[made % 256].size);
      arguments[made % 256].at = calls[depth].ends[i].at;
      arguments[made++ % 256].size = calls[depth].ends[i].size;
      __asan_poison_memory_region(calls[depth].ends[i].at, calls[depth].ends[i].size);
    }
}
/* A caller has one storage for an argument, and a call that it makes again reuses it. */
void gti_argument_made(const void *at) {
  for (int i = 0; i < 256; ++i)
    if (arguments[i].at == at) {
      __asan_unpoison_memory_region(at, arguments[i].size);
      arguments[i].at = 0;
    }
}
"""
SCOPE = """
extern "C" {
  void gti_scope_begin(int id, const void* scope);
  void gti_scope_end(int id, const void* at, uint64_t size);
  void gti_argument_begin();
  void gti_argument_moved(const void* at, uint64_t size);
  void gti_argument_end(const void* at, uint64_t size);
}
class WatchedScope<T> {
  int id;
public:
  mut const T* at = nullptr;
  WatchedScope(int id) : id(id) {
    unsafe { gti_scope_begin(id, std::erase_address(&this.id)); }
  }
  void end() {
    if (this.at != nullptr) {
      unsafe { gti_scope_end(this.id, std::erase_address(this.at), sizeof(T)); }
    }
  }
  ~WatchedScope() { this.end(); }
};
class WatchedArgument<T> {
public:
  mut const T* at = nullptr;
  WatchedArgument() {
    unsafe { gti_argument_begin(); }
  }
  void end() {
    if (this.at != nullptr) {
      unsafe { gti_argument_moved(std::erase_address(this.at), sizeof(T)); }
    }
  }
  ~WatchedArgument() {
    if (this.at != nullptr) {
      unsafe { gti_argument_end(std::erase_address(this.at), sizeof(T)); }
    }
  }
};
"""


def in_class(source: str, position: int) -> bool:
    """Whether a declaration there is a field. A field ends with its object."""
    depth = 0
    for at in range(position - 1, -1, -1):
        if source[at] == "}":
            depth += 1
        elif source[at] == "{":
            if depth == 0:
                header = re.split(r"[;{}]", source[:at])[-1]
                return re.match(r"\s*(?:export )?(?:class|struct)\b", header) is not None
            depth -= 1
    return False


def watch(source: str, names: Iterable[str], parameters: bool = True) -> str:
    """The program with the end of every variable of these names made visible."""
    names, count = tuple(names), 0

    def mark(found: re.Match) -> str:
        nonlocal count
        if in_class(found.string, found.start("whole")):
            return found[0]
        count += 1
        scope = f"scope_{count}"
        return (f"{found['before']}mut WatchedScope<{found['type']}> {scope}{{{count}}}; "
                f"{found['whole']} {scope}.at = &{found['name']};")

    declaration = re.compile(
        r"(?P<before>^\s*|[{;]\s*)(?P<whole>(?:mut )?(?P<type>[A-Za-z_][\w:]*(?:<[\w:<>, ]*>)?) "
        rf"(?P<name>{'|'.join(map(re.escape, names))})(?: = |\{{)[^;]*;)", re.M)
    source = declaration.sub(mark, source)

    def enter(found: re.Match) -> str:
        """An argument lives in its caller, and ends for the program with the call."""
        nonlocal count
        scopes = ""
        for kind, name in re.findall(r"(?:^|, )(?:mut )?([A-Z]\w*(?:<[^()]*?>)?) (\w+)(?=,|$)",
                                     found["parameters"]):
            if name in names:
                count += 1
                scopes += (f" mut WatchedArgument<{kind}> scope_{count}{{}};"
                           f" scope_{count}.at = &{name};")
        return found[0] + scopes

    # A constructor's body is left alone: it has fields to initialize first.
    if parameters:
        source = re.sub(r"^ *[\w:<>&*, ]+ \w+(?:<[\w, ]*>)?\((?P<parameters>[^(){};]*)\)(?: mut)? \{",
                        enter, source, flags=re.M)
    if not count:
        return source

    def leave(found: re.Match) -> str:
        """The storage of a moved value holds nothing any more."""
        name = found["name"]
        scopes = re.findall(rf"(scope_\d+)\.at = &{name};", source[:found.start()])
        again = re.search(rf"(?<![\w.]){name} = ", source[found.end():])
        return found[0] + (f" {scopes[-1]}.end();" if scopes and not again else "")

    source = re.sub(rf"std::move\((?P<name>{'|'.join(map(re.escape, names))})\)[^;{{}}]*;",
                    leave, source)
    if "import std.memory;" not in source:
        source = "import std.memory;\n" + source
    imports = list(re.finditer(r"^import [\w.]+;\n", source, re.M))
    end = imports[-1].end()
    return source[:end] + SCOPE + source[end:]


@dataclass
class Finding:
    kind: str
    detail: str = ""


def mark_calls(ir: str) -> str:
    """The IR in which a function with a watched parameter says when it is entered and returns.

    Its callers say when they use the storage of an argument by its name, which is only to
    make the argument again. Whoever has a borrow of it has the address from somewhere else.
    """
    functions = re.compile(r"^define [^\n]*?@([\w.$]+)\([^\n]*\{\n.*?^\}\n", re.M | re.S)
    begin = {found[1] for found in functions.finditer(ir) if "@gti_argument_begin(" in found[0]}
    if not begin:
        return ir

    called = re.compile(r"@([\w.$]+)\(")
    watching = {found[1] for found in functions.finditer(ir)
                if begin & set(called.findall(found[0].split("\n", 1)[1]))}

    def mark(found: re.Match) -> str:
        head, label, body = found[0].split("\n", 2)
        stored = set(re.findall(r"^  (%[\w.]+) = alloca ", body, re.M))
        passed = set()
        for callee, arguments in re.findall(r" call [^\n]*?([@%][\w.$]+)\(([^\n]*)\)", body):
            if callee[0] == "%" or callee[1:] in watching:
                passed |= stored & set(re.findall(r"%[\w.]+", arguments))
        if passed:
            uses = re.compile(rf"(?:{'|'.join(map(re.escape, sorted(passed)))})(?![\w.])")
            lines = []
            for line in body.split("\n"):
                if line.startswith("  ") and " = alloca " not in line and " = phi " not in line:
                    lines += [f"  call void @gti_argument_made(ptr {at})" for at in sorted(set(uses.findall(line)))]
                lines.append(line)
            body = "\n".join(lines)
        if found[1] in watching:
            label += "\n  call void @gti_call_begin()"
            body = re.sub(r"^  ret ", "  call void @gti_call_end()\n  ret ", body, flags=re.M)
        return f"{head}\n{label}\n{body}"

    return (functions.sub(mark, ir) + "\ndeclare void @gti_call_begin()\ndeclare void @gti_call_end()\n"
            "declare void @gti_argument_made(ptr)\n")


def instrument(ir: str) -> str:
    """The IR with every function it defines marked for AddressSanitizer."""
    ir = mark_calls(ir)
    used = set(re.findall(r"^define .*? (#\d+) ", ir, re.M))
    return re.sub(r"^attributes (#\d+) = \{",
                  lambda m: m[0] + (" sanitize_address" if m[1] in used else ""), ir, flags=re.M)


class MemoryCheck:
    """`invoke` runs a command in a directory and returns its status and output."""

    def __init__(self, compiler: str, clang: str, work: Path,
                 invoke: Callable[[list[str], Path], tuple[int, str]]):
        self.compiler, self.clang, self.work, self.invoke = compiler, clang, work, invoke
        self.library = Path(compiler).parent / "libgti_runtime.a"
        (work / "watched_scope.c").write_text(RUNTIME, encoding="utf-8")
        status, output = invoke([clang, "-fsanitize=address", "-c", "watched_scope.c",
                                 "-o", "watched_scope.o"], work)
        if status or not self.library.exists():
            raise RuntimeError(f"no memory check: {output or f'{self.library} is missing'}")

    def run(self, name: str, source: str, names: Iterable[str], right: int | None = 0) -> Finding:
        """Watches as much as the compiler lets it, at worst nothing.

        `right` is the exit status of the program if nothing is wrong. If nobody knows it,
        any other than 0 is reported.
        """
        note, unwatched = "", {source: "blocks", watch(source, names, False): "arguments",
                               watch(source, names): ""}
        for text, note in reversed(unwatched.items()):
            (self.work / f"{name}.run.gti").write_text(text, encoding="utf-8")
            status, output = self.invoke(
                [self.compiler, f"{name}.run.gti", "--emit-llvm", "-O0", "-o", f"{name}.ll"],
                self.work)
            if status == 0:
                break
        else:
            return Finding(NOT_RUN, output)
        ir, binary = self.work / f"{name}.ll", self.work / f"{name}.bin"
        try:
            ir.write_text(instrument(ir.read_text(encoding="utf-8")), encoding="utf-8")
            status, output = self.invoke(
                [self.clang + "++", "-w", "-O0", "-fsanitize=address", ir.name, "watched_scope.o",
                 str(self.library), "-o", binary.name], self.work)
            if status:
                return Finding(NOT_RUN, output)
            status, output = self.invoke(
                ["/usr/bin/env", "ASAN_OPTIONS=detect_stack_use_after_return=1:symbolize=0"
                 ":allocator_may_return_null=1", str(binary)], self.work)
        finally:
            ir.unlink(missing_ok=True)
            binary.unlink(missing_ok=True)
        if error := re.search(r"ERROR: AddressSanitizer: ([\w-]+)", output):
            return Finding(BAD_ACCESS, error[1])
        unwatched = note and f"{note} not watched"
        if status != (right or 0):
            expected = "nobody knows the right one" if right is None else f"{right} is right"
            return Finding(WRONG_VALUE, "; ".join(filter(None, (f"status {status}, {expected}", unwatched))))
        return Finding(CLEAN, unwatched)


NUMBERS = """import std.memory;
import std.string;
import std.vector;
struct Owns { mut std::vector<int> list{}; Owns(int n) { this.list.push_back(n); } ~Owns() { this.list.clear(); } };
"""
# What each program is about, the program, its right status, and what has to be found.
CONTROLS = (
    ("a list that grew", """int main() {
  mut std::vector<int> o{}; o.push_back(1);
  const int* at = &o[0u64];
  o.reserve(1000u64);
  unsafe { return *at - 1; }
}""", 0, "heap-use-after-free"),
    ("a list that is read before it grows", """int main() {
  mut std::vector<int> o{}; o.push_back(1);
  const int* at = &o[0u64];
  int n = unsafe { *at };
  o.reserve(1000u64);
  return n - 1;
}""", 0, CLEAN),
    ("a variable whose block ended", """int main() {
  mut const int* at = nullptr;
  { int o = 1; at = &o; }
  unsafe { return *at - 1; }
}""", 0, "use-after-poison"),
    ("a variable of the block of a loop", """int main() {
  mut int n = 0;
  for (mut int i = 0; i < 3; ++i) { int o = i; const int* at = &o; n += unsafe { *at }; }
  return n - 3;
}""", 0, CLEAN),
    ("a variable that was moved from", """int take(Owns own) { return own.list[0u64]; }
int main() {
  mut Owns o{1}; const Owns* at = &o;
  int n = take(std::move(o));
  unsafe { return int((*at).list.size()) + n - 1; }
}""", 0, "use-after-poison"),
    ("a parameter whose function returned", """const Owns* keep(Owns o) { return &o; }
int main() {
  const Owns* at = keep(Owns(1));
  unsafe { return int((*at).list.size()); }
}""", 0, "use-after-poison"),
    ("a parameter that was moved from", """int take(Owns own) { return own.list[0u64]; }
int pass(Owns o) {
  const Owns* at = &o;
  int n = take(std::move(o));
  unsafe { return int((*at).list.size()) + n; }
}
int main() { return pass(Owns(1)) - 1; }""", 0, "use-after-poison"),
    ("a parameter that its function destroys", """int count(Owns o) { return o.list[0u64]; }
int main() { return count(Owns(1)) - 1; }""", 0, CLEAN),
    ("a parameter of a function that is called again", """int count(Owns o) { return o.list[0u64]; }
int main() {
  mut int n = 0;
  for (mut int i = 0; i < 3; ++i) { n += count(Owns(i)); }
  return n - 3;
}""", 0, CLEAN),
    ("a parameter that is returned", """Owns same(Owns o) { return o; }
int main() { Owns out = same(Owns(1)); return out.list[0u64] - 1; }""", 0, CLEAN),
    ("a parameter of a function that calls itself", """int count(Owns o, int n) {
  if (n == 0) { return o.list[0u64]; }
  return count(Owns(n), n - 1) + o.list[0u64];
}
int main() { return count(Owns(1), 2) - 4; }""", 0, CLEAN),
    ("a parameter of a function that calls itself, in a loop", """int count(Owns o, int n) {
  if (n == 0) { return o.list[0u64]; }
  return count(Owns(n), n - 1) + o.list[0u64];
}
int main() {
  mut int n = 0;
  for (mut int i = 0; i < 3; ++i) { n += count(Owns(1), 2); }
  return n - 12;
}""", 0, CLEAN),
    ("a variable whose function returned", """const int* keep(int n) { int other = n; return &other; }
int main() { const int* at = keep(1); unsafe { return *at - 1; } }""", 0, "stack-use-after-return"),
    ("a value that changed", "int main() { mut int o = 1; const int* at = &o; o = 2; unsafe { return *at - 1; } }",
     0, WRONG_VALUE),
    ("a status that has to be 3", "int main() { int o = 3; return o; }", 3, CLEAN),
    ("a status that is 0 and has to be 3", "int main() { int o = 0; return o; }", 3, WRONG_VALUE),
)


def main() -> int:
    parser = argparse.ArgumentParser(description="Run the memory check on programs whose answer is known.")
    parser.add_argument("--compiler", required=True, help="a gti beside its runtime library")
    parser.add_argument("--clang", required=True)
    options = parser.parse_args()

    def invoke(command: list[str], cwd: Path) -> tuple[int, str]:
        done = subprocess.run(command, cwd=cwd, capture_output=True, text=True, errors="replace", timeout=120)
        return done.returncode, done.stdout + done.stderr

    failures = 0
    with tempfile.TemporaryDirectory(prefix="gti-memory-") as work:
        check = MemoryCheck(str(Path(options.compiler).resolve()), options.clang, Path(work), invoke)
        for number, (about, program, right, wanted) in enumerate(CONTROLS):
            found = check.run(f"control-{number}", NUMBERS + program + "\n", ("o", "own"), right)
            said = found.detail if found.kind == BAD_ACCESS else found.kind
            # Whatever is not watched is not seen, so a right program proves nothing then.
            failed = said != wanted or (wanted == CLEAN and found.detail != "")
            failures += failed
            print(f"{'FAILED' if failed else 'ok':<7} {about}: {found.kind} {found.detail[-1500:]}".rstrip())
    print(f"{len(CONTROLS)} programs, {failures} failed")
    return int(failures != 0)


if __name__ == "__main__":
    raise SystemExit(main())
