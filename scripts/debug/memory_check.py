"""Runs a GTI program under AddressSanitizer to see whether a borrow outlives its owner.

A verdict that agrees with rustc is still only two opinions. This is a third one that
reads no types: the program is built with the IR `gti` emits, instrumented, and run.

AddressSanitizer knows when heap storage ends and when a function returns. GTI's IR does
not say where a block ends, and neither does its MIR, so a local that ends before its
function would go unnoticed. `watch` therefore writes the end into the source: an object
declared before the local poisons the local's storage when it is destroyed, which is just
after the local is. A local that is moved from ends at the move, unless the program
assigns to it again. The program that the compilers judge never contains any of this.

Not seen, whatever the program does:

    a temporary that ends with its expression
    a write that changes a borrowed value in place (the wrong value may still show it)
    a wrong borrow that this run does not read through

It needs clang with AddressSanitizer of an LLVM no older than the one `gti` uses, and the
runtime library beside `gti`.
"""

from __future__ import annotations

from dataclasses import dataclass
import os
from pathlib import Path
import re
from typing import Callable, Iterable

CLEAN, BAD_ACCESS, WRONG_VALUE, NOT_RUN = "clean", "bad access", "wrong value", "not run"

RUNTIME = """
#include <sanitizer/asan_interface.h>
#include <stdint.h>
static struct { const void *scope, *at; uint64_t size; } ended[64];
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
"""
SCOPE = """
extern "C" {
  void gti_scope_begin(int id, const void* scope);
  void gti_scope_end(int id, const void* at, uint64_t size);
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
"""


def watch(source: str, names: Iterable[str], parameters: bool = True) -> str:
    """The program with the end of every variable of these names made visible."""
    names, count = tuple(names), 0

    def mark(found: re.Match) -> str:
        nonlocal count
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
                scopes += (f" mut WatchedScope<{kind}> scope_{count}{{{count}}};"
                           f" scope_{count}.at = &{name};")
        return found[0] + scopes

    # A constructor's body is left alone: it has fields to initialize first.
    if parameters:
        source = re.sub(r"^ *[\w:<>&, ]+ \w+(?:<[\w, ]*>)?\((?P<parameters>[^(){};]*)\)(?: mut)? \{",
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


def instrument(ir: str) -> str:
    """The IR with every function it defines marked for AddressSanitizer."""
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

    def run(self, name: str, source: str, names: Iterable[str]) -> Finding:
        """Watches as much as the compiler lets it, at worst nothing."""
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
        return Finding(WRONG_VALUE, f"status {status}") if status else Finding(
            CLEAN, note and f"{note} not watched")
