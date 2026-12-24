#!/usr/bin/env python3
"""What a gti binary reads besides itself (RFC 0020 Phase 4 B, verifier
ruling 2026-12-18): the stdlib, runtime headers and runtime library.

The driver takes them from GTI_STDLIB_PATH, GTI_RUNTIME_INCLUDE and
GTI_RUNTIME_LIBRARY first, then from the installed prefix beside the binary
(<prefix>/share/gti/stdlib, <prefix>/include, <prefix>/lib), and only last
from the absolute build-worktree paths compiled into it. So a binary's
sha256 alone does not pin its behaviour.

    prefix_pin.py [--require-prefix] GTI...

Prints one line per binary:

    pin <gti> mode=prefix|embedded root=<path> gti=<sha256>
        stdlib=<sha256> include=<sha256> lib=<sha256> tree=<sha256>

(one line), where each tree hash covers every file's relative path, mode
bits, symlink target and bytes, and tree= covers the whole prefix (bin/
and share/gti's precompiled stdlib and host runtime record included; only
the build record SOURCE.txt is left out). Exit 1 with "BLOCKER:" lines when:
  - any of the three variables is set (the environment wins over the
    prefix; the gate refuses to start with one set);
  - with --require-prefix: GTI is not <prefix>/bin/gti of an installed
    prefix (share/gti/stdlib/prelude.gti, include/gti/runtime.hpp and
    lib/libgti_runtime.a beside it), so the embedded build path would be
    reached; or any file or directory in the prefix is writable.
Without --require-prefix (the fake and non-final runs), a binary that is
not in a prefix is pinned by the build paths it embeds (mode=embedded);
none found pins it as "none"."""
import hashlib, os, re, stat, sys
from pathlib import Path

# The build record beside the binaries (build_record.py checks it); no
# compiler reads it.
RECORD = "SOURCE.txt"
ENV = ("GTI_STDLIB_PATH", "GTI_RUNTIME_INCLUDE", "GTI_RUNTIME_LIBRARY")
EMBEDDED = re.compile(rb"(/[\x21-\x7e]*?)/(stdlib|runtime/include)\x00")


def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def tree_hash(root: Path) -> str:
    """Relative path, mode, link target and content of everything under
    root, in a fixed order; "missing" when root does not exist."""
    if not root.exists():
        return "missing"
    h = hashlib.sha256()
    paths = [root] if root.is_file() else sorted(
        (p for p in root.rglob("*") if p != root / RECORD), key=lambda p: p.as_posix())
    for p in paths:
        rel = p.name if p == root else p.relative_to(root).as_posix()
        st = p.lstat()
        h.update(f"{rel}\0{stat.S_IMODE(st.st_mode):o}\0".encode())
        if stat.S_ISLNK(st.st_mode):
            h.update(b"L" + os.readlink(p).encode() + b"\0")
        elif stat.S_ISREG(st.st_mode):
            h.update(b"F" + sha256_file(p).encode() + b"\0")
        else:
            h.update(b"D\0")
    return h.hexdigest()


def writable(root: Path) -> list[str]:
    out = []
    for p in [root, *root.rglob("*")]:
        st = p.lstat()
        if not stat.S_ISLNK(st.st_mode) and st.st_mode & 0o222:
            out.append(str(p))
    return out


def embedded_roots(gti: Path) -> tuple[Path | None, Path | None]:
    data = gti.read_bytes()
    stdlib = include = None
    for m in EMBEDDED.finditer(data):
        base = Path(m.group(1).decode())
        if m.group(2) == b"stdlib" and stdlib is None:
            stdlib = base / "stdlib"
        if m.group(2) == b"runtime/include" and include is None:
            include = base / "runtime/include"
    return stdlib, include


def pin(gti: Path, require_prefix: bool) -> tuple[list[str], str]:
    bad = []
    gti = Path(os.path.abspath(gti))
    if not gti.is_file():
        return [f"no binary {gti}"], ""
    if gti.is_symlink():
        bad.append(f"{gti} is a symlink; the driver finds its prefix from the path it runs as")
    prefix = gti.parent.parent
    installed = (gti.parent.name == "bin"
                 and (prefix / "share/gti/stdlib/prelude.gti").is_file()
                 and (prefix / "include/gti/runtime.hpp").is_file()
                 and (prefix / "lib/libgti_runtime.a").is_file())
    gsha = sha256_file(gti)
    if installed:
        w = writable(prefix)
        if w and require_prefix:
            bad.append(f"the prefix {prefix} is writable ({len(w)} entries, e.g. {w[0]}); make it read-only")
        line = (f"pin {gti} mode=prefix root={prefix} gti={gsha} "
                f"stdlib={tree_hash(prefix / 'share/gti/stdlib')} include={tree_hash(prefix / 'include')} "
                f"lib={tree_hash(prefix / 'lib')} tree={tree_hash(prefix)}")
        return bad, line
    if require_prefix:
        bad.append(f"{gti} is not <prefix>/bin/gti of an installed prefix (share/gti/stdlib/prelude.gti, "
                   "include/gti/runtime.hpp and lib/libgti_runtime.a beside it): it would read its "
                   "build worktree; cmake --install H into a prefix and make it read-only")
    stdlib, include = embedded_roots(gti)
    if stdlib is None and include is None:
        return bad, f"pin {gti} mode=embedded root=none gti={gsha} stdlib=none include=none lib=none tree=none"
    root = (stdlib or include).parent if stdlib else include.parent.parent
    return bad, (f"pin {gti} mode=embedded root={root} gti={gsha} "
                 f"stdlib={tree_hash(stdlib) if stdlib else 'none'} "
                 f"include={tree_hash(include) if include else 'none'} lib=none tree=none")


def main() -> int:
    args = sys.argv[1:]
    require = "--require-prefix" in args
    args = [a for a in args if a != "--require-prefix"]
    if not args:
        print(__doc__, file=sys.stderr)
        return 2
    bad = [f"{v} is set ({os.environ[v]}); the environment wins over the prefix: unset it"
           for v in ENV if os.environ.get(v)]
    lines = []
    for a in args:
        b, line = pin(Path(a), require)
        bad += b
        if line:
            lines.append(line)
    for line in lines:
        print(line)
    for b in bad:
        print("BLOCKER:", b)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
