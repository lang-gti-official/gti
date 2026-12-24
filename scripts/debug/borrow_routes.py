#!/usr/bin/env python3

"""Does the borrow check of RFC 0021 reach a program on every way it can be built?

    python3 scripts/debug/borrow_routes.py --compiler build/gti

Each caller below is right, or its twin keeps a borrow of a variable that has ended. The
functions it calls are in another module of the project, in a package it has the source
of, or in a compiled package. Every route builds or checks each caller and reads the
report of `GTI_REGION_CHECK=all` for `main`:

    built without a check   the command succeeded and nothing judged `main`, or the check
                            says that it did not judge the program or a linked body
    not reached             the command failed and nothing judged `main`
    taken back              accepted, but today's checker reported an error in a body
    accept, reject, unsupported    what the check said about the program

Only the first two show that the check never saw the program, so both always fail. A
wrong verdict fails too. `unsupported` fails for a caller whose callee has its body or
writes its lifetimes; the check may give up on the others (RFC 0021, LC-10).
"""

from __future__ import annotations

import argparse
from collections import Counter
from pathlib import Path
import re
import shutil
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from debug import region_check
from debug.rust_borrow_comparison import (ACCEPT, NOT_REACHED, REJECT, TAKEN_BACK, UNCHECKED,
                                          UNSUPPORTED, invoke)

ROOT = Path(__file__).resolve().parents[2]
PROJECT = 'manifest-version = 1\n[package]\nname = "{name}"\nversion = "1.0.0"\n'
APP = '[targets.app]\nkind = "executable"\nroot = "src/main.gti"\n'
LIBRARY = ('[targets.keeper]\nkind = "gti-library"\nroot = "src/lib.gti"\n'
           'library-profile = "package"\n')
SOURCE = '[dependencies]\nkeeper = { path = "../dep" }\n'
COMPILED = ('[targets.app.compiled-library]\npackage = "keeper"\ntarget = "keeper"\n'
            'path = "keeper.gtilib"\ninterface = "keeper.gti"\n')
KEEPER = """export module keeper;
import std.vector;
export struct View<lifetime a> { int&<a> value; View(int&<a> value) : value(value) {} };
export void keep(mut std::vector<View<_>>& out, View<_> value) { out.push_back(value); }
export void keep_written<lifetime a>(mut std::vector<View<a>>& out, View<a> value) {
  out.push_back(value);
}
export int look(View<_> value) { return value.value; }
"""
QUIET = KEEPER.replace("View<_> value) { out.push_back(value); }", "View<_> value) { }")
CALLS = {"keep": "keep(out, View<_>(o));", "keep_written": "keep_written(out, View<_>(o));",
         "look": "out.push_back(View<_>(o)); int n = look(View<_>(o));"}


def caller(call: str, dangling: bool, result: str = "out[0u64].value - 1") -> str:
    start, end = ("  {\n", "  }\n") if dangling else ("", "")
    return ("import keeper;\nimport std.vector;\nint main() {\n"
            f"  mut std::vector<View<_>> out{{}};\n{start}  int o = 1;\n  {CALLS[call]}\n{end}"
            f"  return {result};\n}}\n")


def verdict_of_main(status: int, output: str) -> str:
    """What the check said about the program with `main`. A build may report several."""
    linked = re.findall(r"^region-check linked: .*\bunaccounted=(\d+)", output, re.M)
    if region_check.refusal(output) or any(count != "0" for count in linked):
        return NOT_REACHED if status else UNCHECKED
    lines = [line for line in output.splitlines() if line.startswith("region-check ")
             or line.startswith("  ")]
    reports, current = [], []
    for line in lines:
        current.append(line)
        if line.startswith(region_check.TOTAL):
            reports.append(current)
            current = []
    for report in reports:
        verdicts = [match[3] for line in report if (match := region_check.BODY.fullmatch(line))]
        if any(line.startswith("region-check body main [") for line in report):
            reasons = [found[1] for line in report if (found := region_check.REASON.fullmatch(line))]
            return (REJECT if "rejected" in verdicts else ACCEPT if "unsupported" not in verdicts
                    else TAKEN_BACK if reasons and all(
                        reason.startswith(region_check.TAKEN_BACK) for reason in reasons)
                    else UNSUPPORTED)
    return NOT_REACHED if status else UNCHECKED


