"""Run in a disposable source tree, one compiler process per sample."""
import argparse
import json
from pathlib import Path
import statistics
import subprocess
import tempfile
import time


def write_project(root, count, annotated):
    modules = [f"sensor{i}" for i in range(count)]
    (root / "src").mkdir()
    (root / "gti.toml").write_text(
        'manifest-version = 1\n[package]\nname = "sensors"\nversion = "0.1.0"\n'
        '[targets.app]\nkind = "executable"\nroot = "src/main.gti"\n'
        '[modules]\nmarkers = "src/markers.gti"\n'
        + "".join(f'{m} = "src/{m}.gti"\n' for m in modules))
    (root / "src/markers.gti").write_text(
        'export module markers;\nexport namespace device {\n'
        '[[attribute]] struct channel { uint64_t number = 0; public: channel() = default; };\n}\n')
    for i, name in enumerate(modules):
        (root / f"src/{name}.gti").write_text(
            f'export module {name};\nimport markers;\n'
            + (f'[[device::channel({i})]]\n' if annotated else '')
            + f'export int read_{i}() {{ return {i}; }}\n')
    (root / "src/main.gti").write_text(
        'import markers;\n' + ''.join(f'import {m};\n' for m in modules)
        + 'int main() { return 0; }\n')
    return modules


def measure(root, command, rounds):
    elapsed, peak = [], []
    for _ in range(rounds):
        start = time.perf_counter()
        p = subprocess.run(['/usr/bin/time', '-l', *command], cwd=root, text=True,
                           capture_output=True)
        if p.returncode:
            raise SystemExit(p.stderr)
        elapsed.append((time.perf_counter() - start) * 1000)
        peak.append(int(next(s for s in p.stderr.splitlines()
                             if 'maximum resident set size' in s).split()[0]))
    return [round(statistics.median(elapsed), 2), statistics.median(peak)]


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('compiler', type=Path)
    parser.add_argument('--contracts', action='store_true')
    parser.add_argument('--rounds', type=int, default=5)
    args = parser.parse_args()
    compiler = str(args.compiler.resolve())
    for count in [0, 1, 16]:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            modules = write_project(root, count, args.contracts)
            commands = {'check': [compiler, 'check', 'app']}
            if args.contracts and modules:
                commands['discover'] = [compiler, 'contracts', 'app',
                    '--attribute', 'markers:device::channel'] + [
                        a for m in modules for a in ('--module', m)]
            for name, command in commands.items():
                ms, rss = measure(root, command, args.rounds)
                print(json.dumps(dict(modules=count, operation=name, ms=ms, peak_bytes=rss)))
