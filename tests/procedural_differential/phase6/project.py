"""A throwaway fixture project and one-process compiles against a private
macro-cache namespace (RFC 0020 Phase 6, B1).

Every compile selects native explicitly (GTI_MACRO_ENGINE=aot; the default
engine is unchanged by owner rule) and traces units and library keys. The
namespace lives where the compiler puts it, under $HOME; a test never uses
"default". When a test is done its namespace directories are moved, by
literal path, into REMOVED (coordinator rule: no rm).

A namespace name is exactly 64 lowercase hex digits: the store refuses any
other name and then caches nothing, silently. So every compile that should
use storage goes through require_storage, which raises StorageOff if the
trace or the disk says storage was refused or off. LEDGER records what each
namespace was for, its size, and when and where it was moved.

P6_REMOVED overrides REMOVED (needed on Linux, where the SSD path does not
exist; the default there is ~/rfc-0020-removed, on the same disk)."""
from __future__ import annotations

import hashlib
import os
import pwd
import secrets
import re
import shutil
import subprocess
import sys
import threading
import time
from dataclasses import dataclass
from pathlib import Path

import p6trace as T

HOME = Path(pwd.getpwuid(os.geteuid()).pw_dir)
SSD = Path("/nonexistent")  # a local folder in the private copy; CI sets P6_REMOVED
REMOVED = Path(os.environ.get("P6_REMOVED") or (SSD if SSD.is_dir() else HOME / "rfc-0020-removed"))
RUN = f"{int(time.time())}-{os.getpid()}"
NAME = re.compile(r"[0-9a-f]{64}")
KINDS = ("expansions", "producers", "libraries")
# Since Phase 7 a namespace directory may hold the store's usage hint
# (procedural_store.h Usage::name): bytes on disk, never a record. Record
# counts and lists leave it out; listings, snapshots and sizes keep it, so a
# compile that must not write still may not rewrite it.
USAGE = ".usage-v1"


def is_record(path: Path) -> bool:
    return path.is_file() and path.name != USAGE


def roots(namespace: str) -> list[Path]:
    return [HOME / f".gti-macro-{k}-v1" / namespace for k in KINDS]


def snapshot(namespace: str) -> dict[str, tuple[int, str]]:
    """Every file under the namespace: relative path -> (size, sha256 of its
    bytes). By content, not time: since Phase 7 a hit sets the record's
    modification time ("the record's time says when it was last used",
    procedural_store.h Record::read), so a compile that only reads changes
    times but never contents. Any saved, rewritten or removed file still
    differs, the usage hint .usage-v1 included."""
    out = {}
    for root in roots(namespace):
        if root.exists():
            for p in sorted(root.rglob("*")):
                if p.is_file():
                    data = p.read_bytes()
                    out[str(p.relative_to(HOME))] = (len(data), hashlib.sha256(data).hexdigest())
    return out


class StorageOff(RuntimeError):
    """A run that should have used persistent storage did not."""


NAMESPACES: dict[str, dict] = {}  # this process's namespaces: what for, bytes, moved when and where
_LOCK = threading.Lock()
_MINE = threading.local()  # the namespaces the current thread created


def ledger(line: str) -> None:
    REMOVED.mkdir(parents=True, exist_ok=True)
    with open(REMOVED / "gti-macro-namespaces.tsv", "a") as f:
        f.write(f"{time.strftime('%Y-%m-%dT%H:%M:%S')}\t{RUN}\t{line}\n")


def retire(namespace: str, label: str = "") -> list[str]:
    """Move the namespace's directories aside (never rm). Across disks
    shutil.move copies, then removes the source, which frees the space."""
    assert NAME.fullmatch(namespace), namespace
    label = label or NAMESPACES.get(namespace, {}).get("label", "unlabelled")
    moved, nbytes = [], size(namespace)
    dest = REMOVED / f"gti-macro-{RUN}" / f"{label}-{namespace[:12]}"
    for kind, root in zip(KINDS, roots(namespace)):
        if root.exists():
            dest.mkdir(parents=True, exist_ok=True)
            shutil.move(str(root), str(dest / kind))
            moved.append(str(dest / kind))
    rec = NAMESPACES.setdefault(namespace, {"label": label})
    rec.update(bytes=nbytes, moved_to=str(dest) if moved else None,
               moved_at=time.strftime("%Y-%m-%dT%H:%M:%S"))
    ledger(f"moved\t{namespace}\t{label}\t{nbytes} bytes\t{rec['moved_to']}")
    return moved


def set_aside(path: Path) -> Path:
    """Move an earlier output away; nothing is deleted."""
    dest = REMOVED / f"gti-macro-{RUN}" / f"output-{path.name}-{time.time_ns()}"
    dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.move(str(path), str(dest))
    return dest


