"""Programs that borrow through a compiled library, in enforcing mode."""
import os
from pathlib import Path
import re
import subprocess
import sys

compiler = str(Path(sys.argv[1]).resolve())
timeout = 60 * max(1, float(os.environ.get("GTI_TEST_TIME_SCALE") or "1"))
native = dict(os.environ, GTI_NATIVE_BORROW_CHECK="1")
manifest = 'manifest-version = 1\n[package]\nname = "%s"\nversion = "0.1.0"\n%s[targets.%s]\nkind = "%s"\nroot = "%s"\n'
# The interface of the library writes out each lifetime that a result has.
library = """export module api;
export int& same(int& x) { return x; }
export mut int& change(mut int& x) { x = x + 1; return x; }
export int&<a> written<lifetime a>(int&<a> x) { return x; }
export int read<lifetime a>(int&<a> x) { return x; }
export int&<a> first<lifetime a>(int&<a> x, int& y) { return x; }
"""
programs = {
    "same": ("int main() { int x = 4; int& r = same(x); return r - 4; }", None),
    "same_value": ("int main() { int x = 4; int r = same(x); return r - 4; }", None),
    "same_returned": ("int& out(int& x) { return same(x); }\nint main() { int x = 4; return out(x) - 4; }", None),
    "change": ("int main() { mut int x = 4; mut int& r = change(x); r = r + 1; return x - 6; }", None),
    "written": ("int main() { int x = 4; int& r = written(x); return r - 4; }", None),
    "read": ("int main() { mut int x = 4; int r = read(x); x = 5; return r - 4; }", None),
    "first": ("int main() { int x = 4; mut int y = 1; int& r = first(x, y); y = 2; return r - 4; }", None),
    "changed_while_lent": ("int main() { mut int x = 4; int& r = same(x); x = 5; return r; }", "GTI-S2017"),
    "read_while_lent": ("int main() { mut int x = 4; mut int& r = change(x); int y = x; r = 2; return y; }", "GTI-S2017"),
    "first_changed": ("int main() { mut int x = 4; int y = 1; int& r = first(x, y); x = 2; return r; }", "GTI-S2017"),
    "too_long": ("struct R<lifetime a> { int&<a> p; R(int&<a> p) : p(p) {} };\n"
                 "int main() { int z = 0; mut R<_> keep{z}; { int x = 4; keep = R<_>(same(x)); } return keep.p; }", "GTI-S2017"),
}


def run(command, directory):
    return subprocess.run(command, cwd=directory, env=native, capture_output=True, text=True, timeout=timeout)


source = Path("api/src")
source.mkdir(parents=True)
(source / "library.gti").write_text(library)
Path("api/gti.toml").write_text(manifest % ("api", "", "api", "gti-library", "src/library.gti"))
built = run([compiler, "build", "--progress=never"], "api")
if built.returncode:
    sys.exit("the library: " + built.stderr)
problems = []
for name, (program, code) in programs.items():
    directory = Path(name)
    directory.mkdir()
    (directory / "main.gti").write_text("import api;\n" + program + "\n")
    (directory / "gti.toml").write_text(
        manifest % ("client", '[dependencies]\napi = { path = "../api" }\n', "client", "executable", "main.gti"))
    result = run([compiler, "run", "--progress=never"], directory)
    codes = set(re.findall(r"error\[(GTI-[A-Z][0-9]+)\]", result.stderr))
    if codes != ({code} if code else set()) or (result.returncode == 0) != (code is None):
        problems.append(f"{name}: exit {result.returncode}, {sorted(codes)}\n{result.stderr[-600:]}")
if problems:
    sys.exit("\n".join(problems))