class Routes:
    def __init__(self, compiler: Path, work: Path):
        self.compiler, self.work, self.count = compiler, work, 0
        self.results: list[tuple[str, str, str, str]] = []

    def gti(self, directory: Path, *arguments: str) -> tuple[int, str]:
        return invoke(["/usr/bin/env", region_check.ENVIRONMENT, str(self.compiler), *arguments],
                      directory)

    def project(self, kind: str) -> Path:
        """An application whose `keeper` is a module, a package or a compiled package."""
        self.count += 1
        base = self.work / str(self.count)
        app = base / "app"
        (app / "src").mkdir(parents=True)
        manifest = PROJECT.format(name="keeper" if kind == "module" else "client")
        if kind == "module":
            (app / "src" / "keeper.gti").write_text(KEEPER)
        else:
            library = base / "dep"
            (library / "src").mkdir(parents=True)
            (library / "src" / "lib.gti").write_text(KEEPER)
            (library / "gti.toml").write_text(PROJECT.format(name="keeper") + LIBRARY)
            manifest += SOURCE if kind == "source" else ""
        (app / "gti.toml").write_text(manifest + APP + (COMPILED if kind == "compiled" else ""))
        if kind == "compiled":
            status, output = self.gti(base / "dep", "build", "keeper")
            built = list((base / "dep" / "build").rglob("keeper.gtilib"))
            if status or not built:
                raise SystemExit(f"the package does not build:\n{output}")
            shutil.copy(built[0], app / "keeper.gtilib")
            shutil.rmtree(base / "dep")
        return app

    def judge(self, route: str, name: str, app: Path, arguments: tuple[str, ...], text: str,
              want: str) -> None:
        (app / "src" / "main.gti").write_text(text)
        status, output = self.gti(app, *arguments)
        got = verdict_of_main(status, output)
        if got in (NOT_REACHED, UNCHECKED) and (error := re.search(r"error\[.*", output)):
            got += f" ({error[0][:90]})"
        self.results.append((route, name, want, got))
        print(f"  {'ok  ' if got == want else 'FAIL'} {route:<34}{name:<28}wants {want}: {got}",
              flush=True)

    def callers(self, route: str, app: Path, arguments: tuple[str, ...]) -> None:
        for call in CALLS:
            for dangling in (False, True):
                self.judge(route, f"{call}, {'dangling' if dangling else 'right'}", app, arguments,
                           caller(call, dangling), REJECT if dangling else ACCEPT)

    def run(self) -> None:
        for kind in ("module", "source", "compiled"):
            app = self.project(kind)
            self.callers(f"{kind}: check", app, ("check",))
            self.callers(f"{kind}: build --no-cache", app, ("build", "--no-cache"))
            # Each caller after the first finds the bodies of the package in the cache.
            self.callers(f"{kind}: build", app, ("build",))
            for call in ("keep", "keep_written"):  # one edit after the other
                right = caller(call, False, "out[0u64].value - 1 + 0")
                self.judge(f"{kind}: edit", f"{call}, right", app, ("build",), right, ACCEPT)
                self.judge(f"{kind}: edit", f"{call}, now dangling", app, ("build",),
                           caller(call, True), REJECT)
        # The caller stays as it is, and the function that it calls begins to store. Only its
        # body says so, since the lifetimes are not written.
        for kind in ("module", "source"):
            app = self.project(kind)
            keeper = app / "src" / "keeper.gti" if kind == "module" else \
                app.parent / "dep" / "src" / "lib.gti"
            keeper.write_text(QUIET)
            text = caller("keep", True, "int(out.size())")
            self.judge(f"{kind}: callee edited", "stores nothing", app, ("build",), text, ACCEPT)
            keeper.write_text(KEEPER)
            self.judge(f"{kind}: callee edited", "now stores", app, ("build",), text, REJECT)


def main(arguments: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--compiler", type=Path, required=True,
                        help="a gti with the checker of RFC 0021")
    parser.add_argument("--keep", type=Path, help="write the projects to this new directory")
    args = parser.parse_args(arguments)
    with tempfile.TemporaryDirectory(prefix="gti-routes-") as temporary:
        work = args.keep.resolve() if args.keep else Path(temporary)
        routes = Routes(args.compiler.resolve(), work)
        routes.run()
    failed = [result for result in routes.results if result[2] != result[3]]
    unseen = Counter(route for route, _, _, got in failed if got.startswith((UNCHECKED, NOT_REACHED)))
    print(f"{len(routes.results) - len(failed)} of {len(routes.results)} as wanted; "
          f"the check never saw {sum(unseen.values())} programs")
    for route, count in unseen.items():
        print(f"  {route}: {count}")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
