"""A producer can outlive an invocation, a library or a compiler process."""
import os
from pathlib import Path
import pwd
import re
import secrets
import shutil
import subprocess
import sys

namespace = secrets.token_hex(32)
home = Path(pwd.getpwuid(os.geteuid()).pw_dir)
proofs = home / ".gti-macro-producers-v1" / namespace
libraries = home / ".gti-macro-libraries-v1" / namespace
assert not proofs.exists() and not libraries.exists()
env = dict(os.environ, GTI_MACRO_ENGINE="aot", GTI_TRACE_MACRO_UNITS="1",
           GTI_MACRO_DISABLE_REPLAY="1", GTI_MACRO_CACHE_NAMESPACE=namespace,
           # A build that enforces the lifetime check saves no proof.
           GTI_NATIVE_BORROW_CHECK="0")


def check(state, image, expected, *args, **settings):
    output = Path("result").resolve()
    output.unlink(missing_ok=True)
    result = subprocess.run([sys.argv[1], "main.gti", "-o", output, *args],
                            env=dict(env, **settings), text=True,
                            capture_output=True, timeout=15)
    log = result.stderr
    if isinstance(expected, str):
        assert result.returncode == 65 and expected in log, log
    else:
        assert result.returncode == 0, log
        assert subprocess.run([output], timeout=5).returncode == expected, log
    proofs = re.findall(r"^macro-proof request=(\d+) state=(\w+) staged=(\d) steps=(\d+)", log, re.M)
    wanted = [(state, str(int(state != "hit")))]
    if any(arg.startswith("--raw-pointer-audit=") for arg in args):
        # The diagnostic pass is followed by a separate artifact pass
        # under 'off', whose original proof should still be usable.
        wanted.append(("hit", "0"))
    assert [row[1:3] for row in proofs] == wanted, (proofs, wanted, log)
    origins = re.findall(r"^macro-unit .* origin=(\w+)$", log, re.M)
    assert origins == ["prepared" if staged == "1" else "restored"
                       for _, staged in wanted], (origins, wanted)
    request = proofs[0][0]
    assert re.findall(r"^macro-native request=(\d+) calls=1 ", log, re.M) == [
        row[0] for row in proofs], log
    assert re.search(rf"^macro-library request={request} key=\w+ state={image} ", log, re.M), log
    assert "macro-replay" not in log and "macro-run " not in log, log
    return [line for line in log.splitlines() if ": error[" in line or ": note:" in line]


