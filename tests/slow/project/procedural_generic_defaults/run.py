"""T() in generic macro code, for every kind of type that has a default value.

usage: run.py GTI

One macro runs all the bodies below; each adds one when its value is right. Both
engines must give the same result, steps and diagnostics, also at the step limits
where the first bodies stop. An array of classes has no default value in a
constant, so both engines must report the same failure for it after the same steps.
"""
import os
from pathlib import Path
import re
import subprocess
import sys

HEAD = '''export module library;
import std.syntax;
import std.string;
import std.string_view;
import std.vector;
import std.optional;
class Plain { public: mut int a = 7; constexpr Plain() {} };
class Box<T> { public: mut T v; constexpr Box() requires std::default_initializable<T> : v(T()) {} };
class Maker<T> { public: constexpr Maker() {} constexpr T fresh() requires std::default_initializable<T> { return T(); } };
enum class Held { text(std::string_view<static> t), number(int n) };
constexpr T make<T>() requires std::default_initializable<T> { return T(); }
constexpr T outer<T>() requires std::default_initializable<T> { return make<T>(); }
constexpr bool zero(int n) { return n == 0; }
'''
SCALARS = "".join(f"  if (make<{t}>() == {t}(0)) {{ n += 1; }}\n" for t in (
    "int8_t", "uint8_t", "int16_t", "uint16_t", "int32_t", "uint32_t", "int64_t", "uint64_t", "char"))
BODIES = SCALARS + '''  if (!make<bool>()) { n += 1; }
  if (make<float>() == 0.0f32) { n += 1; }
  if (make<double>() == 0.0) { n += 1; }
  if (make<const int*>() == nullptr) { n += 1; }
  if (make<std::string_view<static>>() == "") { n += 1; }
  if (make<std::string_view>().empty()) { n += 1; }
  int[2] row = make<int[2]>();
  if (row[0] == 0 && row[1] == 0) { n += 1; }
  int[2][3] grid = make<int[2][3]>();
  if (grid[1][1] == 0) { n += 1; }
  std::string_view<static>[2] texts = make<std::string_view<static>[2]>();
  if (texts[1] == "") { n += 1; }
  const int*[2] pointers = make<const int*[2]>();
  if (pointers[1] == nullptr) { n += 1; }
  if (make<Plain>().a == 7) { n += 1; }
  if (make<std::string>().empty()) { n += 1; }
  if (make<std::vector<int>>().empty()) { n += 1; }
  if (!make<std::optional<int>>().has_value()) { n += 1; }
  if (outer<int>() == 0) { n += 1; }
  Box<Box<int>> box = make<Box<Box<int>>>();
  if (box.v.v == 0) { n += 1; }
  Maker<int> maker = Maker<int>();
  if (maker.fresh() == 0) { n += 1; }
  if (zero(make<int>())) { n += 1; }
  mut int assigned = 5;
  assigned = make<int>();
  if (assigned == 0) { n += 1; }
  std::optional<int> maybe = std::optional<int>(make<int>());
  if (*maybe == 0) { n += 1; }
  mut std::vector<int> many{};
  many.push_back(make<int>());
  if (many[0u64] == 0) { n += 1; }
  Held held = Held::text(make<std::string_view<static>>());
  switch (held) { case Held::text(t): { if (t.empty()) { n += 1; } break; } case Held::number(k): return k; }
  mut std::string text = std::string(make<std::string_view<static>>());
  text.append("abc");
  if (text.view() == "abc") { n += 1; }
  if (n == 1000) { return make<int>(); }
'''
COUNT = BODIES.count("n += 1")


def library(body, expected):
    return (HEAD + "constexpr int helper() {\n  mut int n = 0;\n" + body + "  return n;\n}\n"
            "export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {\n"
            f"  if (helper() == {expected}) return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));\n"
            '  return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), "wrong value");\n}\n')


def run(gti, directory, engine, steps):
    made = subprocess.run([gti, "main.gti", "--emit-mir", "-o", os.devnull, "--color=never",
                           "--constexpr-steps", str(steps)],
                          cwd=directory, capture_output=True, text=True, timeout=300,
                          env=dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_CACHE="1",
                                   GTI_MACRO_DISABLE_REPLAY="1", GTI_TRACE_MACRO_UNITS="1"))
    spent = re.findall(r"macro-execution engine=(\w+) (steps=\d+ failure=\d+)", made.stderr)
    # A limit below the cost of preparing the macro stops before any engine runs.
    assert {used for used, _ in spent} <= {engine}, (engine, spent, made.stderr[-600:])
    lines = [line for line in made.stderr.splitlines() if ": error[" in line or ": note:" in line]
    return made.returncode, spent[0][1] if spent else "", lines


def both(gti, name, body, expected, steps=1000000):
    directory = Path(name)
    directory.mkdir(exist_ok=True)
    (directory / "library.gti").write_text(library(body, expected))
    (directory / "main.gti").write_text('import "library.gti";\nint main() { return choose!({42}); }\n')
    return [run(gti, directory, engine, steps) for engine in ("interpreter", "aot")]


def main():
    gti = os.path.abspath(sys.argv[1])
    left, right = both(gti, "values", BODIES, COUNT)
    assert left == right and left[0] == 0, (left, right)
    scalars = both(gti, "limits", BODIES[:BODIES.index("  if (make<Plain>")], 19)
    assert scalars[0] == scalars[1] and scalars[0][0] == 0, scalars
    cost = int(re.search(r"\d+", scalars[0][1])[0])
    for steps in range(cost, 40, -61):
        left, right = [run(gti, Path("limits"), engine, steps) for engine in ("interpreter", "aot")]
        assert left == right, (steps, left, right)
    # Every limit around the charges of one default value, also where it fails.
    for name, kind, failure in (
            ("scalar", "int", 0), ("grid", "int[2][3]", 0), ("class_grid", "Plain[2][2]", 2),
            ("strings", "std::string[2]", 2), ("optionals", "std::optional<int>[2]", 2)):
        body = f"  {kind} v = make<{kind}>();\n  n = 1;\n"
        left, right = both(gti, name, body, 1)
        assert left == right and left[1].endswith(f"failure={failure}"), (name, left, right)
        # The smallest limit with the full outcome, and those below it.
        low, high = 1, 4096
        while low < high:
            middle = (low + high) // 2
            reached = run(gti, Path(name), "interpreter", middle) == left
            low, high = (low, middle) if reached else (middle + 1, high)
        for steps in range(max(1, low - 12), low + 2):
            left, right = [run(gti, Path(name), engine, steps) for engine in ("interpreter", "aot")]
            assert left == right, (name, steps, left, right)


main()
