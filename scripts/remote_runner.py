#!/usr/bin/env python3
"""Disposable SSH build/test runs; see docs/architecture/agent-workflow.md.

The remote account and submitted commands are trusted, like a local terminal.
Path checks constrain this helper's extraction and cleanup, not arbitrary code
executed by a build. No credentials, ignored build trees or Git configuration
are copied from the working tree. Committed Git history travels in a bundle;
it must not contain secrets. Heavy files are removed before a run is finished.
"""
from __future__ import annotations

import argparse
import agent_storage
import importlib.util
import base64
import contextlib
import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath
import platform
import re
import shlex
import shutil
import signal
import stat
import subprocess
import sys
import tarfile
import tempfile
import time
import unicodedata
import uuid

SCHEMA = 1
SETTINGS_SCHEMA = 2
DEFAULT_ROOT = "/private/tmp/gti-remote-runner"
HOSTS = {
    "mini": {"prefer_external_storage": True, "host": "lukeh@100.103.38.120", "root": DEFAULT_ROOT,
             "python": "/opt/homebrew/bin/python3", "transport": "ssh", "platform": "Darwin"},
    "ubuntu-6": {"host": "root@100.77.66.96", "root": "/tmp/gti-remote-runner",
                 "python": "/usr/bin/python3", "transport": "tailscale", "platform": "Linux",
                 "cpus": 6, "memory_gib": 13, "jobs": 3, "test_jobs": 6,
                 "cc": "/usr/bin/gcc-14", "cxx": "/usr/bin/g++-14"},
    "ubuntu-8": {"host": "root@100.81.111.76", "root": "/tmp/gti-remote-runner",
                 "python": "/usr/bin/python3", "transport": "tailscale", "platform": "Linux",
                 "cpus": 8, "memory_gib": 13, "jobs": 3, "test_jobs": 6,
                 "cc": "/usr/bin/gcc-14", "cxx": "/usr/bin/g++-14"},
}
HOST_NAME = re.compile(r"[a-zA-Z0-9][a-zA-Z0-9_-]{0,63}\Z")
RETENTION = 24 * 60 * 60
MAX_INPUT = 1024 * 1024 * 1024
MAX_RESULTS = 32 * 1024 * 1024
RUN_ID = re.compile(r"run-[0-9a-f]{32}\Z")
TERMINAL = {"passed", "failed", "cancelled", "timed-out", "interrupted"}
# One lookup may traverse at most 32 symlinks on macOS (MAXSYMLINKS; Linux
# allows 40). The link itself counts, so a model chain allows 31 more hops.
LINK_HOPS = 31
LINK_TARGET_BYTES = 1023  # macOS PATH_MAX (1024) includes the terminating NUL
# Code points HFS+ ignores in names (Git's core.protectHFS list), so
# ".g\u200cit" is ".git" there. APFS and exFAT also ignore case.
HFS_IGNORABLE = dict.fromkeys(map(ord, "\u200c\u200d\u200e\u200f\u202a\u202b\u202c\u202d\u202e"
                                       "\u206a\u206b\u206c\u206d\u206e\u206f\ufeff"))


class RunnerError(RuntimeError):
    pass


def read_json(path):
    return json.loads(Path(path).read_text())


def write_json(path, value):
    path = Path(path)
    temporary = path.with_suffix(".tmp")
    temporary.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n")
    temporary.replace(path)


def validate_connection(config):
    fields = {"prefer_external_storage", "window_root", "host", "root", "python", "transport", "platform", "cpus", "memory_gib", "jobs", "test_jobs", "cc", "cxx",
              "gcp_project", "gcp_zone", "gcp_account", "known_hosts"}
    if not isinstance(config, dict) or set(config) - fields:
        raise RunnerError("runner connection has unknown fields")
    host = config.get("host")
    if (not isinstance(host, str) or not host or host.startswith("-")
            or any(c.isspace() or c == "\0" for c in host)):
        raise RunnerError("provide an SSH alias or user@host; SSH/Tailscale authentication must already work")
    if "prefer_external_storage" in config and type(config["prefer_external_storage"]) is not bool:
        raise RunnerError("prefer_external_storage must be boolean")
    if "window_root" in config:
        validate_connection({k: v for k, v in config.items() if k not in {"window_root"}} | {"root": config["window_root"]})
    root = config.get("root", "")
    if (not isinstance(root, str) or not root.startswith("/")
            or ".." in PurePosixPath(root).parts
            or PurePosixPath(root).name != "gti-remote-runner" or "\0" in root):
        raise RunnerError("remote root must be absolute, without '..', and end in gti-remote-runner")
    python = config.get("python")
    if not isinstance(python, str) or not python or "\0" in python:
        raise RunnerError("remote Python executable must be a nonempty path/name")
    for key in ("cc", "cxx"):
        if key in config and (not isinstance(config[key], str) or not config[key] or "\0" in config[key]):
            raise RunnerError(f"runner {key} must be a nonempty executable path/name")
    if config.get("transport", "ssh") not in ("ssh", "tailscale", "gcloud-iap"):
        raise RunnerError("transport must be ssh, tailscale or gcloud-iap")
    cloud_fields = {"gcp_project", "gcp_zone", "gcp_account", "known_hosts"}
    if config.get("transport") == "gcloud-iap":
        if not cloud_fields <= config.keys() or not re.fullmatch(r"gti-spot-[0-9a-f]{32}", host):
            raise RunnerError("IAP requires a leased Spot instance and explicit project/zone/account/host keys")
        for key in ("gcp_project", "gcp_zone"):
            if not isinstance(config[key], str) or not re.fullmatch(r"[a-z][a-z0-9-]{2,62}", config[key]):
                raise RunnerError(f"invalid IAP {key}")
        if not isinstance(config["gcp_account"], str) or not re.fullmatch(r"[A-Za-z0-9_.+%-]+@[A-Za-z0-9.-]+", config["gcp_account"]):
            raise RunnerError("invalid IAP account")
        if not isinstance(config["known_hosts"], str) or not Path(config["known_hosts"]).is_absolute() or "\0" in config["known_hosts"]:
            raise RunnerError("IAP host-key file must be an absolute local path")
    elif cloud_fields & config.keys():
        raise RunnerError("cloud identity fields require gcloud-iap transport")
    for key in ("jobs", "test_jobs", "cpus", "memory_gib"):
        if key in config and (type(config[key]) is not int or config[key] < 1):
            raise RunnerError(f"runner {key} must be a positive integer")
    if config.get("platform") not in (None, "Darwin", "Linux"):
        raise RunnerError("runner platform must be Darwin or Linux")
    return config


def load_settings(path):
    settings = {"schema": SETTINGS_SCHEMA, "default": "mini",
                "hosts": {name: dict(config) for name, config in HOSTS.items()}}
    if Path(path).exists():
        saved = read_json(path)
        if not isinstance(saved, dict):
            raise RunnerError("runner settings must be an object")
        if "host" in saved and "schema" not in saved:
            # Preserve the old single-host connection, including custom paths.
            settings["hosts"]["mini"].update(saved)
            if saved.get("root", DEFAULT_ROOT) != DEFAULT_ROOT:
                settings["hosts"]["mini"]["prefer_external_storage"] = False
            if saved["host"] != HOSTS["mini"]["host"] and "platform" not in saved:
                settings["hosts"]["mini"].pop("platform", None)
            validate_connection(settings["hosts"]["mini"])
        else:
            if saved.get("schema") != SETTINGS_SCHEMA or not isinstance(saved.get("hosts"), dict):
                raise RunnerError("unsupported runner settings schema")
            for name, config in saved["hosts"].items():
                if not HOST_NAME.fullmatch(name) or not isinstance(config, dict):
                    raise RunnerError("invalid named runner settings")
                config = dict(config)
                if (name == "mini" and config.get("root") == DEFAULT_ROOT
                        and config.get("host") == HOSTS["mini"]["host"]):
                    config.setdefault("prefer_external_storage", True)
                settings["hosts"][name] = validate_connection(config)
            settings["default"] = saved.get("default")
            if not isinstance(settings["default"], str) or settings["default"] not in settings["hosts"]:
                raise RunnerError("default runner is not configured")
    return settings