try:
    check("bypass", "disabled", 7, GTI_MACRO_DISABLE_CACHE="1")
    assert not proofs.exists() and not libraries.exists()
    check("miss", "miss", 7)
    check("hit", "hit", 7)
    main = Path("main.gti")
    main.write_text(main.read_text().replace("{7}", "{123}"))
    check("hit", "hit", 123)

    proof, = proofs.iterdir()
    image, = libraries.iterdir()
    proof.write_bytes(image.read_bytes())
    check("miss", "hit", 123)
    image.unlink()
    check("hit", "miss", 123)
    check("miss", "hit", 123, "--constexpr-steps", "500000")
    check("hit", "hit", 123, "--constexpr-steps", "500000")
    check("miss", r"(?:hit|miss)", 123, "--execution-profile", "concurrent")
    check("hit", "hit", 123, "--execution-profile", "concurrent")

    # Warn and strict both enable auditing but are different modes.
    for mode in ("warn", "strict"):
        flag = "--raw-pointer-audit=" + mode
        check("miss", r"(?:hit|miss)", 123, flag)
        check("hit", "hit", 123, flag)
    opposite = "0" if os.environ.get("GTI_COMPILER_VALIDATION") == "1" else "1"
    check("miss", r"(?:hit|miss)", 123, GTI_COMPILER_VALIDATION=opposite)
    check("hit", "hit", 123, GTI_COMPILER_VALIDATION=opposite)

    # A layout query in the caller must neither force a new program nor
    # leak its native-layout requirement into a subsequent clean caller.
    def layout(state, marked):
        result = subprocess.run([sys.argv[1], "main.gti", "--emit-mir", "-o", "app.mir"],
                                env=env, text=True, capture_output=True, timeout=30)
        assert result.returncode == 0, result.stderr
        assert re.findall(r"^macro-proof request=\d+ state=(\w+) ", result.stderr, re.M) == [state], result.stderr
        assert ("native-object-layout" in Path("app.mir").read_text().splitlines()) == marked

    plain = main.read_text()
    before = "struct Box { int value; }; static_assert(sizeof(Box) > uint64_t(0));\n"
    main.write_text(plain.replace("int main()", before + "int main()"))
    layout("hit", True)
    main.write_text(plain)
    layout("hit", False)
    # Conversely, an erased layout query in a concrete macro helper is
    # part of its effect. Prepare under an already marked caller first.
    library = Path("library.gti")
    unmodified = library.read_text()
    library.write_text(unmodified.replace("constexpr int selected",
                                           "struct Pair<T> { T a; T b; };\nconstexpr int selected")
                                .replace("return value(1);", "return int(sizeof(Pair<T>));"))
    main.write_text(plain.replace("int main()", before + "int main()"))
    layout("miss", True)
    main.write_text(plain)
    layout("hit", True)
    library.write_text(unmodified)
    layout("hit", False)

    helper = Path("helper.gti")
    original = helper.read_text()
    helper.write_text(original.replace("return 3;", "return 0;"))
    cold = check("miss", "miss", "bad value")
    assert cold == check("hit", "hit", "bad value")
    helper.write_text(original)
    check("hit", "hit", 123)
    check("miss", r"(?:miss|hit)", "bad value", "-D", "ALTERNATE")
    helper.write_text(original + "\nexport constexpr int value(bool x) { return 0; }\n")
    check("miss", r"(?:miss|hit)", 123)
    # The source spelling stays identical while the baked data changes.
    payload = Path("payload.txt")
    payload.write_text("first")
    helper.write_text(original.replace("module helper;", "module helper;\nimport std.span;") + '\nvoid embedded() { auto data = embed_bytes("payload.txt"); }\n')
    check("miss", r"(?:miss|hit)", 123)
    check("hit", "hit", 123)
    payload.write_text("second")
    check("miss", r"(?:miss|hit)", 123)
    helper.write_text(original)
    # Hashes in caller literals and comments are not directives. Even
    # directive spellings inside the body leave the saved proof usable.
    body = main.read_text()
    for text in ('auto color = "#abcdef";', '/* #if */', '// #define FLAG\n'):
        main.write_text(body.replace("return", text + " return"))
        check("hit", "hit", 123)
    # Moving the caller's imports changes their absolute offsets but not
    # the producer. A move in the producer's own dependency still matters.
    main.write_text("\n\n" + body)
    check("hit", "hit", 123)
    main.write_text(" \t\r\n" + body.replace("{123}", "{7}"))
    check("hit", "hit", 7)
    main.write_text(body)
    helper.write_text("\n" + original)
    check("miss", r"(?:miss|hit)", 123)
    helper.write_text(original)
    # A directive local to a caller does not select any producer tokens.
    # The helper's ALTERNATE branch above did, even with the same source.
    main.write_text("#define FLAG\n" + body)
    check("hit", "hit", 123)
    main.write_text("#define FLAG\n" + body.replace("{123}", "{7}"))
    check("hit", "hit", 7)
    main.write_text(body)

    # An earlier unit renumbers the trusted syntax classes and functions.
    # Optional service handles visible only to this caller cannot change
    # the macro's declaration domain.
    earlier = Path("earlier.gti")
    earlier.write_text('export module earlier;\nstruct Name { int member; };\n'
                       'constexpr int first() { return 0; }\nexport int nothing() { return first(); }\n')
    main.write_text('import "earlier.gti";\n' + body)
    check("hit", "hit", 123)
    earlier.write_text(earlier.read_text().replace("struct Name", "import std.macro;\nstruct Name"))
    check("hit", "hit", 123)
    main.write_text(body.replace('int main()', 'import "earlier.gti";\nint main()'))
    check("hit", "hit", 123)
    main.write_text(body)
    check("hit", "hit", 123)

    # An edit inside an imported runtime caller does not change its producer.
    sidebar = Path("sidebar.gti")
    sidebar.write_text('export module sidebar;\nimport "library.gti";\n'
                       'export int sidebarValue() { return pick!({7}); }\n')
    main.write_text('import "sidebar.gti";\nint main() { return sidebarValue(); }\n')
    check("hit", "hit", 7)
    sidebar.write_text(sidebar.read_text().replace("{7}", "{123}"))
    check("hit", "hit", 123)
    # Even constexpr functions here are invisible at the definition site.
    sidebar.write_text(sidebar.read_text() + "constexpr int added() { return 1; }\n")
    check("hit", "hit", 123)
    sidebar.write_text(sidebar.read_text().replace("return 1;", "return 2;"))
    check("hit", "hit", 123)

finally:
    for root in (proofs, libraries, home / ".gti-macro-expansions-v1" / namespace):
        shutil.rmtree(root, ignore_errors=True)
