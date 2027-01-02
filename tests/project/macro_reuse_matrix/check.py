"""Check the fixture outcomes and prove that dropped or extra events fail.

GTI_TEST_RESIDENT selects resident libraries off (the default) or on."""
import json
import os
from pathlib import Path
import sys

from check_macro_reuse import audit, compare, trace, verify


def rejects(check, *args):
    try:
        check(*args)
    except ValueError:
        return
    raise AssertionError("inconsistent reuse evidence accepted")


# Resident libraries off here, on in macro_reuse_matrix_resident.
for resident in (os.environ.get("GTI_TEST_RESIDENT", "off"),):
    out = (Path("results") / resident).resolve()
    audit(Path(sys.argv[1]).resolve(), [Path(p).resolve() for p in ("main.gti", "rejected.gti")],
          out, expected=2, resident=resident)
    good = json.loads((out / "0/admission.json").read_text())
    bad = json.loads((out / "1/admission.json").read_text())
    assert good["status"] == 0 and good["mir"]
    assert bad["status"] == 65 and "missing value" in "\n".join(bad["diagnostics"])
    assert len({r["key"] for r in good["requests"] + bad["requests"]}) == 1
    warm = (out / "0/warm.log").read_text()
    lines = warm.splitlines()
    for event in ("request", "outcome", "replay", "library-key", "proof"):
        i = next(i for i, line in enumerate(lines) if line.startswith("macro-" + event + " "))
        rejects(trace, "\n".join(lines[:i] + lines[i+1:]), "warm")
        rejects(trace, warm + lines[i] + "\n", "warm")
    rejects(compare, {**good, "requests": good["requests"][:1]}, good, "warm")
    rejects(verify, good["requests"], "warm", set(), resident)
    rejects(verify, trace(warm.replace("loads=0", "loads=1"), "warm"), "warm",
            {good["requests"][0]["key"]}, resident)

    # More distinct constexpr closures than the 256-entry cache can hold.
    # The relative cost of restoring a large macro affects eviction order.
    # Either a resident entry or the original saved proof must cover call two.
    pressure = Path("pressure")
    pressure.mkdir(exist_ok=True)
    library = Path("library.gti").read_text()
    extra = "  mut int cost = 0;\n" + "  cost += 1;\n" * 300
    (pressure / "library.gti").write_text(library.replace("  if (", extra + "  if ("))
    helpers = "\n".join(f"constexpr int f{i}() {{return {i};}}" for i in range(540))
    calls = "\n".join(f"constexpr int v{i}=f{i}();" for i in range(540))
    entry = pressure / "main.gti"
    entry.write_text(f'import "library.gti";\n{helpers}\nint main() {{int x=choose!({{2}});\n'
                     f'{calls}\nreturn x+choose!({{3}});}}')
    audit(Path(sys.argv[1]).resolve(), [entry.resolve()], out / "pressure", expected=2,
          resident=resident)
    for mode in ("admission", "cold"):
        result = json.loads((out / "pressure" / "0" / (mode + ".json")).read_text())
        assert result["status"] == 0
        assert [r["staged"] for r in result["requests"]] == [1, 0], result["requests"]

    # Each producer must pay for expected<int, int>'s concrete class assertion.
    # The second producer runs three more steps, so it alone exhausts 83.
    budget = Path("budget")
    budget.mkdir(exist_ok=True)
    body = """export #macro(proc) std::syntax::expr NAME(std::syntax::tokens t) {
      expected<int, int> value = 3;
      EXTRA
      if (!value.has_value())
        return std::syntax::fail(std::syntax::location(t, 0u64, 1u64), "bad");
      return std::syntax::parse(std::syntax::slice(t, 1u64, 2u64));
    }
    """
    (budget / "library.gti").write_text(
        "export module library;\nimport std.syntax;\n"
        + body.replace("NAME", "one").replace("EXTRA", "")
        + body.replace("NAME", "two").replace("EXTRA", "int extra = 0;"))
    caller = budget / "main.gti"
    caller.write_text('import "library.gti";\nint main() { return one!({1}) + two!({2}); }\n')
    for limit in (83, 84):
        folder = out / str(limit)
        audit(Path(sys.argv[1]).resolve(), [caller.resolve()], folder,
              flags=("--constexpr-steps", str(limit)), expected=2, resident=resident)
        result = json.loads((folder / "0/admission.json").read_text())
        first, second = result["requests"]
        assert first["budget"] == second["budget"], (first, second)
        assert first["sealed"] == "1"
        if limit == 83:
            assert result["status"] == 65 and "execution-step limit" in "\n".join(result["diagnostics"])
        else:
            assert result["status"] == 0 and second["sealed"] == "1"