def save_connection(path, name, config, make_default=False):
    from build_window import Window
    if not isinstance(name, str) or not HOST_NAME.fullmatch(name):
        raise RunnerError("invalid named runner settings")
    path.parent.mkdir(parents=True, exist_ok=True)
    # Serialize only metadata updates, never network calls or validation runs.
    window = Window(path.parent / "settings-window", slots={"suite": 1}, poll=0.1)
    with window.acquire("suite", ["remote-runner", "configure"]):
        settings = load_settings(path)
        settings["hosts"][name] = validate_connection(config)
        if make_default:
            settings["default"] = name
        # Older task worktrees can still read the original single-host fields
        # during a rolling update. Preserve their Mini connection until rebased.
        settings.update({key: settings["hosts"][settings["default"]][key]
                         for key in ("host", "root", "python")})
        write_json(path, settings)


def select_connection(args, settings, local, run_id=None):
    record = local / "runs" / (run_id + ".json") if run_id else None
    if record and record.exists():
        saved = read_json(record)
        if (not isinstance(saved, dict) or saved.get("schema") != SETTINGS_SCHEMA
                or saved.get("id") != run_id):
            raise RunnerError("saved run connection identity mismatch")
        if (not isinstance(saved.get("runner"), str) or not HOST_NAME.fullmatch(saved["runner"])
                or "connection" not in saved):
            raise RunnerError("saved run connection is incomplete")
        name, config = saved["runner"], validate_connection(saved["connection"])
        # A changed default/environment must not redirect a detached run.
        if args.runner and args.runner != name:
            raise RunnerError(f"{run_id} belongs to {name}; omit --runner to use its recorded host")
        for key in ("host", "root", "python", "transport"):
            if getattr(args, key) is not None and getattr(args, key) != config.get(key):
                raise RunnerError(f"{run_id} has a recorded {key}; connection overrides would redirect its evidence")
        return name, config
    name = (args.runner if args.runner is not None
            else os.environ.get("GTI_REMOTE_RUNNER") or settings["default"])
    if not HOST_NAME.fullmatch(name):
        raise RunnerError("runner name must use letters, digits, '-' or '_'")
    if name not in settings["hosts"] and not (args.host or os.environ.get("GTI_REMOTE_HOST")):
        raise RunnerError(f"unknown runner {name!r}; choose one of {', '.join(settings['hosts'])}, or configure --host")
    config = dict(settings["hosts"].get(name, {"root": DEFAULT_ROOT,
                                            "python": "/opt/homebrew/bin/python3", "transport": "ssh"}))
    config.update({key: value for key, value in {
        "host": args.host if args.host is not None else os.environ.get("GTI_REMOTE_HOST") or None,
        "root": args.root if args.root is not None else os.environ.get("GTI_REMOTE_ROOT") or None, "python": args.python,
        "transport": args.transport, "cc": args.cc, "cxx": args.cxx}.items() if value is not None})
    if args.root is not None or os.environ.get("GTI_REMOTE_ROOT"):
        config["prefer_external_storage"] = False
    return name, validate_connection(config)


def record_connection(local, run_id, name, config):
    if not isinstance(name, str) or not HOST_NAME.fullmatch(name):
        raise RunnerError("invalid run's named runner")
    validate_connection(config)
    directory = local / "runs"
    directory.mkdir(parents=True, exist_ok=True)
    path = directory / (valid_id(run_id) + ".json")
    if path.exists():
        raise RunnerError("refusing to overwrite an existing run connection")
    write_json(path, {"schema": SETTINGS_SCHEMA, "id": run_id, "runner": name,
                      "connection": config})


def window_slots():
    # The 13-GiB Ubuntu hosts must not stack two large compiler builds. This
    # server-side policy is identical for every worktree/client on that host.
    return {"build": 1 if platform.system() == "Linux" else 2, "suite": 1}


def sibling_llvm_pin():
    """The llvm_pin module beside this file, as an ordinary import, or None."""
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    try:
        import llvm_pin
    except ImportError:
        return None
    finally:
        sys.path.pop(0)
    return llvm_pin


