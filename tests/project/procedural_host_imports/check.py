"""Run generated macros over every numeric type in both engines and compare."""
import os
from pathlib import Path
import pwd
import re
import secrets
import shutil
import struct
import subprocess
import sys

TYPES = [f"{sign}int{width}_t" for sign in ("", "u") for width in (8, 16, 32, 64)]
NAMESPACE = secrets.token_hex(32)
ROOTS = [Path(pwd.getpwuid(os.geteuid()).pw_dir) / f".gti-macro-{kind}-v1" / NAMESPACE
         for kind in ("expansions", "producers", "libraries")]
HEAD = "export module library;\nimport std.memory;\nimport std.syntax;\n"
MACRO = """
export #macro(proc) std::syntax::expr pick(std::syntax::tokens input) {
  if (work(int(std::syntax::size(input)) - 3) == 123456)
    return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), "no");
  return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
}
"""




def compare(code, calls):
    """Request n passes n + 1 tokens in braces, so work receives n."""
    Path("library.gti").write_text(HEAD + code + MACRO)
    Path("main.gti").write_text('import "library.gti";\n' + "".join(
        f"int call{n}() {{ return pick!({{{'1 ' * (n + 1)}}}); }}\n" for n in range(calls))
        + "int main() { return 0; }\n")
    seen = []
    for engine in ("interpreter", "aot"):
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
                   GTI_MACRO_CACHE_NAMESPACE=NAMESPACE, GTI_TRACE_MACRO_UNITS="1")
        log = subprocess.run([sys.argv[1], "main.gti", "--emit-mir", "-o", os.devnull,
                              "--error-limit", "0"], capture_output=True, text=True,
                             timeout=60, env=env).stderr
        rows = re.findall(r"^macro-execution engine=\w+ (.*)$", log, re.M)
        notes = [line for line in log.splitlines() if re.match(r"\S+:\d+:\d+: ", line)]
        assert len(rows) == calls and "The native macro engine" not in log, (engine, log[-3000:])
        assert engine != "aot" or log.count("macro-native ") == calls, log[-3000:]
        seen.append((rows, notes))
    for n in range(calls):
        assert seen[0][0][n] == seen[1][0][n], (n, seen[0][0][n], seen[1][0][n])
    assert seen[0][1] == seen[1][1]
    return [" failure=0 " in row for row in seen[0][0]]


def held(source, exact):
    """The value a GTI float or double holds for this literal."""
    return exact if source == "double" else struct.unpack("f", struct.pack("f", exact))[0]


# Both sides of each boundary. A half beyond the last integer still truncates
# into range; the outer neighbours are the closest the format can hold.
accepted, refused = [], []
for source in ("float", "double"):
    for target in TYPES:
        width = int(target.strip("uint_"))
        low = 0 if target[0] == "u" else -2 ** (width - 1)
        high = low + 2 ** width
        step = 2 ** max(0, width - (24 if source == "float" else 53))
        for exact in (0.5, high - 0.5, high - step, high, high * 2.0,
                      low - 0.5, low, low - 1, low - 2 * step, low * 2.0 - 1):
            value = held(source, float(exact))
            case = (source, target, value)
            group = accepted if low <= int(value) < high else refused
            if case not in group:
                group.append(case)
assert len(accepted) > 60 and len(refused) > 40, (len(accepted), len(refused))


def conversion(n, case):
    source, target, value = case
    # A real literal is a float: make a double from an exact integer and a
    # power of two.
    top, bottom = value.as_integer_ratio()
    shift = 0
    while top and top % 2 == 0:
        top, shift = top // 2, shift + 1
    scale = f"* {source}({2 ** shift}.0)" if shift else f"/ {source}({bottom}.0)"
    return (f"constexpr int case_{n}(int n) {{ {source} v = {source}({top}i64) {scale}; "
            f"{target} r = {target}(v); {source} back = {source}(r);\n"
            f"  if (back - v >= {source}(1) || v - back >= {source}(1)) return 123456;\n"
            f"  return int(r % {target}(50)); }}\n")


operations = "".join(f"""constexpr int each_{t}(int n) {{
  {t} a = {t}(n + 11); {t} b = {t}(3);
  return int(a * b) + int(a / b) + int(a % b) + int(a - b) + int(a + b) + int(a & b)
      + int(a | b) + int(a ^ b) + int(a << 1) + int(a >> 1);
}}
""" for t in TYPES) + """constexpr int real(int n) {
  double a = double(n) + 0.5; float b = float(a) * float(3);
  if (-a < 0.0 && a / 2.0 + double(b) - 1.0 > 0.0) return 1;
  return 0;
}
class Block { public: mut int[256] items = {}; constexpr Block() {} };
constexpr int taken(int n) {
  mut Block from{};
  from.items[200] = n;
  unsafe {
    Block to = std::take_at(&from);
    return to.items[200] - n;
  }
}
constexpr Block fill(int n) { mut Block b{}; b.items[7] = n; return b; }
constexpr int storage(int n) {
  mut int[512] many = {};
  many[300] = n;
  Block copy = fill(n);
  return many[300] - copy.items[7] + many[511];
}
"""
# Request 0 runs every accepted conversion and operation, each later request
# one refused conversion.
code = "".join(conversion(n, case) for n, case in enumerate(refused + accepted)) + operations
every = "real(n) + storage(n) + taken(n)" + "".join(f" + each_{t}(n)" for t in TYPES)
code += "constexpr int all(int n) {\n  mut int total = " + every + ";\n" + "".join(
    f"  if (case_{n}(n) == 123456) return 123456;\n"
    for n in range(len(refused), len(refused + accepted))) + "  return total;\n}\n"
code += "constexpr int work(int n) {\n  if (n == 0) return all(n);\n" + "".join(
    f"  if (n == {n + 1}) return case_{n}(n);\n" for n in range(len(refused))) + "  return 0;\n}\n"
try:
    results = compare(code, len(refused) + 1)
finally:
    for root in ROOTS:
        shutil.rmtree(root, ignore_errors=True)
assert results == [True] + [False] * len(refused), results
