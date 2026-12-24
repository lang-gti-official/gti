#!/usr/bin/env python3
"""Proof that a head's gti and gti-test come from one build of commit H
(verifier RESULT V42): the forcednative part tests the compiler linked
into gti-test, while every other part tests gti.

    build_record.py DIR H [--repo REPO] [--require-prefix]

DIR is a flat copy (DIR/gti, DIR/gti-test) or an installed prefix
(DIR/bin/gti, DIR/bin/gti-test). With --require-prefix (PROFILE=final,
verifier ruling 2026-12-18) it must be a read-only installed prefix with
gti-test beside gti, so both read the prefix's stdlib and runtime, never
their build worktree (prefix_pin.py); the pin line is printed.

DIR/SOURCE.txt must name H (as written, as the full commit it resolves to
in REPO, or as a hex word of 9 or more digits that is a prefix of H or
that H is a prefix of) and hold one "<sha256>  <path>" line for DIR/gti and one for
DIR/gti-test, each equal to the file's sha256 now. One record for both
binaries is the claim that one build of one tree made them; any other
commit-like hex word (7 to 40 hex digits) in its prose blocks. Prints the
two hashes; exit 1, with the reason, on a missing or mismatched record."""
import hashlib, re, subprocess, sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import prefix_pin  # noqa: E402

BINARIES = ("gti", "gti-test")
LINE = re.compile(r"^([0-9a-f]{64})\s+\*?(\S+)\s*$", re.M)


def sha256(p: Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def full_commit(repo: str | None, rev: str) -> str | None:
    if not repo:
        return None
    r = subprocess.run(["git", "-C", repo, "rev-parse", "-q", "--verify", f"{rev}^{{commit}}"],
                       capture_output=True, text=True)
    return r.stdout.strip() if r.returncode == 0 else None


def bindir(d: Path) -> Path:
    return d / "bin" if (d / "bin" / "gti").is_file() else d


def check(d: Path, h: str, repo: str | None = None, require_prefix: bool = False) -> tuple[list[str], dict]:
    bad, got = [], {}
    bd = bindir(d)
    if require_prefix:
        b, line = prefix_pin.pin(bd / "gti", True)
        bad += b
        got["pin"] = line
        if not (bd / "gti-test").is_file() or bd == d:
            bad.append(f"no {d}/bin/gti-test beside {d}/bin/gti: gti-test finds the stdlib and runtime "
                       "from its own path, so it must be in the same prefix")
    src = d / "SOURCE.txt"
    if src.is_file():
        text = src.read_text(errors="replace")
    elif (d / "NOTE.txt").is_file() and (d / "SHA256SUMS").is_file():
        # The coordinator's installed prefix (Phase 7 tied commit): NOTE.txt is
        # the record's prose and SHA256SUMS, relative to DIR, its sha256 lines;
        # the binaries' lines only. The same rules apply to the two together.
        src = d / "NOTE.txt"
        sums = [l for l in (d / "SHA256SUMS").read_text(errors="replace").splitlines()
                if (m := LINE.match(l + "\n")) and Path(m[2]).name in BINARIES]
        text = src.read_text(errors="replace") + "\n" + "\n".join(sums) + "\n"
    else:
        return [f"no build record {src} (nor NOTE.txt with SHA256SUMS)"], got
    names = {h} | ({full_commit(repo, h)} - {None})
    words = set(re.findall(r"[0-9A-Za-z_-]+", text))
    hexes = {w.lower() for w in words if re.fullmatch(r"[0-9a-fA-F]{9,40}", w)}
    named = bool(names & words) or any(
        re.fullmatch(r"[0-9a-f]{9,40}", n.lower()) and any(
            w.startswith(n.lower()) or n.lower().startswith(w) for w in hexes)
        for n in names)
    if not named:
        bad.append(f"{src} does not name {h}")
    # One build of one commit (verifier V43): any other commit-like hex word
    # (7 to 40 hex digits, outside the sha256 lines) blocks, so a record
    # such as "gti from X, gti-test from Y" cannot pass.
    prose = LINE.sub("", text)
    own = [n.lower() for n in names if re.fullmatch(r"[0-9a-fA-F]{7,40}", n)]
    others = sorted({w for w in re.findall(r"[0-9A-Za-z]+", prose)
                     for w in [w.lower()] if re.fullmatch(r"[0-9a-f]{7,40}", w)
                     and not any(w.startswith(n) or n.startswith(w) for n in own)})
    if others:
        bad.append(f"{src} names another commit-like word besides {h}: {others[:3]} "
                   "(one record, one build of one commit)")
    lines: dict[str, list[str]] = {}
    for digest, path in LINE.findall(text):
        lines.setdefault(Path(path).name, []).append(digest)
        where = Path(path) if Path(path).is_absolute() else d / path
        if Path(path).name in BINARIES and where.resolve().parent != bd.resolve():
            bad.append(f"{src}: its {Path(path).name} line names {path}, not a file in {bd}")
    for b in BINARIES:
        f = bd / b
        if not f.is_file():
            bad.append(f"no {f}")
            continue
        got[b] = sha256(f)
        rec = lines.get(b, [])
        if len(rec) != 1:
            bad.append(f"{src} records {len(rec)} sha256 lines for {b}, not 1")
        elif rec[0] != got[b]:
            bad.append(f"{f} is {got[b]}, but {src} records {rec[0]}")
    return bad, got


def main() -> int:
    args = sys.argv[1:]
    repo = None
    require = "--require-prefix" in args
    args = [a for a in args if a != "--require-prefix"]
    if "--repo" in args:
        k = args.index("--repo")
        repo = args[k + 1]
        del args[k:k + 2]
    if len(args) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    bad, got = check(Path(args[0]), args[1], repo, require)
    for b in bad:
        print("BLOCKER:", b)
    if not bad:
        print(f"build record: {args[0]} from {args[1]}: " +
              " ".join(f"{b}={got[b]}" for b in BINARIES))
        if got.get("pin"):
            print(got["pin"])
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