def load_llvm_pin(scripts):
    """scripts/llvm_pin.py loaded from one directory, or None when absent."""
    path = Path(scripts) / "llvm_pin.py"
    if not path.is_file():
        return None
    spec = importlib.util.spec_from_file_location("gti_remote_llvm_pin", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def llvm_directory(source=None):
    """An installed LLVM of GTI's pinned major (scripts/llvm_pin.py).

    A deployed worker carries only this file, so it reads the pin from the
    snapshot it is about to build. Only without either does it fall back to
    the host's default llvm-config, which on Ubuntu is often an older major
    (CMake then refuses it)."""
    pin, root = sibling_llvm_pin(), None
    if pin is None and source:
        pin, root = load_llvm_pin(Path(source) / "scripts"), Path(source)
    if pin is not None:
        found = pin.discover() if root is None else pin.discover(root)
        return str(found) if found else None
    executable = shutil.which("llvm-config")
    if executable:
        result = subprocess.run([executable, "--cmakedir"], capture_output=True, text=True)
        path = Path(result.stdout.strip())
        if result.returncode == 0 and path.is_absolute() and (path / "LLVMConfig.cmake").is_file():
            return str(path)
    return None


def git(repo, *arguments):
    result = subprocess.run(["git", "-C", str(repo), *arguments], capture_output=True)
    if result.returncode:
        raise RunnerError(result.stderr.decode(errors="replace").strip())
    return result.stdout


def local_directory(repo):
    common = git(repo, "rev-parse", "--path-format=absolute", "--git-common-dir").decode().strip()
    return Path(common) / "gti-remote-runner"


def valid_id(value):
    if not RUN_ID.fullmatch(value):
        raise RunnerError("invalid run ID; expected run- followed by 32 lowercase hexadecimal digits")
    return value


def no_symlink(path):
    # Check ancestors as well: a harmless-looking leaf can traverse a symlink.
    for component in (path, *path.parents):
        if component.is_symlink():
            raise RunnerError(f"symlinks are not permitted in managed paths: {component}")


def root_directory(value, create=False):
    path = Path(value)
    if not path.is_absolute() or ".." in path.parts or path.name != "gti-remote-runner":
        raise RunnerError("remote root must be absolute, without '..', and end in gti-remote-runner")
    agent_storage.require_available(path)
    no_symlink(path)
    if create and not path.exists():
        path.mkdir(parents=True, mode=0o700)
        write_json(path / "owner.json", {"schema": SCHEMA, "uid": os.getuid()})
    try:
        owner = read_json(path / "owner.json")
    except (OSError, ValueError) as error:
        raise RunnerError(f"refusing unmarked remote root: {path}") from error
    if owner != {"schema": SCHEMA, "uid": os.getuid()} or path.stat().st_uid != os.getuid():
        raise RunnerError(f"remote root is not owned by this runner/account: {path}")
    no_symlink(path / "runs")
    no_symlink(path / "window")
    no_symlink(path / "maintenance")
    (path / "runs").mkdir(exist_ok=True)
    return path


def run_directory(root, run_id):
    path = root / "runs" / valid_id(run_id)
    no_symlink(path)
    if read_json(path / "owner.json") != {"schema": SCHEMA, "id": run_id}:
        raise RunnerError(f"refusing unmarked run directory: {path}")
    return path


def alive(pid):
    if not isinstance(pid, int) or pid <= 0:
        return False
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


def active(state):
    # A killed worker can leave a native compiler alive. Do not delete its tree.
    return alive(state.get("pid")) or alive(state.get("child_pid"))


def folded(component):
    """A name component as a case-, normalization- or HFS-insensitive host sees it."""
    canonical = unicodedata.normalize("NFD", component).translate(HFS_IGNORABLE)
    return unicodedata.normalize("NFD", canonical.casefold())


def unassigned(text):
    """A code point this Python's Unicode database does not know yet.

    A host with newer case tables may fold it with another name (APFS merges
    U+A7CE/U+A7CF, unassigned in Unicode 16), so `folded()` cannot vouch for it.
    """
    return next((c for c in text if not c.isascii() and unicodedata.category(c) == "Cn"), None)


def reserved(component):
    """Git metadata or an excluded `.env` file, under any spelling a host may fold."""
    name = folded(component)
    return name in (".git", ".env") or name.startswith(".env.")


def link_text(name, target):
    """Check a symlink's literal target; it is never followed on the host."""
    if (not isinstance(target, str) or not target or target.startswith("/")
            or "\0" in target or "\\" in target
            or len(target.encode("utf-8", "surrogateescape")) > LINK_TARGET_BYTES):
        raise RunnerError(f"symlink {name!r} needs a nonempty relative target of at most "
                          f"{LINK_TARGET_BYTES} bytes, not {target[:80]!r}")
    if any(reserved(part) for part in target.split("/")):
        raise RunnerError(f"symlink {name!r} -> {target!r} names Git metadata or an excluded .env file")
    if unassigned(target):
        raise RunnerError(f"symlink {name!r} -> {target!r} contains unassigned code point "
                          f"U+{ord(unassigned(target)):04X}; a host may fold it with another name")
    return target


def resolve_links(files, links):
    """Resolve every symlink against the closed snapshot tree, never the host.

    `files` holds regular-file paths and `links` maps symlink paths to their
    literal targets, all relative POSIX member names. Resolution follows the
    POSIX rules over this tree alone: a component that is a member link is
    replaced by its target before any later `..` applies, so chained links are
    resolved physically, not lexically. Refused: an absolute or overlong target,
    one naming `.git`/`.env` in any spelling, `..` above the root, a loop or a
    chain the host could not follow, a component through a regular file, and
    any target that is not a member file or a directory containing members
    (dangling, ignored, excluded or outside the repository). Every name must be
    a plain file or link, no member may lie beyond a link, and no two spellings
    may fold to one name on a case- or normalization-insensitive filesystem, so
    the exact-spelling model is also what such a host resolves and writes never
    pass through a link. Names and targets with code points unassigned in this
    Python's Unicode database are refused, since their folding is unknown.
    Returns each link's resolved member path ("" is root).
    """
    directories = {""}
    for name in (*files, *links):
        parts = PurePosixPath(name).parts
        directories.update("/".join(parts[:count]) for count in range(1, len(parts)))
    for name in (*files, *links):
        if unassigned(name):
            raise RunnerError(f"snapshot entry {name!r} contains unassigned code point "
                              f"U+{ord(unassigned(name)):04X}; a host may fold it with another name")
    spellings = {}
    for name in (*directories, *files, *links):
        key = "/".join(folded(part) for part in name.split("/"))
        if spellings.setdefault(key, name) != name:
            raise RunnerError(f"snapshot entries {spellings[key]!r} and {name!r} are one name on a "
                              "case- or normalization-insensitive filesystem")
    for name in (*files, *links):
        parts = PurePosixPath(name).parts
        if name in directories:
            raise RunnerError(f"snapshot entry is both a directory and a file or link: {name!r}")
        if any("/".join(parts[:count]) in links for count in range(1, len(parts))):
            raise RunnerError(f"snapshot entry lies beyond a symlink: {name!r}")
    resolved = {}
    for name, target in links.items():
        current = list(PurePosixPath(name).parts[:-1])
        pending = link_text(name, target).split("/")[::-1]  # a stack: next part last
        hops, regular = 0, False
        while pending:
            part = pending.pop()
            if regular:
                raise RunnerError(f"symlink {name!r} -> {target!r} continues through a regular file")
            if part in ("", "."):
                continue
            if part == "..":
                if not current:
                    raise RunnerError(f"symlink {name!r} -> {target!r} escapes the repository root")
                current.pop()
                continue
            candidate = "/".join((*current, part))
            if candidate in links:
                hops += 1
                if hops > LINK_HOPS:
                    raise RunnerError(f"symlink {name!r} -> {target!r} loops or chains more than "
                                      f"{LINK_HOPS + 1} links")
                pending.extend(link_text(candidate, links[candidate]).split("/")[::-1])
            elif candidate in files or candidate in directories:
                current.append(part)
                regular = candidate in files
            else:
                raise RunnerError(f"symlink {name!r} -> {target!r} is dangling or leaves the snapshot "
                                  "(missing, ignored, excluded or outside the repository)")
        resolved[name] = "/".join(current)
    return resolved


def confirm_link(path, expected, label):
    """The host must resolve a created link exactly where the model did.

    `Path.resolve` follows the link without the kernel's chain limit; `os.stat`
    then proves the kernel itself reaches the same file (ELOOP, case folding).
    """
    try:
        actual = path.resolve(strict=True)
        same = os.path.samestat(os.stat(path), os.stat(expected))
    except (OSError, RuntimeError) as error:
        raise RunnerError(f"{label} {path} does not resolve: {error}") from error
    if actual != expected or not same:
        raise RunnerError(f"{label} {path} resolves to {actual}, not {expected}")


def inspect_members(archive, maximum, links=False):
    """Validate the whole archive before anything is written.

    Members are regular files only, except that a source snapshot (`links`)
    may also carry symlinks that resolve inside its own tree. Returns the
    members and each link's resolved member path.
    """
    members = archive.getmembers()
    total = 0
    seen = set()
    files, symlinks = set(), {}
    for member in members:
        path = PurePosixPath(member.name)
        if (not (member.isfile() or (links and member.issym())) or path.is_absolute()
                or ".." in path.parts or not path.parts or str(path) in seen
                or "\\" in member.name or (links and any(reserved(part) for part in path.parts))):
            raise RunnerError(f"unsafe/duplicate archive entry: {member.name!r}")
        seen.add(str(path))
        if member.issym():
            symlinks[str(path)] = member.linkname
        else:
            files.add(str(path))
        total += member.size
        if total > maximum or len(members) > 100000:
            raise RunnerError("archive exceeds runner size/file-count limit")
    return members, (resolve_links(files, symlinks) if links else {})


def safe_members(archive, maximum, links=False):
    return inspect_members(archive, maximum, links)[0]


def extract(archive_path, destination, maximum, links=False):
    with tarfile.open(archive_path) as archive:
        members, resolved = inspect_members(archive, maximum, links)
        pending = []
        for member in members:
            path = destination / member.name
            no_symlink(path)
            path.parent.mkdir(parents=True, exist_ok=True)
            if member.issym():
                pending.append((member, path))
                continue
            with archive.extractfile(member) as source, path.open("xb") as target:
                shutil.copyfileobj(source, target)
            path.chmod(member.mode & 0o777)
        # Links are created only after every file exists, so no write can pass
        # through one. Each is then confirmed on the real filesystem to resolve
        # where the archive model said, inside the destination.
        for member, path in pending:
            no_symlink(path)
            os.symlink(member.linkname, path)
        root = destination.resolve() if pending else None
        for member, path in pending:
            expected = root.joinpath(*PurePosixPath(resolved[str(PurePosixPath(member.name))]).parts)
            confirm_link(path, expected, "extracted symlink")


def add_bytes(archive, name, contents, mode=0o644):
    entry = tarfile.TarInfo(name)
    entry.size = len(contents)
    entry.mode = mode
    entry.mtime = 0
    archive.addfile(entry, io.BytesIO(contents))


def add_link(archive, name, target):
    """Archive the link itself; its target travels as text and is never copied."""
    entry = tarfile.TarInfo(name)
    entry.type = tarfile.SYMTYPE
    entry.linkname = target
    entry.mode = 0o777
    entry.mtime = 0
    archive.addfile(entry)


def snapshot_stamp(info):
    return (info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns,
            info.st_ctime_ns, info.st_mode)


class SnapshotTree:
    """Bounded descriptor traversal: no component of a source read follows a link."""

    def __init__(self, root):
        if (not all(hasattr(os, flag) for flag in ("O_NOFOLLOW", "O_DIRECTORY", "O_NONBLOCK"))
                or any(function not in os.supports_dir_fd
                       for function in (os.open, os.stat, os.readlink))
                or os.stat not in os.supports_follow_symlinks):
            raise RunnerError("snapshot requires descriptor-relative nofollow filesystem operations")
        self.flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_DIRECTORY
        self.root = Path(root)
        self.fd = os.open(self.root.anchor, self.flags)
        self.directories = {}
        self.cached_parent = None
        self.cached_key = None
        try:
            # Also pin the canonical root's ancestors, instead of following an
            # absolute pathname whose intermediate component could be swapped.
            for component in self.root.parts[1:]:
                child = os.open(component, self.flags, dir_fd=self.fd)
                os.close(self.fd)
                self.fd = child
            self.directories[()] = snapshot_stamp(os.fstat(self.fd))
        except BaseException:
            os.close(self.fd)
            raise

    def close(self):
        try:
            if self.cached_parent is not None:
                os.close(self.cached_parent)
                self.cached_parent = None
                self.cached_key = None
        finally:
            os.close(self.fd)

    @contextlib.contextmanager
    def parent(self, name):
        parts = PurePosixPath(name).parts
        if not parts or PurePosixPath(name).is_absolute() or any(p in (".", "..") for p in parts):
            raise RunnerError(f"invalid snapshot path: {name}")
        key = parts[:-1]
        if key == self.cached_key:
            # One pinned lexical parent is enough for sorted Git entries.
            # A renamed namespace can only expose its original contents here;
            # final fresh-root traversal still checks every recorded path.
            current = os.dup(self.cached_parent)
            try:
                yield current, parts[-1]
            finally:
                os.close(current)
            return
        current = os.dup(self.fd)
        try:
            if snapshot_stamp(os.fstat(current)) != self.directories[()]:
                raise RunnerError(f"source directory changed during snapshot: {name}; retry")
            for index, component in enumerate(parts[:-1], 1):
                info = os.stat(component, dir_fd=current, follow_symlinks=False)
                if stat.S_ISLNK(info.st_mode):
                    raise RunnerError(f"snapshot entry lies beyond a symlink: {name}")
                if not stat.S_ISDIR(info.st_mode):
                    raise NotADirectoryError(name)
                child = os.open(component, self.flags, dir_fd=current)
                try:
                    stamp = snapshot_stamp(os.fstat(child))
                    key = parts[:index]
                    if stamp != snapshot_stamp(info) or stamp != self.directories.setdefault(key, stamp):
                        raise RunnerError(f"source directory changed during snapshot: {name}; retry")
                except BaseException:
                    os.close(child)
                    raise
                os.close(current)
                current = child
            cached = os.dup(current)
            if self.cached_parent is not None:
                os.close(self.cached_parent)
            self.cached_parent, self.cached_key = cached, key
            yield current, parts[-1]
        finally:
            os.close(current)

    def inspect(self, name):
        with self.parent(name) as (parent, leaf):
            info = os.stat(leaf, dir_fd=parent, follow_symlinks=False)
            target = os.readlink(leaf, dir_fd=parent) if stat.S_ISLNK(info.st_mode) else None
            if snapshot_stamp(info) != snapshot_stamp(os.stat(leaf, dir_fd=parent, follow_symlinks=False)):
                raise RunnerError(f"source changed during snapshot: {name}; retry")
            return info, target

    def read(self, name, stamp):
        with self.parent(name) as (parent, leaf):
            # A FIFO or device substituted after inspect must not block or be
            # read before its descriptor's regular-file identity is checked.
            fd = os.open(leaf, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=parent)
            try:
                opened = os.fstat(fd)
                if not stat.S_ISREG(opened.st_mode) or snapshot_stamp(opened) != stamp:
                    raise RunnerError(f"source changed during snapshot: {name}; retry")
                # One byte past the checked size detects growth without an
                # unbounded read or buffering a second copy of a large file.
                with os.fdopen(fd, "rb", closefd=False) as source:
                    data = source.read(stamp[2] + 1)
                if len(data) != stamp[2] or snapshot_stamp(os.fstat(fd)) != stamp:
                    raise RunnerError(f"source changed during snapshot: {name}; retry")
                return data
            finally:
                os.close(fd)


def snapshot(repo, destination):
    """Copy the actual working tree, including nonignored new files and deletions."""
    repo = Path(git(repo, "rev-parse", "--show-toplevel").decode().strip()).resolve()
    try:
        with contextlib.closing(SnapshotTree(repo)) as tree:
            return snapshot_tree(repo, destination, tree)
    except OSError as error:
        raise RunnerError(f"source changed or could not be read during snapshot: {error}; retry") from error


def snapshot_tree(repo, destination, tree):
    head = git(repo, "rev-parse", "HEAD").decode().strip()
    status = git(repo, "status", "--porcelain=v1", "-z")
    if any(line.startswith(b"160000 ") for line in git(repo, "ls-files", "--stage").splitlines()):
        raise RunnerError("submodules are not supported by the disposable snapshot runner")
    names = sorted(set(git(repo, "ls-files", "--cached", "--others", "--exclude-standard", "-z")
                       .decode().rstrip("\0").split("\0")))
    entries = []  # (name, checked descriptor identity, link target or None)
    excluded = []
    missing = []
    for name in names:
        if not name:
            continue
        parts = PurePosixPath(name).parts
        if any(reserved(p) for p in parts):
            excluded.append(name)
            continue
        try:
            info, target = tree.inspect(name)
        except (FileNotFoundError, NotADirectoryError):
            missing.append(name)
            continue  # tracked deletion
        if stat.S_ISLNK(info.st_mode):
            try:
                target.encode()
            except UnicodeEncodeError as error:
                raise RunnerError(f"symlink target is not valid UTF-8: {name}") from error
            entries.append((name, snapshot_stamp(info), target))
        elif stat.S_ISREG(info.st_mode):
            entries.append((name, snapshot_stamp(info), None))
        else:
            raise RunnerError(f"snapshot accepts only regular files and contained symlinks: {name}")
    if len(entries) > 100000:
        raise RunnerError("source snapshot exceeds 512 MiB/100000 files; ignore generated files")
    links = {name: target for name, _, target in entries if target is not None}
    resolved = resolve_links({name for name, _, target in entries if target is None}, links)
    for name, target in links.items():
        # The snapshot model must agree with the working tree's real resolution.
        confirm_link(repo / name, repo.joinpath(*PurePosixPath(resolved[name]).parts),
                     "working-tree symlink")
    digest = hashlib.sha256()
    total = 0
    with tarfile.open(destination / "source.tar", "w") as archive:
        for name, stamp, target in entries:
            if target is None:
                if stamp[2] > MAX_INPUT // 2 - total:
                    raise RunnerError("source snapshot exceeds 512 MiB/100000 files; ignore generated files")
                data = tree.read(name, stamp)
                if stamp != snapshot_stamp(tree.inspect(name)[0]):
                    raise RunnerError(f"source changed during snapshot: {name}; retry when edits settle")
                total += len(data)
                if total > MAX_INPUT // 2:
                    raise RunnerError("source snapshot exceeds 512 MiB/100000 files; ignore generated files")
                digest.update(name.encode() + b"\0" + str(stamp[-1] & 0o777).encode() + b"\0")
                digest.update(hashlib.sha256(data).digest())
                add_bytes(archive, name, data, stamp[-1] & 0o777)
            else:
                # The "symlink" marker cannot collide with a file's decimal mode.
                digest.update(name.encode() + b"\0symlink\0")
                digest.update(hashlib.sha256(target.encode()).digest())
                add_link(archive, name, target)
    # History preserves source identity. It must not contain secrets: excluding
    # .env from the working archive does not redact committed Git objects.
    git(repo, "bundle", "create", str(destination / "head.bundle"), "HEAD")
    # Reopen from the canonical root, rather than trusting the pinned directory
    # still occupies its original name after the Git bundle was written.
    with contextlib.closing(SnapshotTree(repo)) as current:
        if snapshot_stamp(os.fstat(current.fd)) != tree.directories[()]:
            raise RunnerError("source root changed during snapshot; retry")
        current.directories.update(tree.directories)
        for name, stamp, target in entries:
            info, link = current.inspect(name)
            if stamp != snapshot_stamp(info) or target != link:
                raise RunnerError(f"source changed during snapshot: {name}; retry")
        for name in missing:
            try:
                current.inspect(name)
            except (FileNotFoundError, NotADirectoryError):
                continue
            raise RunnerError(f"source inventory changed during snapshot: {name}; retry")
    if git(repo, "rev-parse", "HEAD").decode().strip() != head or git(repo, "status", "--porcelain=v1", "-z") != status:
        raise RunnerError("HEAD or working-tree inventory changed during snapshot; retry")
    return {"head": head, "status": status.decode(errors="replace").replace("\0", "\n"),
            "snapshot_sha256": digest.hexdigest(), "files": len(entries) - len(links),
            "symlinks": len(links), "bytes": total, "excluded": excluded}


def validate_steps(steps):
    if not isinstance(steps, list) or not steps or len(steps) > 50:
        raise RunnerError("steps must be a nonempty JSON array (at most 50 steps)")
    for step in steps:
        if (not isinstance(step, dict) or set(step) != {"name", "kind", "argv", "cwd"}
                or not isinstance(step["name"], str) or not re.fullmatch(r"[a-zA-Z0-9_-]{1,64}", step["name"])
                or step["kind"] not in ("build", "suite") or step["cwd"] not in ("source", "build")
                or not isinstance(step["argv"], list) or not step["argv"]
                or any(not isinstance(a, str) or not a or "\0" in a for a in step["argv"])):
            raise RunnerError("each step needs a safe name, build/suite kind, argv array and source/build cwd")
    if len({step["name"] for step in steps}) != len(steps):
        raise RunnerError("step names must be unique")
    return steps


def default_steps(request, source=None):
    # Named Ubuntu profiles cap workers for 13 GiB; legacy/default requests
    # retain the Mini's half-CPU build policy. Explicit counts still win.
    cpus = os.cpu_count() or 1
    jobs = request.get("jobs") or max(1, cpus // 2)
    test_jobs = request.get("test_jobs") or cpus
    configure = ["cmake", "-S", "{source}", "-B", "{build}", "-G", "Ninja",
                 "-DCMAKE_BUILD_TYPE=" + request["build_type"], "-DBUILD_TESTING=ON"]
    llvm = llvm_directory(source)
    if llvm:
        configure.append("-DLLVM_DIR=" + llvm)
    for language, key in (("C", "cc"), ("CXX", "cxx")):
        if request.get(key) and not os.environ.get("CC" if key == "cc" else "CXX"):
            configure.append(f"-DCMAKE_{language}_COMPILER={request[key]}")
    configure.extend(request["cmake_args"])
    build = ["cmake", "--build", "{build}", "--parallel", str(jobs)]
    if request["targets"]:
        build.extend(["--target", *request["targets"]])
    steps = [{"name": "configure", "kind": "build", "argv": configure, "cwd": "source"},
             {"name": "build", "kind": "build", "argv": build, "cwd": "source"}]
    if request["full_suite"] or request["ctest_regex"]:
        test = ["ctest", "--test-dir", "{build}", "--output-on-failure", "--no-tests=error",
                "--parallel", str(test_jobs), "--test-load", str(cpus)]
        if request["ctest_regex"]:
            test.extend(["-R", request["ctest_regex"]])
        steps.append({"name": "ctest", "kind": "suite", "argv": test, "cwd": "source"})
    return steps


def collect_results(run, request, state):
    results = run / "results"
    results.mkdir(exist_ok=True)
    write_json(results / "request.json", request)
    write_json(results / "report.json", state)
    remaining = MAX_RESULTS
    truncated = []
    sources = [(p, "logs/" + p.name) for p in sorted((run / "logs").glob("*.log"))]
    if (run / "worker.log").is_file():
        sources.append((run / "worker.log", "logs/worker.log"))
    sources += [(p, "Testing/" + str(p.relative_to(run / "build" / "Testing")))
                for p in sorted((run / "build" / "Testing").rglob("*"))
                if p.is_file() and not p.is_symlink()]
    for source, name in sources:
        target = results / name
        target.parent.mkdir(parents=True, exist_ok=True)
        size = source.stat().st_size
        # Keep the tail of verbose logs (where failures normally appear).
        count = min(size, remaining, 8 * 1024 * 1024)
        with source.open("rb") as stream:
            stream.seek(size - count)
            target.write_bytes(stream.read(count))
        remaining -= count
        if count < size:
            truncated.append(name)
    write_json(results / "truncation.json", {"tail_only": truncated, "limit_bytes": MAX_RESULTS})
    with tarfile.open(run / "results.tar.gz", "w:gz") as archive:
        for path in sorted(results.rglob("*")):
            if path.is_file():
                archive.add(path, arcname=str(path.relative_to(results)), recursive=False)


def cleanup_heavy(run):
    for name in ("source", "build", "input", "logs", "results"):
        path = run / name
        no_symlink(path)
        if path.exists():
            shutil.rmtree(path)
    (run / "upload.tar").unlink(missing_ok=True)


def publish_report(run, state):
    saved = []
    if not state.get("result_error"):
        try:
            with tarfile.open(run / "results.tar.gz", "r:gz") as archive:
                for member in safe_members(archive, MAX_RESULTS + 2 * 1024 * 1024):
                    if member.name != "report.json":
                        saved.append((member, archive.extractfile(member).read()))
        except (OSError, tarfile.TarError, RunnerError) as error:
            state.update(state="failed", exit_code=1, result_error=str(error))
    temporary = run / "results.tmp"
    with tarfile.open(temporary, "w:gz") as archive:
        for member, data in saved:
            add_bytes(archive, member.name, data, member.mode)
        add_bytes(archive, "report.json", json.dumps(state, indent=2).encode())
    temporary.replace(run / "results.tar.gz")
    write_json(run / "state.json", state)


class Cancelled(RunnerError):
    pass


def stop_child(process):
    if process is None:
        return
    # The process can exit while one of its children still holds the group.
    try:
        os.killpg(process.pid, signal.SIGTERM)
    except ProcessLookupError:
        pass
    try:
        process.wait(timeout=10)
    except subprocess.TimeoutExpired:
        pass
    try:
        os.killpg(process.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    process.wait()


def worker(root_value, run_id):
    from build_window import Window
    root = root_directory(root_value)
    run = run_directory(root, run_id)
    request = read_json(run / "input" / "request.json")
    started = time.time()
    state = {"id": run_id, "runner": request.get("runner"), "state": "running", "pid": os.getpid(), "child_pid": None, "created": started,
             "started": started, "steps": [], "source": request["source"], "exit_code": 1}
    process = None
    previous = {}
    spawning = False
    pending_interrupt = None

    def abort(error):
        nonlocal pending_interrupt
        if spawning:
            pending_interrupt = error
        else:
            raise error

    def spawn(command, **options):
        nonlocal process, spawning
        # A Python signal can fire after fork but before Popen returns. Defer
        # raising until the new process and its group are tracked for cleanup.
        spawning = True
        try:
            process = subprocess.Popen(command, start_new_session=True, **options)
            state["child_pid"] = process.pid
            write_json(run / "state.json", state)
        finally:
            spawning = False
        if pending_interrupt is not None:
            raise pending_interrupt

    def interrupt(_signum, _frame):
        abort(Cancelled("worker interrupted"))

    for number in (signal.SIGINT, signal.SIGTERM):
        previous[number] = signal.signal(number, interrupt)
    # A timer also interrupts a wait for the shared window, not only commands.
    def tick(_signum, _frame):
        if (run / "cancel").exists():
            abort(Cancelled("cancel requested"))
        if time.time() - started >= request["timeout"]:
            abort(TimeoutError("run deadline reached (including window wait)"))

    previous[signal.SIGALRM] = signal.signal(signal.SIGALRM, tick)
    signal.setitimer(signal.ITIMER_REAL, 0.25, 0.25)
    write_json(run / "state.json", state)
    try:
        if request.get("required_platform") and request["required_platform"] != platform.system():
            raise RunnerError(f"run requires {request['required_platform']}, host is {platform.system()}")
        source = run / "source"
        build = run / "build"
        source.mkdir()
        build.mkdir()
        (run / "logs").mkdir()
        with (run / "logs" / "prepare.log").open("w") as log:
            for command in (["git", "init", "--template=", str(source)],
                            ["git", "-C", str(source), "fetch", str(run / "input" / "head.bundle"), "HEAD"],
                            ["git", "-C", str(source), "update-ref", "HEAD", request["source"]["head"]],
                            ["git", "-C", str(source), "read-tree", "HEAD"]):
                spawn(command, stdout=log, stderr=log)
                if process.wait() != 0:
                    raise RunnerError("could not prepare snapshot repository; see prepare.log")
                process = None
        extract(run / "input" / "source.tar", source, MAX_INPUT // 2, links=True)
        steps = validate_steps(request["steps"] or default_steps(request, source))
        slots = window_slots()
        window_root = root_directory(request.get("window_root", str(root)), create=True)
        window = Window(window_root / "window", slots=slots, poll=1)
        prefix = "/opt/homebrew/bin:/usr/local/bin:" if platform.system() == "Darwin" else ""
        environment = dict(os.environ, PATH=prefix + os.environ.get("PATH", "/usr/bin:/bin"),
                           GTI_BUILD_WINDOW_DIR=str(window_root / "window"),
                           GTI_BUILD_WINDOW_BUILD_SLOTS=str(slots["build"]), GTI_BUILD_WINDOW_SUITE_SLOTS=str(slots["suite"]))
        for step in steps:
            agent_storage.require_available(root)
            argv = [a.replace("{source}", str(source)).replace("{build}", str(build)) for a in step["argv"]]
            state["phase"] = step["name"]
            state["child_pid"] = None
            write_json(run / "state.json", state)
            step_start = time.time()
            with (run / "logs" / (step["name"] + ".log")).open("w") as log:
                print(shlex.join(argv), file=log, flush=True)
                with window.acquire(step["kind"], argv, run_id=run_id):
                    try:
                        spawn(argv, cwd=run / step["cwd"], env=environment, stdout=log, stderr=log)
                        code = process.wait()
                    finally:
                        # Keep the slot until the command's entire process group
                        # stops, including cancellation/timeout paths.
                        signal.setitimer(signal.ITIMER_REAL, 0)
                        stop_child(process)
                        process = None
                        signal.setitimer(signal.ITIMER_REAL, 0.25, 0.25)
            state["steps"].append({"name": step["name"], "argv": argv, "exit_code": code,
                                   "seconds": time.time() - step_start})
            if code:
                state.update(state="failed", exit_code=code if code > 0 else 128 - code)
                break
            if request["steps"] is None and step["name"] == "configure":
                cache = (build / "CMakeCache.txt").read_text()
                if not re.search(r"^CMAKE_BUILD_TYPE:STRING=(Release|RelWithDebInfo|MinSizeRel)$", cache, re.MULTILINE):
                    raise RunnerError("configured compiler is not optimized; refusing build/test evidence")
        else:
            state.update(state="passed", exit_code=0)
    except Cancelled as error:
        state.update(state="cancelled", exit_code=130, error=str(error))
    except TimeoutError as error:
        state.update(state="timed-out", exit_code=124, error=str(error))
    except Exception as error:
        state.update(state="failed", exit_code=1, error=str(error))
    finally:
        signal.setitimer(signal.ITIMER_REAL, 0)
        # A second cancellation must not interrupt cleanup or strand a child.
        for number in previous:
            signal.signal(number, signal.SIG_IGN)
        stop_child(process)
        state.update(pid=None, child_pid=None, finished=time.time(), phase="cleanup")
        if (run / "source" / ".git").is_dir():
            try:
                state["final_source"] = {
                    "head": git(run / "source", "rev-parse", "HEAD").decode().strip(),
                    "status": git(run / "source", "status", "--porcelain=v1", "-z")
                        .decode(errors="replace").replace("\0", "\n")}
            except (agent_storage.StorageError, RunnerError, OSError) as error:
                state["source_identity_error"] = str(error)
                if state["state"] == "passed":
                    state.update(state="failed", exit_code=1)
        try:
            agent_storage.require_available(root)
            collect_results(run, request, state)
        except Exception as error:
            state.update(state="failed", exit_code=1, result_error=str(error))
        try:
            agent_storage.require_available(root)
            cleanup_heavy(run)
        except Exception as error:
            state.update(state="failed", exit_code=1, cleanup_error=str(error))
        state["phase"] = "finished"
        # Publish the final report after cleanup, even if packaging/cleanup
        # failed. A small fallback bundle keeps that diagnostic retrievable.
        try:
            publish_report(run, state)
        except BaseException:
            write_json(run / "state.json", state)
            raise
        # publish_report already published terminal state. Do not write again:
        # a client may have observed completion and removed the run directory.
        for number, handler in previous.items():
            signal.signal(number, handler)
    return state["exit_code"]


def prune(root):
    from build_window import Window
    # Status calls from independent agents can discover the same crashed run.
    # Reuse the existing semaphore rather than invent another stale-lock rule.
    with Window(root / "maintenance", slots={"suite": 1}, poll=0.1).acquire("suite", ["remote-runner", "prune"]):
        return prune_locked(root)


def prune_locked(root):
    removed = []
    for candidate in sorted((root / "runs").iterdir()):
        if not RUN_ID.fullmatch(candidate.name):
            continue
        try:
            run = run_directory(root, candidate.name)
            state = read_json(run / "state.json")
            if active(state):
                continue
            age = time.time() - state.get("finished", state.get("created", state.get("started", time.time())))
            if state["state"] not in TERMINAL:
                # Reclaim heavy files after an interrupted worker/reboot. Keep
                # any existing logs for retrieval before the retention deadline.
                if age < 60:
                    continue  # worker launch/upload grace
                request_path = run / "input" / "request.json"
                request = read_json(request_path) if request_path.exists() else {"source": {}, "interrupted_upload": True}
                state.update(state="interrupted", exit_code=1, finished=time.time(), pid=None, child_pid=None)
                collect_results(run, request, state)
                cleanup_heavy(run)
                publish_report(run, state)
            if age >= RETENTION:
                shutil.rmtree(run)
                removed.append(candidate.name)
        except (OSError, ValueError, RunnerError):
            continue  # unknown/unmarked directories are never swept
    return removed


def remote_action(action, root_value, run_id=None, window_value=None):
    run_id = run_id or None
    if action == "select-root":
        return {"root": agent_storage.runner_root(root_value)}
    root = root_directory(root_value, create=True)
    removed = prune(root)
    if action == "status":
        from build_window import Window
        runs = ([run_directory(root, run_id)] if run_id else sorted((root / "runs").glob("run-*")))
        states = []
        for path in runs:
            states.append(read_json(run_directory(root, path.name) / "state.json"))
        return {"root": str(root), "platform": platform.system(), "machine": platform.machine(),
                "cpus": os.cpu_count(), "slots": window_slots(), "runs": states,
                "window": Window(root_directory(window_value or root_value, create=True) / "window").status(), "pruned": removed}
    if action == "clean" and not run_id:
        return {"pruned": removed}  # bounded garbage collection, not purge-all
    if action == "submit":
        valid_id(run_id)
        run = root / "runs" / run_id
        run.mkdir(mode=0o700)
        write_json(run / "owner.json", {"schema": SCHEMA, "id": run_id})
        write_json(run / "state.json", {"id": run_id, "state": "uploading", "created": time.time(),
                                        "pid": os.getpid(), "child_pid": None})
        try:
            with (run / "upload.tar").open("wb") as target:
                total = 0
                while True:
                    block = sys.stdin.buffer.read(1024 * 1024)
                    if not block:
                        break
                    total += len(block)
                    if total > MAX_INPUT:
                        raise RunnerError("upload exceeds 1 GiB runner limit")
                    target.write(block)
            incoming = run / "input"
            incoming.mkdir()
            extract(run / "upload.tar", incoming, MAX_INPUT)
            required = {"head.bundle", "source.tar", "request.json", "remote_runner.py", "build_window.py", "agent_storage.py"}
            if {p.name for p in incoming.iterdir()} != required:
                raise RunnerError("upload has unexpected/missing entries")
            request = read_json(incoming / "request.json")
            if request["steps"]:
                validate_steps(request["steps"])
            if not 1 <= request["timeout"] <= 24 * 60 * 60:
                raise RunnerError("timeout must be between 1 second and 24 hours")
            # Retain worker + window code outside heavy input for status/fetch
            # after execution. Detached worker survives a client disconnect.
            for name in ("remote_runner.py", "build_window.py", "agent_storage.py"):
                shutil.copyfile(incoming / name, run / name)
            with (run / "worker.log").open("ab") as log:
                process = subprocess.Popen([sys.executable, str(run / "remote_runner.py"), "_worker",
                                            str(root), run_id], stdin=subprocess.DEVNULL,
                                           stdout=log, stderr=log, start_new_session=True, close_fds=True)
            return {"id": run_id, "pid": process.pid, "root": str(root)}
        except BaseException:
            shutil.rmtree(run)
            raise
    run = run_directory(root, run_id)
    state = read_json(run / "state.json")
    if action == "cancel":
        if state["state"] not in TERMINAL:
            (run / "cancel").touch()
        return state
    if action in ("fetch", "remove"):
        if active(state) or state["state"] not in TERMINAL:
            raise RunnerError("run is still active; cancel it and wait for cleanup first")
        if action == "fetch":
            with (run / "results.tar.gz").open("rb") as stream:
                shutil.copyfileobj(stream, sys.stdout.buffer)
            return None
        if state.get("cleanup_error"):
            raise RunnerError("cleanup failed; inspect the remote directory instead of deleting it blindly")
        shutil.rmtree(run)
        return {"removed": run_id}
    raise RunnerError(f"unknown remote action: {action}")


def source_code():
    return globals().get("RUNNER_SOURCE") or Path(__file__).read_text()


def connection(config, action, run_id=None, input_path=None, output_path=None):
    script = base64.b64encode(source_code().encode()).decode()
    window = base64.b64encode((Path(__file__).parent / "build_window.py").read_bytes()).decode()
    storage = base64.b64encode((Path(__file__).parent / "agent_storage.py").read_bytes()).decode()
    # The status bootstrap reuses the authoritative Window implementation too.
    bootstrap = ("import base64,sys,types; "
                 f"a=types.ModuleType('agent_storage');exec(base64.b64decode('{storage}'),a.__dict__);"
                 "sys.modules['agent_storage']=a;"
                 f"w=types.ModuleType('build_window');exec(base64.b64decode('{window}'),w.__dict__);"
                 "sys.modules['build_window']=w;"
                 f"s=base64.b64decode('{script}').decode();"
                 "exec(compile(s,'<remote_runner>','exec'),{'__name__':'__main__','RUNNER_SOURCE':s})")
    remote = shlex.join([config["python"], "-u", "-c", bootstrap, "_remote", action, config["root"], run_id or "", config.get("window_root", config["root"])])
    options = ["-o", "BatchMode=yes", "-o", "ConnectTimeout=10", "-o", "ServerAliveInterval=15",
               "-o", "ServerAliveCountMax=3"]
    if config.get("transport") == "gcloud-iap":
        command = ["gcloud", "--quiet", "--account=" + config["gcp_account"], "compute", "ssh", config["host"],
                   "--project=" + config["gcp_project"], "--zone=" + config["gcp_zone"],
                   "--tunnel-through-iap", "--strict-host-key-checking=yes", "--ssh-key-expire-after=10m",
                   "--ssh-flag=-oUserKnownHostsFile=" + config["known_hosts"],
                   *["--ssh-flag=" + option for option in ("-oBatchMode=yes", "-oForwardAgent=no", "-oClearAllForwardings=yes", "-oConnectTimeout=10",
                                                          "-oServerAliveInterval=15", "-oServerAliveCountMax=3")],
                   "--command=" + remote]
    elif config.get("transport", "ssh") == "tailscale":
        # Tailscale validates the node's advertised SSH host key; never use
        # StrictHostKeyChecking=no or silently fall back to unverified SSH.
        command = ["tailscale", "ssh", config["host"], *options, remote]
    else:
        command = ["ssh", *options, "--", config["host"], remote]
    with (open(input_path, "rb") if input_path else open(os.devnull, "rb")) as incoming:
        if output_path:
            with open(output_path, "wb") as outgoing:
                result = subprocess.run(command, stdin=incoming, stdout=outgoing)
        else:
            result = subprocess.run(command, stdin=incoming, stdout=subprocess.PIPE)
    if result.returncode:
        raise RunnerError(f"SSH runner action {action} failed ({result.returncode}); run {run_id or '(none)'}. "
                          "Reconnect and use status/fetch; remote cleanup continues independently.")
    return None if output_path else json.loads(result.stdout)


def fetch(config, run_id, destination):
    destination = Path(destination)
    if destination.exists():
        raise RunnerError(f"results destination already exists: {destination}")
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="gti-runner-fetch-", dir=destination.parent) as temporary:
        temporary = Path(temporary)
        connection(config, "fetch", run_id, output_path=temporary / "results.tar.gz")
        output = temporary / "results"
        output.mkdir()
        extract(temporary / "results.tar.gz", output, MAX_RESULTS + 2 * 1024 * 1024)
        report = read_json(output / "report.json")
        if report["id"] != run_id or report["state"] not in TERMINAL:
            raise RunnerError("result identity/state mismatch")
        output.rename(destination)
    # Never discard remote evidence until local extraction/validation succeeds.
    connection(config, "remove", run_id)
    return report


def parser():
    result = argparse.ArgumentParser(description=__doc__)
    result.add_argument("--repo", default=".", help="source worktree (default: current directory)")
    result.add_argument("--runner", help="named host: mini, ubuntu-6, ubuntu-8 (or a configured name)")
    result.add_argument("--spot-policy", type=Path, help="owner-reviewed cloud policy for --runner gcp-spot")
    result.add_argument("--host", help="SSH alias or user@host; saved by configure")
    result.add_argument("--root", help="absolute remote directory ending in gti-remote-runner")
    result.add_argument("--python", help="remote Python 3.9+ executable")
    result.add_argument("--transport", choices=["ssh", "tailscale"], help="authenticated SSH client")
    result.add_argument("--cc", help="remote default C compiler; saved by configure")
    result.add_argument("--cxx", help="remote default C++ compiler; saved by configure")
    commands = result.add_subparsers(dest="command", required=True)
    configure = commands.add_parser("configure", help="validate/save a named connection in the Git common directory")
    configure.add_argument("--default", action="store_true", help="also select this runner as the shared default")
    commands.add_parser("hosts", help="list configured/preset hosts without connecting")
    run = commands.add_parser("run", help="snapshot this worktree, build/test remotely and fetch results")
    run.add_argument("--target", action="append", default=[], help="CMake target; repeatable, default all")
    run.add_argument("--ctest-regex", help="CTest -R expression (no matching tests is an error)")
    run.add_argument("--full-suite", action="store_true")
    run.add_argument("--jobs", type=int)
    run.add_argument("--test-jobs", type=int)
    run.add_argument("--build-type", choices=["Release", "RelWithDebInfo", "MinSizeRel"], default="Release")
    run.add_argument("--cmake-arg", action="append", default=[], help="use --cmake-arg=-DNAME=value")
    run.add_argument("--steps-file", help="instead of CMake, execute an exact-argv JSON step plan")
    run.add_argument("--timeout", type=int, help="seconds, including window waits; default 3h, or the Spot policy limit")
    run.add_argument("--detach", action="store_true", help="return run ID immediately; status/fetch later")
    run.add_argument("--results", help="local results directory; default under Git common directory")
    run.add_argument("--platform", choices=["Darwin", "Linux"], help="require this remote OS before running steps")
    status = commands.add_parser("status", help="show runs and the selected host's shared build window")
    status.add_argument("run_id", nargs="?")
    status.add_argument("--all", action="store_true", help="inspect every named host, reporting connection failures")
    get = commands.add_parser("fetch", help="retrieve finished results and delete the remote run")
    get.add_argument("run_id")
    get.add_argument("--results")
    cancel = commands.add_parser("cancel", help="request cancellation; worker cleans up before finishing")
    cancel.add_argument("run_id")
    clean = commands.add_parser("clean", help="prune stale runs, or remove one finished run without fetching")
    clean.add_argument("run_id", nargs="?")
    return result


def new_run_connection(config):
    """Resolve storage on the execution host once, before recording the run."""
    selected = dict(config)
    if config.get("prefer_external_storage"):
        selected["root"] = connection(config, "select-root")["root"]
        selected["window_root"] = config.get("window_root", config["root"])
    return validate_connection(selected)


def runner_status(config):
    """Show both fallback and preferred roots; recorded run IDs stay pinned."""
    original = connection(config, "status")
    selected = new_run_connection(config)
    original["roots"] = [config["root"]]
    if selected["root"] != config["root"]:
        preferred = connection(selected, "status")
        original["roots"].append(selected["root"])
        original["runs"].extend(preferred["runs"])
        original["pruned"].extend(preferred["pruned"])
    return original


def execute_run(args, local, name, config, run_id=None, before_submit=None):
    """One executor for fixed hosts and owner-provisioned ephemeral hosts."""
    if args.full_suite and args.ctest_regex:
        raise RunnerError("choose --full-suite or --ctest-regex, not both")
    if any(v is not None and v < 1 for v in (args.jobs, args.test_jobs)) or not 1 <= args.timeout <= 86400:
        raise RunnerError("job counts must be positive; timeout must be 1..86400 seconds")
    if any("CMAKE_BUILD_TYPE" in argument or "CMAKE_CONFIGURATION_TYPES" in argument for argument in args.cmake_arg):
        raise RunnerError("choose the optimized configuration with --build-type, not --cmake-arg")
    if args.platform and config.get("platform") and args.platform != config["platform"]:
        raise RunnerError(f"run requires {args.platform}, selected runner {name} is {config['platform']}")
    run_id = valid_id(run_id) if run_id else "run-" + uuid.uuid4().hex
    steps = validate_steps(read_json(args.steps_file)) if args.steps_file else None
    with tempfile.TemporaryDirectory(prefix="gti-runner-snapshot-", dir=agent_storage.scratch_directory()) as temporary:
        temporary = Path(temporary)
        identity = snapshot(args.repo, temporary)
        request = {"schema": SCHEMA, "id": run_id, "source": identity, "steps": steps,
                   "targets": args.target, "ctest_regex": args.ctest_regex, "full_suite": args.full_suite,
                   "runner": {"name": name, "host": config["host"]},
                   "window_root": config.get("window_root", config["root"]),
                   "required_platform": args.platform or config.get("platform"),
                   "cc": config.get("cc"), "cxx": config.get("cxx"),
                   "jobs": args.jobs or config.get("jobs"), "test_jobs": args.test_jobs or config.get("test_jobs"), "build_type": args.build_type,
                   "cmake_args": args.cmake_arg, "timeout": args.timeout}
        write_json(temporary / "request.json", request)
        packet = temporary / "upload.tar"
        with tarfile.open(packet, "w") as archive:
            for filename in ("head.bundle", "source.tar", "request.json"):
                archive.add(temporary / filename, arcname=filename, recursive=False)
            add_bytes(archive, "remote_runner.py", source_code().encode())
            add_bytes(archive, "agent_storage.py", (Path(__file__).parent / "agent_storage.py").read_bytes())
            add_bytes(archive, "build_window.py", (Path(__file__).parent / "build_window.py").read_bytes())
        if before_submit is not None:
            before_submit()
        config = new_run_connection(config)
        record_connection(local, run_id, name, config)
        print(f"Submitting {run_id} to {name} ({config['host']}): {identity['head']} / snapshot {identity['snapshot_sha256']}", flush=True)
        connection(config, "submit", run_id, input_path=packet)
    print(f"Run ID: {run_id}", flush=True)
    if args.detach:
        return 0
    last = None
    try:
        while True:
            state = connection(config, "status", run_id)["runs"][0]
            progress = (state["state"], state.get("phase"))
            if progress != last:
                print(f"{run_id}: {progress[0]} / {progress[1] or 'preparing'}", flush=True)
                last = progress
            if state["state"] in TERMINAL:
                break
            time.sleep(5)
    except KeyboardInterrupt:
        connection(config, "cancel", run_id)
        print(f"Cancellation requested. Use status/fetch {run_id} for cleanup and logs.", file=sys.stderr)
        return 130
    report = fetch(config, run_id, args.results or local / "results" / run_id)
    print(f"Results: {args.results or local / 'results' / run_id}; remote run removed", flush=True)
    return report["exit_code"]


def main(argv=None):
    arguments = list(sys.argv[1:] if argv is None else argv)
    if arguments and arguments[0] == "_worker":
        return worker(*arguments[1:])
    if arguments and arguments[0] == "_remote":
        response = remote_action(*arguments[1:])
        if response is not None:
            print(json.dumps(response, sort_keys=True), flush=True)
        return 0
    args = parser().parse_args(arguments)
    if args.runner == "gcp-spot" or (not args.runner and os.environ.get("GTI_REMOTE_RUNNER") == "gcp-spot"):
        from gcp_spot_runner import dispatch
        return dispatch(args, sys.modules[__name__])
    if args.spot_policy:
        raise RunnerError("--spot-policy requires --runner gcp-spot")
    if args.command == "run" and args.timeout is None:
        args.timeout = 3 * 60 * 60
    local = local_directory(args.repo)
    path = local / "config.json"
    settings = load_settings(path)
    if args.command == "hosts":
        print(json.dumps(settings, indent=2))
        return 0
    if args.command == "status" and args.all:
        if args.run_id or any((args.runner, args.host, args.root, args.python, args.transport, args.cc, args.cxx)):
            raise RunnerError("status --all cannot be combined with a run ID or connection overrides")
        states = {}
        for name, config in settings["hosts"].items():
            try:
                observed = runner_status(validate_connection(config))
                states[name] = {key: observed.get(key) for key in
                                ("root", "platform", "machine", "cpus", "slots", "window", "roots")}
                states[name]["active_runs"] = [
                    {key: run.get(key) for key in ("id", "state", "phase")}
                    for run in observed.get("runs", []) if run["state"] not in TERMINAL]
                states[name]["retained_results"] = sum(
                    run["state"] in TERMINAL for run in observed.get("runs", []))
            except (agent_storage.StorageError, RunnerError, OSError, ValueError) as error:
                states[name] = {"error": str(error)}
        print(json.dumps(states, indent=2))
        return int(any("error" in state for state in states.values()))
    run_id = valid_id(args.run_id) if getattr(args, "run_id", None) else None
    name, config = select_connection(args, settings, local, run_id)
    if name == "gcp-spot":
        raise RunnerError("Spot leases are ephemeral: use --runner gcp-spot status/clean; successful foreground results are already local")
    if args.command == "configure":
        observed = connection(config, "status")  # validate connection and owned root before saving
        if config.get("platform") and observed.get("platform") != config["platform"]:
            raise RunnerError("runner platform differs from preset; use a matching named host")
        if observed.get("platform") in ("Darwin", "Linux"):
            config["platform"] = observed["platform"]
        save_connection(path, name, config, args.default)
        print(f"Saved {name} at {path}; remote window: {config['root']}/window")
        return 0
    if args.command == "run":
        return execute_run(args, local, name, config)
    if args.command == "fetch":
        destination = args.results or local / "results" / run_id
        report = fetch(config, run_id, destination)
        print(f"Results: {destination}; remote run removed")
        return report["exit_code"]
    if args.command == "status" and not run_id:
        print(json.dumps(runner_status(config), indent=2))
        return 0
    print(json.dumps(connection(config, "remove" if args.command == "clean" and run_id else args.command, run_id), indent=2))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (agent_storage.StorageError, RunnerError, OSError, ValueError) as error:
        print(f"remote-runner: {error}", file=sys.stderr)
        sys.exit(1)
