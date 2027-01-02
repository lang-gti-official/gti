import pathlib
import sys

path = pathlib.Path("src/main.gti")
text = path.read_text()
saved = pathlib.Path("borrowing.txt")
helper = "int helper(int value) { return value + 1; }"


def query(stored, check):
    return lambda: text.replace(
        helper,
        f"int helper(int value) {{\n  mut {stored} stored{{}};\n"
        f"  mut {check} pass{{stored}};\n  bool empty = pass.check();\n"
        "  pass.commit();\n  return empty ? value + 1 : value;\n}",
    )


def plain():
    start = text.index("int helper(")
    return text[:start] + helper + text[text.index("\nint main(", start) :]


def remove():
    start = text.index("int make_borrowing() {")
    end = text.index("int use(", start)
    saved.write_text(text[start:end])
    return text[:start] + text[end:]


steps = {
    "remove": remove,
    "restore": lambda: text.replace("int use(", saved.read_text() + "int use(", 1),
    "body": lambda: text.replace("return slot.kind();", "return slot.kind() + 1;"),
    "slot": query("Slots", "Pass"),
    "outer": query("Covers", "OuterPass"),
    "plain": plain,
}
edited = steps[sys.argv[1]]()
assert edited != text
path.write_text(edited)
