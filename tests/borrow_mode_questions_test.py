#!/usr/bin/env python3
"""Every place that asks which borrow checker decides is in the table that says why.

Until the old checker is removed, some code outside the new one does different
things for the two. docs/architecture/borrow-checker.md lists these places under
"Places that ask which checker decides": file, function and how often the
function names the mode. That table is the work list for removing them, so this
test compares it with the source:

- A place that is not in the table, or more of them than it says, fails. Don't
  raise a count: what an earlier stage produces should not depend on who checks
  it later. LIMIT holds the sum of all counts, and it may only go down.
- Fewer than the table says fails too, and asks for the smaller numbers.

`--list` prints the counts of the source as rows of the two tables.
"""

from collections import Counter
from pathlib import Path
import re
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
DOCUMENT = "docs/architecture/borrow-checker.md"
HEADING = "### Places that ask which checker decides"
# The sum of the counts of both tables. Lower it with them.
LIMIT = 496

# Any identifier with one of these in it. Two don't ask: `borrowChecked` names a
# part of a program that is checked by whichever checker, and `MirBorrowCheck` is
# a result of the old one.
WORD = re.compile(
    r"\b(?!borrowChecked|MirBorrowCheck)\w*"
    r"(?:[nN]ativeBorrow(?:Check|Proof|Verification)|[bB]orrowCheck|[nN]ativeVerification|[nN]ativeCheck|[nN]ativeConstants|nativeProof|nativeContext"
    r"|constantSignatures)\w*")
# In a file with this type, `native` is the answer too. Elsewhere it is C code.
ANSWER = "NativeBorrowVerification"
# The checker itself, and the setting's own definition.
CHECKER = re.compile(
    r"src/compiler/(regions/|region_|staged_region_check\.h)"
    r"|include/gti/(region_|borrow_check_options\.h)")
# These stages have a row for each function. Other files have one for the file.
BY_FUNCTION = re.compile(
    r"src/compiler/(semantic_\w+|hir_\w+|frontend|mir_lowering|mir_body_lowering|optimizer"
    r"|optimization/\w+)\.(cpp|h)")


def blank(source: str) -> str:
    """`source` without comments, literals and directives, line for line."""
    pattern = re.compile(
        r'//[^\n]*|/\*.*?\*/|R"(\w*)\(.*?\)\1"|"(?:\\.|[^"\\\n])*"'
        r"|(?<![0-9a-fA-F])'(?:\\.|[^'\\\n])+'|^[ \t]*#(?:\\\n|[^\n])*", re.S | re.M)
    return pattern.sub(lambda match: "\n" * match.group().count("\n") or " ", source)


def questions(source: str) -> Counter:
    """How often each function names the mode; "-" stands for a declaration."""
    found = Counter()
    source = blank(source)
    if ANSWER in source:
        source = re.sub(r"(?<![\w.>])native\b", ANSWER, source)
    scopes = []  # the function that each open brace is in, or None
    header = ""
    for token in re.finditer(r"[{};]|[^{};]+", source):
        text = token.group()
        function = scopes[-1] if scopes else None
        if text == "{":
            if function is None:
                function = named(header)
                found[function or "-"] += asked(header)
            scopes.append(function)
            header = ""
        elif text in "};":
            if text == "}" and scopes:
                ended = scopes.pop()
                # `: first{one}, second(two) {` and `(Options options = {}) {`:
                # still the same function.
                if ended and not (scopes and scopes[-1]):
                    header = "\0" + ended + "\0"
                    continue
            if function is None:
                found["-"] += asked(header)
            header = ""
        elif function is None:
            header += text
        else:
            found[function] += asked(text)
    found["-"] += asked(header)
    return +found


def asked(text: str) -> int:
    return len(WORD.findall(re.sub(r"\0.*?\0", "", text)))


def named(header: str) -> str | None:
    """The function whose body follows `header`, None for another scope."""
    ended = re.match(r"\0(.*)\0\s*(.?)", header, re.S)
    if ended:
        if ended.group(2) in (",", ")"):
            return ended.group(1)
        header = header[ended.end(1) + 1:]
    header = re.sub(r"\b(public|private|protected)\s*:", " ", header)
    header = re.sub(r"\[\[.*?\]\]", " ", header, flags=re.S)
    header = re.sub(r"\b(alignas|requires)\s*\([^()]*\)", " ", header)
    if re.match(r"\s*(template\s*<.*>\s*)?(namespace|class|struct|union|enum|extern)\b",
                header, re.S) and not re.search(r"\)\s*(const|noexcept|override|\s)*$", header):
        return None
    called = re.search(r"([~\w]+|operator\s*\S+?)\s*\(", header)
    return called.group(1) if called else None


