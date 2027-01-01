"""Reproduce the unannotated project baseline with a specific GTI executable."""
import argparse
import json
import pathlib
import statistics
import subprocess
import tempfile
import time

PAIRS = (("desktop", "server"), ("hardware", "simulator"))


def measure(compiler, rounds):
    samples = []
    for pair in PAIRS:
        for target in pair:
            for _ in range(rounds):
                with tempfile.TemporaryDirectory() as tmp:
                    root = pathlib.Path(tmp)
                    (root / "src").mkdir()
                    manifest = 'manifest-version = 1\n[package]\nname = "baseline"\nversion = "0.1.0"\n'
                    for role in pair:
                        manifest += (f'[targets.{role}]\nkind = "executable"\n'
                                     f'root = "src/main.gti"\ndefines = ["{role.upper()}"]\n')
                    (root / "gti.toml").write_text(manifest)
                    source = root / "src/main.gti"
                    source.write_text(f'''#if defined({target.upper()}) && !defined({pair[1-pair.index(target)].upper()})
int main() {{ std::println("{target}"); return 0; }}
#else
#error "wrong target"
#endif
''')
                    for state in ("clean", "warm", "edit"):
                        if state == "edit":
                            source.write_text(source.read_text().replace(f'"{target}"', f'"{target}-edit"'))
                        start = time.monotonic()
                        subprocess.run([compiler, "build", target], cwd=root, check=True,
                                       stdout=subprocess.DEVNULL)
                        elapsed = time.monotonic() - start
                        binary, = (root / "build/gti/dev").glob(f"*/{target}")
                        actual = subprocess.check_output([binary], text=True).strip()
                        expected = target + ("-edit" if state == "edit" else "")
                        if actual != expected:
                            raise RuntimeError(f"{actual} != {expected}")
                        samples.append((target, state, elapsed))
    return {state: round(1000 * statistics.median(s for _, kind, s in samples if kind == state), 2)
            for state in ("clean", "warm", "edit")}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=pathlib.Path)
    parser.add_argument("--rounds", type=int, default=3)
    args = parser.parse_args()
    print(json.dumps({"compiler": str(args.compiler.resolve()), "rounds_per_target": args.rounds,
                      "median_ms": measure(args.compiler.resolve(), args.rounds)}))
