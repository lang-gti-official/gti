"""Compare checked declarations against the same handwritten sensor program on macOS."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / "tests/project/declaration_pairs/device"


def prepare(root, generated):
    shutil.copytree(FIXTURE, root, ignore=shutil.ignore_patterns("build", "gti.lock"))
    app = root / "app"
    manifest = app / "gti.toml"
    if not generated:
        text = manifest.read_text()
        manifest.write_text(text[:text.index("[build-dependencies]")] + text[text.index("[targets."):])
        src = app / "src/sensors.gti"
        text = src.read_text()
        src.write_text(text[:text.index("[[device::channel")] +
                       "export int read_temperature() { return 19; }\n\n" +
                       text[text.index("export int sample"):])
    return app


def measure(app, compiler):
    start = time.monotonic()
    p = subprocess.run(["/usr/bin/time", "-l", compiler, "build", "--environment",
                        "simulator", "--verbose"], capture_output=True, text=True,
                       cwd=app, env=dict(os.environ, GTI_TRACE_DECLARATION_GENERATION="1"))
    elapsed = time.monotonic() - start
    log = p.stdout + p.stderr
    if p.returncode:
        raise RuntimeError(log)
    rss = int(re.search(r"(\d+)\s+maximum resident set size", log)[1])
    binary, = (app / "build/gti/dev").rglob("simulator")
    assert subprocess.check_output([binary]) == b"19\n"
    return {"ms": round(elapsed * 1000, 2), "rss_mib": round(rss / 2**20, 2),
            "bytes": binary.stat().st_size, "hit": "gti: cache hit" in log,
            "invoke_us": sum(map(int, re.findall(r"declaration-generation invoke_us=(\d+)", log))),
            "generation_us": sum(map(int, re.findall(r"declaration-generation total_us=(\d+)", log)))}


def allocations(app, compiler):
    provider = ROOT / "tests/fixtures/stdlib_adoption_allocation_counts.cpp"
    shutil.copyfile(provider, app / "counter.cpp")
    with (app / "gti.toml").open("a") as file:
        file.write('\n[package.native]\ncpp-sources = ["counter.cpp"]\n')
    (app / "src/simulator.gti").write_text("""import markers;
import sensors;
extern "C" {
  void adoption_count_begin();
  void adoption_count_end();
  uint64_t adoption_allocations();
}
int main() {
  unsafe { adoption_count_begin(); }
  int value = sample();
  unsafe {
    adoption_count_end();
    std::println(adoption_allocations());
  }
  return value == 19 ? 0 : 1;
}
""")
    p = subprocess.run([compiler, "build", "--environment", "simulator"], cwd=app,
                       text=True, capture_output=True)
    if p.returncode:
        raise RuntimeError(p.stdout + p.stderr)
    binary, = (app / "build/gti/dev").rglob("simulator")
    return int(subprocess.check_output([binary]))


def trial(root, compiler, generated):
    app = prepare(root, generated)
    result = {"clean": measure(app, compiler)}
    measure(app, compiler)  # let the driver learn a previously unseen file read
    result["warm"] = measure(app, compiler)
    src = app / "src/sensors.gti"
    src.write_text(src.read_text().replace("return 31;", "return 32;"))
    result["excluded_body"] = measure(app, compiler)
    src.write_text(src.read_text().replace("int read_temperature()", "int read_temperature(int n)")
                   .replace("return read_temperature();", "return read_temperature(1);"))
    result["signature"] = measure(app, compiler)
    result["allocations"] = allocations(app, compiler)
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("compiler", type=Path)
    parser.add_argument("--rounds", type=int, default=3)
    args = parser.parse_args()
    for i in range(args.rounds):
        for generated in ([False, True] if i % 2 == 0 else [True, False]):
            with tempfile.TemporaryDirectory() as folder:
                print(json.dumps({"generated": generated, **trial(
                    Path(folder) / "device", args.compiler.resolve(), generated)}), flush=True)