def source_counts(root: Path) -> Counter:
    counts = Counter()
    for top in ("src", "include"):
        for path in sorted((root / top).rglob("*")):
            name = path.relative_to(root).as_posix()
            if path.suffix not in (".cpp", ".h", ".inc", ".def") or CHECKER.match(name):
                continue
            found = questions(path.read_text(encoding="utf-8", errors="replace"))
            for function, count in found.items():
                counts[name, function if BY_FUNCTION.fullmatch(name) else "*"] += count
    return counts


def table_counts(document: str) -> Counter:
    counts = Counter()
    if HEADING not in document:
        raise ValueError(f"{DOCUMENT} has no section \"{HEADING[4:]}\"")
    section = re.split(r"^#{2,3} ", document.split(HEADING, 1)[1], flags=re.M)[0]
    for line in section.splitlines():
        cells = [cell.strip() for cell in line.strip().strip("|").split("|")]
        if not line.startswith("| `"):
            continue
        name = cells[0].strip("`")
        if not name.startswith("include/"):
            name = "src/" + name if "/" in name and not name.startswith("optimization/") \
                else "src/compiler/" + name
        by_function = BY_FUNCTION.fullmatch(name)
        function = cells[1].strip("`") if by_function else "*"
        counts[name, function] += int(cells[2 if by_function else 1])
    return counts


def problems(source: Counter, table: Counter, limit: int) -> list[str]:
    found = []
    for place in sorted(source.keys() | table.keys()):
        name = " in ".join(part for part in reversed(place) if part != "*")
        if source[place] > table[place]:
            found.append(f"{name}: names the mode {source[place]} times, the table says "
                         f"{table[place]}. Don't ask which checker decides in a new place")
        elif source[place] < table[place]:
            found.append(f"{name}: names the mode {source[place]} times, the table says "
                         f"{table[place]}. Lower the number, or remove the row, and lower LIMIT")
    total = sum(table.values())
    if total > limit:
        found.append(f"the counts add up to {total}, more than LIMIT ({limit})")
    elif total < limit:
        found.append(f"the counts add up to {total}: lower LIMIT to it")
    return found


class BorrowModeQuestionsTest(unittest.TestCase):
    def test_table_has_every_place(self):
        document = (ROOT / DOCUMENT).read_text(encoding="utf-8")
        found = problems(source_counts(ROOT), table_counts(document), LIMIT)
        self.assertFalse(found, "\n".join(["", *found, f"See \"{HEADING[4:]}\" in {DOCUMENT}."]))

    def test_functions_are_found(self):
        source = """
namespace lang {
// nativeConstants() in a comment
struct Options { bool nativeBorrowCheck = false; };
class Worker {
public:
  Worker(int a) : first{a}, second(nativeConstants()) { run("nativeConstants()"); }
  [[nodiscard]] bool asks() const {
    const auto inner = [&] { return nativeVerification; };
    return inner() || borrowCheckedDeclarations;
  }
};
auto
Outer::Inner::lower(const Type &type,
                    bool constantSignatures) -> Result {
  if (type) { return nativeConstants() ? 1 : 2; }
}
bool Worker::nativeBorrowCheck() const { return mode; }
void later(Options options = {}) {
  if (options) { use(nativeConstants()); }
}
}
"""
        self.assertEqual(questions(source),
                         {"-": 1, "Worker": 1, "asks": 1, "lower": 2, "nativeBorrowCheck": 1, "later": 1})

    def test_native_is_an_answer_beside_its_type(self):
        source = "void judge() { if (native || path.native()) return; }\n"
        self.assertEqual(questions(source), {})
        self.assertEqual(questions("class NativeBorrowVerification;\n" + source),
                         {"-": 1, "judge": 1})

    def test_only_fewer_places_pass(self):
        here = ("src/compiler/hir_lowering.cpp", "lower")
        self.assertEqual(problems(Counter({here: 2}), Counter({here: 2}), 2), [])
        for source, table, limit, words in (
                ({here: 3}, {here: 2}, 2, "Don't ask"),
                ({here: 1}, {}, 0, "Don't ask"),
                ({here: 1}, {here: 2}, 2, "Lower the number"),
                ({}, {here: 2}, 2, "Lower the number"),
                ({here: 3}, {here: 3}, 2, "more than LIMIT"),
                ({here: 1}, {here: 1}, 2, "lower LIMIT")):
            with self.subTest(source=source, table=table):
                found = problems(Counter(source), Counter(table), limit)
                self.assertEqual(len(found), 1)
                self.assertIn(words, found[0])


if __name__ == "__main__":
    if sys.argv[1:] == ["--list"]:
        counts = source_counts(ROOT)
        for (name, function), count in sorted(counts.items()):
            short = name.removeprefix("src/compiler/").removeprefix("src/")
            print(f"| `{short}` | " + (f"`{function}` | " if function != "*" else "") + f"{count} |")
        print("LIMIT =", sum(counts.values()))
    else:
        unittest.main()
