import sys
from pathlib import Path

if sys.argv[1] in ("damage", "damage-alternate"):
    directory = Path("build/gti/cache/staged-macros-v1")
    rows = list(directory.iterdir())
    if sys.argv[1] == "damage-alternate":
        rows = [entry for entry in rows if entry.is_file()]
    assert len(rows) == 1
    # Preserve file size; checking the package/project-owned cache is required.
    content = bytearray(rows[0].read_bytes())
    content[-1] ^= 1
    rows[0].write_bytes(content)

if sys.argv[1] == "occupied":
    # Simulate an unavailable primary slot. The driver must leave it alone
    # and authenticate a different bounded cache file on the following edit.
    directory = Path("build/gti/cache/staged-macros-v1")
    (slot,) = directory.iterdir()
    slot.rename("saved")
    slot.mkdir()
    (slot / "marker").write_text("keep")

if sys.argv[1] == "alternate":
    directory = Path("build/gti/cache/staged-macros-v1")
    (marker,) = directory.glob("*/marker")
    assert marker.read_text() == "keep"

if sys.argv[1] == "borrow":
    source = Path("macro.gti")
    text = source.read_text().replace(
        "constexpr std::syntax::tokens selected",
        "constexpr int& begin_index(int& index) { int local = index; return local; }\n"
        "constexpr std::syntax::tokens selected",
    ).replace("return std::syntax::literal", "int start = 1;\n  return std::syntax::literal")
    text = text.replace("location(input, uint64_t(1)", "location(input, uint64_t(begin_index(start))")
    source.write_text(text)
    sys.exit(0)

name, before, after = {
    "caller": ("main.gti", "+ 2", "+ 3"),
    "tokens": ("main.gti", "select!({local})", "select!({7})"),
    "damage": ("main.gti", "select!({7}) + 3", "select!({7, 0}) + 5"),
    "occupied": ("main.gti", "select!({7, 0})", "select!({9})"),
    "alternate": ("main.gti", "select!({9})", "select!({8})"),
    "damage-alternate": ("main.gti", "select!({8})", "select!({10})"),
    "helper": ("macro.gti", "return std::syntax::slice(input, uint64_t(1), uint64_t(2));",
               'return std::syntax::literal("29", std::syntax::location(input, uint64_t(1), uint64_t(2)));'),
}[sys.argv[1]]
source = Path(name)
text = source.read_text()
assert text.count(before) == 1
source.write_text(text.replace(before, after))