def retire_mine() -> None:
    """Retire every namespace this thread created and has not retired: one
    program runs in one thread, so this is that program's cleanup."""
    names, _MINE.names = getattr(_MINE, "names", []), []
    for ns in names:
        if "moved_at" not in NAMESPACES[ns]:
            retire(ns)


def drop_expansions(namespace: str) -> str:
    """Take the saved results away and keep the libraries and proofs, so
    the next compile must load the saved library. The records are renamed
    into a second registered namespace (their authentication names the
    first one, so they are inert there); the caller retires both."""
    other = new_namespace(NAMESPACES[namespace]["label"] + "-expansions")
    src, dst = roots(namespace)[0], roots(other)[0]
    if src.exists():
        src.rename(dst)
    return other


MIN_FREE = 5 << 30  # coordinator: never leave the internal disk under 5 GiB


def free_bytes() -> int:
    return shutil.disk_usage(HOME).free


def size(namespace: str) -> int:
    return sum(p.stat().st_size for r in roots(namespace) if r.exists() for p in r.rglob("*") if p.is_file())


def default_listing() -> dict[str, tuple[int, int]]:
    """The owner's default namespace, directories included: compared before
    and after every run."""
    return listing("default")


def listing(namespace: str) -> dict[str, tuple[int, int]]:
    """snapshot, plus an entry for each existing directory of it."""
    out = snapshot(namespace)
    out.update({str(r.relative_to(HOME)) + "/": (-1, 0) for r in roots(namespace) if r.exists()})
    return out


def sha(path: Path) -> str:
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def install(gti: Path, where: Path) -> Path:
    """A compiler that can be replaced or altered: a copy of gti in a
    directory whose other entries link to the original's, so it finds its
    library. The precompiled standard library is left out: it belongs to the
    original's exact bytes, and an altered copy would refuse it instead of
    compiling the library from its sources."""
    prefixed = gti.parent.name == "bin"
    here = where / "bin" if prefixed else where
    here.mkdir(parents=True)
    if prefixed:
        for x in gti.parent.parent.iterdir():
            if x.name == "share" and (x / "gti").is_dir():
                (where / "share/gti").mkdir(parents=True)
                for y in (x / "gti").iterdir():
                    if y.name == "stdlib":  # the compiler looks beside its real path
                        shutil.copytree(y, where / "share/gti/stdlib")
                    elif y.name != "precompiled-stdlib":
                        (where / "share/gti" / y.name).symlink_to(y)
            elif x.name != "bin":
                (where / x.name).symlink_to(x)
    for x in gti.parent.iterdir():
        if x.name != gti.name:
            (here / x.name).symlink_to(x)
    return copy(gti, here / gti.name)


def copy(src: Path, dst: Path) -> Path:
    dst.write_bytes(src.read_bytes())
    dst.chmod(0o755)
    return dst


def rebuild(gti: Path) -> Path:
    """Make a copied compiler another build of the same commit: the same
    code, other bytes (a new local signature on macOS, a byte after the end
    of the ELF file on Linux)."""
    old = sha(gti)
    if sys.platform == "darwin":
        subprocess.run(["/usr/bin/codesign", "--force", "--sign", "-", "--identifier", "gti-other-build", str(gti)],
                       check=True, capture_output=True)
    else:
        with gti.open("ab") as f:
            f.write(b"\0")
    assert sha(gti) != old
    return gti


class Watch:
    """Before/after listing of "default" and the namespaces of one run."""

    def __init__(self):
        self.before = default_listing()
        print(f"default namespace before: {len(self.before)} entries; free {free_bytes() >> 20} MiB; "
              f"namespaces move to {REMOVED}", flush=True)

    def finish(self) -> dict:
        after = default_listing()
        left = [n for n in NAMESPACES if any(r.exists() for r in roots(n))]
        print(f"default namespace after: {len(after)} entries, {'CHANGED' if after != self.before else 'untouched'}; "
              f"{len(NAMESPACES)} namespaces, {sum(v.get('bytes', 0) for v in NAMESPACES.values())} bytes, "
              f"{len(left)} not moved; ledger {REMOVED / 'gti-macro-namespaces.tsv'}", flush=True)
        return {"default_before": sorted(self.before), "default_after": sorted(after),
                "default_changed": after != self.before, "not_moved": left, "namespaces": NAMESPACES}


def guard(projected: int) -> None:
    """Refuse to start a run that would leave less than MIN_FREE."""
    free = free_bytes()
    if free - projected < MIN_FREE:
        raise SystemExit(f"NOT STARTED: {free >> 20} MiB free, run projects {projected >> 20} MiB, "
                         f"would leave under {MIN_FREE >> 30} GiB")


def new_namespace(label: str) -> str:
    """A random valid name, recorded with what it is for. Checks the
    free-space floor every time, so a long run stops before the disk fills."""
    guard(64 << 20)
    ns = secrets.token_hex(32)
    assert NAME.fullmatch(ns) and not any(r.exists() for r in roots(ns)), ns
    with _LOCK:
        NAMESPACES[ns] = {"label": label}
    _MINE.names = [*getattr(_MINE, "names", []), ns]
    ledger(f"new\t{ns}\t{label}")
    return ns


