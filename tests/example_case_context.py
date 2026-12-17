"""Authoritative source/profile/argument context of the existing MIR census."""

from pathlib import Path
import subprocess

from llvm_case_context import CaseContext, source_digest


CONCURRENT_EXAMPLES = frozenset({
    "066-managed-threads.gti", "076-scalar-atomics.gti", "175-thread-local-storage.gti",
    "204-async-http-and-processes.gti",
})
CENSUS_TIMEOUT = 180
# Features with an explicit unsupported C++ backend diagnostic.
LLVM_ONLY_EXAMPLES = frozenset({
    "058-formatted-output.gti", "134-standard-library-modules.gti",
    "135-inline-polymorphic-values.gti",
    "161-consuming-matches.gti", "175-thread-local-storage.gti",
    "066-managed-threads.gti", "098-shared-ownership.gti",
    "178-wrapping-atomic-counters.gti", "179-weak-ownership.gti",
    "180-compact-source-owners.gti",
    "181-general-object-layout.gti",
    "182-bounded-array-borrows.gti",
    "183-immediate-functions.gti",
    "186-scalar-temporary-borrows.gti",
    "187-operator-temporary-borrows.gti",
    "190-conditional-member-operators.gti",
    "191-reference-parameter-packs.gti",
    "186-consuming-ranges.gti",
})


def cpp_limitation(name):
    return {"135-inline-polymorphic-values.gti": "scalar, plain-enum, and text temporary reference arguments",
            "058-formatted-output.gti": "scalar, plain-enum, and text temporary reference arguments",
            "134-standard-library-modules.gti": "scalar, plain-enum, and text temporary reference arguments",
            "161-consuming-matches.gti": "scalar, plain-enum, and text temporary reference arguments",
            "175-thread-local-storage.gti": "scalar, plain-enum, and text temporary reference arguments",
            "190-conditional-member-operators.gti": "fresh class-valued subscript arguments",
            "191-reference-parameter-packs.gti": "aggregate constant publication",
            "186-scalar-temporary-borrows.gti": "scalar, plain-enum, and text temporary reference arguments",
            "187-operator-temporary-borrows.gti": "scalar, plain-enum, and text temporary reference arguments",
            "182-bounded-array-borrows.gti": "generic fixed-array reference signatures",
            "181-general-object-layout.gti": "general sizeof/alignof",
            "183-immediate-functions.gti": "aggregate constant publication",
            "186-consuming-ranges.gti": "raw object extraction"}.get(
                name, "wrapping atomic read-modify-write")


def require_cpp_limitation(gti, source, output, env, optimization="O1", standard="c++23"):
    limitation = cpp_limitation(source.name)
    output.write_bytes(b"preserved unsupported output")
    result = subprocess.run(
        [str(gti), str(source), "--std", standard, "-" + optimization,
         *(["--execution-profile", "concurrent"] if source.name in CONCURRENT_EXAMPLES else []),
         "-o", str(output)], capture_output=True, text=True, env=env, timeout=CENSUS_TIMEOUT)
    assert (result.returncode == 65 and "GTI-B0003" in result.stderr
            and limitation in result.stderr
            and output.read_bytes() == b"preserved unsupported output"), result
    print(f"RECORDED C++ LIMITATION {source.name}/{standard}/{optimization}: {limitation}", flush=True)



def cases(root: Path) -> tuple[CaseContext, ...]:
    return tuple(CaseContext(
        provider="shipped-examples", identity=source.relative_to(root).as_posix(),
        source=source.relative_to(root).as_posix(), source_sha256=source_digest(source),
        execution_profile=("concurrent" if source.name in CONCURRENT_EXAMPLES
                           else "single-threaded"),
        loading="driver-default-prelude-with-stdlib-path-setdefault",
        observation=("sealed-lowered-census-with-cpp-rejection"
                     if source.name in LLVM_ONLY_EXAMPLES else "mir-census-emit-cpp"),
        unresolved=("llvm-target-applicability", "native-execution-outcome",
                    "native-dependencies", "native-optimization-endpoints"),
    ) for source in sorted((root / "examples").glob("*.gti")))


def environment(root: Path, inherited: dict[str, str]) -> dict[str, str]:
    result = dict(inherited)
    result.setdefault("GTI_STDLIB_PATH", str(root / "stdlib"))
    return result


def census_command(case: CaseContext, root: Path, gti: Path, output: Path) -> list[str]:
    return [str(gti), "--emit-cpp",
            *(["--execution-profile", "concurrent"]
              if case.execution_profile == "concurrent" else []),
            str(root / case.source), "-o", str(output)]


def observation_context(case: CaseContext) -> dict:
    native_only = Path(case.source).name in LLVM_ONLY_EXAMPLES
    return {
        "case": case.record(), "cwd": "repository-root", "timeout_seconds": CENSUS_TIMEOUT,
        "stdlib_environment": {"name": "GTI_STDLIB_PATH", "operation": "setdefault",
                               "repository_default": "stdlib"},
        "compile_observation": ({"mode": "sealed-lowered-program-inventory", "returncode": 0,
                                 "output_required": True, "oracle": "reviewed MIR body census",
                                 "cpp_rejection": "GTI-B0003: " + cpp_limitation(Path(case.source).name)}
                                if native_only else
                                {"mode": "--emit-cpp", "returncode": 0,
                                 "output_required": True, "oracle": "reviewed MIR body census"}),
    }