def require_storage(log: str, namespace: str) -> None:
    """Raise unless this native run used persistent storage in namespace."""
    if not NAME.fullmatch(namespace):
        raise StorageOff(f"namespace {namespace!r} is not 64 lowercase hex digits: the store refuses it")
    if why := T.refusal(log):
        raise StorageOff(f"persistent storage was refused or off: {why}")
    ran = [r for r in T.requests(log).values() if r.executions or r.replayed]
    if ran and not roots(namespace)[2].exists():
        raise StorageOff(f"{len(ran)} native requests ran and {roots(namespace)[2]} does not exist")


@dataclass
class Result:
    rc: int
    log: str
    program_rc: int | None
    program_out: str | None
    seconds: float

    @property
    def counts(self) -> dict[str, int]:
        return T.counts(self.log)

    @property
    def requests(self) -> dict[str, T.Request]:
        return T.requests(self.log)

    @property
    def outcome(self) -> tuple:
        """What must not depend on caching: compile rc, user diagnostics,
        the program's exit code and output."""
        return (self.rc, tuple(T.diagnostics(self.log)), self.program_rc, self.program_out)


class Project:
    def __init__(self, gti: Path, where: Path, files: dict[str, str], namespace: str):
        self.gti, self.where, self.namespace = Path(gti), Path(where), namespace
        self.must_build = False
        self.manifest = "gti.toml" in files  # gti build, not a direct compile
        self.where.mkdir(parents=True, exist_ok=True)
        for name, text in files.items():
            self.write(name, text)

    def write(self, name: str, text: str) -> None:
        (self.where / name).write_text(text)

    def read(self, name: str) -> str:
        return (self.where / name).read_text()

    def env(self, **extra) -> dict[str, str]:
        env = {k: v for k, v in os.environ.items()
               if k not in ("GTI_MACRO_DISABLE_CACHE", "GTI_MACRO_DISABLE_REPLAY", "GTI_STDLIB_PATH",
                            "GTI_RUNTIME_INCLUDE", "GTI_RUNTIME_LIBRARY") and not k.startswith("GTI_NATIVE_MACRO")}
        env.update(GTI_MACRO_ENGINE="aot", GTI_TRACE_MACRO_UNITS="1", GTI_TRACE_MACRO_LIBRARY_KEYS="1",
                   GTI_MACRO_CACHE_NAMESPACE=self.namespace)
        env.update({k: v for k, v in extra.items() if v is not None})
        for k, v in extra.items():
            if v is None:
                env.pop(k, None)
        return env

    def command(self, *args: str, out: str = "prog") -> list[str]:
        if self.manifest:
            return [str(self.gti), "build", "--offline", "--progress=never", "--color=never", *args]
        return [str(self.gti), "--progress=never", "--color=never", "--error-limit", "0",
                "main.gti", "-o", out, *args]

    def compile(self, *args: str, run: bool = True, program_args: tuple[str, ...] = (),
                timeout: int = 300, **env) -> Result:
        out = self.where / "prog"
        out.unlink(missing_ok=True)
        if self.manifest and (self.where / "build").exists():
            # Every run must see every request: no build output to reuse.
            (self.where / "build").rename(self.where / f"build-{time.time_ns()}")
        t = time.monotonic()
        p = subprocess.run(self.command(*args), cwd=self.where, env=self.env(**env),
                           capture_output=True, text=True, timeout=timeout)
        secs = time.monotonic() - t
        if self.must_build and p.returncode:
            raise RuntimeError(f"the fixture does not compile (rc {p.returncode}): "
                               f"{T.diagnostics(p.stderr)[:3] or p.stderr[-300:]}")
        prc = pout = None
        if self.manifest and p.returncode == 0:
            built = [x for x in (self.where / "build").rglob("app") if x.is_file() and os.access(x, os.X_OK)]
            if len(built) != 1:
                raise RuntimeError(f"gti build made {len(built)} programs called app")
            out = built[0]
        if run and p.returncode == 0 and out.exists():
            q = subprocess.run([str(out), *program_args], capture_output=True, text=True, timeout=30)
            prc, pout = q.returncode, q.stdout
        env = self.env(**env)
        if "GTI_MACRO_DISABLE_CACHE" not in env and "--no-cache" not in args \
                and env.get("GTI_MACRO_ENGINE") == "aot":
            require_storage(p.stderr, self.namespace)
        return Result(p.returncode, p.stderr, prc, pout, secs)

    def start(self, *args: str, out: str, **env) -> subprocess.Popen:
        """A compile started now, for concurrent-writer rows."""
        return subprocess.Popen(self.command(*args, out=out), cwd=self.where, env=self.env(**env),
                                stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
