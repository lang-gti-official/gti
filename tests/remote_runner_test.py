#!/usr/bin/env python3
"""Disposable real Git/process tests for the SSH runner (no network required)."""
import importlib.util
import contextlib
import io
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tarfile
import tempfile
import time
import unittest
from unittest import mock

REPO = Path(__file__).resolve().parents[1]
SCRIPT = REPO / "scripts/remote_runner.py"
sys.path.insert(0, str(SCRIPT.parent))
spec = importlib.util.spec_from_file_location("remote_runner", SCRIPT)
runner = importlib.util.module_from_spec(spec)
spec.loader.exec_module(runner)
from build_window import Window


class RemoteRunner(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="gti-remote-runner-test-")
        self.directory = Path(self.temporary.name).resolve()
        self.root = runner.root_directory(str(self.directory / "gti-remote-runner"), create=True)
        self.repo = self.directory / "repo"
        self.repo.mkdir()
        runner.git(self.repo, "init", "--template=")
        runner.git(self.repo, "config", "user.name", "Runner Test")
        runner.git(self.repo, "config", "user.email", "runner@example.invalid")
        (self.repo / ".gitignore").write_text("ignored/\n.env*\n")
        (self.repo / "tracked.txt").write_text("original\n")
        (self.repo / "deleted.txt").write_text("delete me\n")
        runner.git(self.repo, "add", ".")
        runner.git(self.repo, "commit", "-m", "fixture")
        self.ids = []

    def tearDown(self):
        # Tests must not leave detached workers behind even on assertion failure.
        for run_id in self.ids:
            run = self.root / "runs" / run_id
            if run.exists() and (run / "state.json").exists():
                state = runner.read_json(run / "state.json")
                if state["state"] not in runner.TERMINAL:
                    (run / "cancel").touch()
                    try:
                        self.wait(run_id)
                    except AssertionError:
                        pass
        self.temporary.cleanup()

    def packet(self, steps, timeout=30):
        directory = self.directory / ("packet-" + str(len(self.ids)))
        directory.mkdir()
        identity = runner.snapshot(self.repo, directory)
        run_id = "run-" + __import__("uuid").uuid4().hex
        self.ids.append(run_id)
        request = {"schema": runner.SCHEMA, "id": run_id, "source": identity,
                   "steps": steps, "timeout": timeout}
        runner.write_json(directory / "request.json", request)
        packet = directory / "upload.tar"
        with tarfile.open(packet, "w") as archive:
            for name in ("head.bundle", "source.tar", "request.json"):
                archive.add(directory / name, arcname=name, recursive=False)
            runner.add_bytes(archive, "remote_runner.py", SCRIPT.read_bytes())
            runner.add_bytes(archive, "agent_storage.py", (SCRIPT.parent / "agent_storage.py").read_bytes())
            runner.add_bytes(archive, "build_window.py", (SCRIPT.parent / "build_window.py").read_bytes())
        return run_id, packet

    def submit(self, code="print('result')", kind="suite", timeout=30):
        steps = [{"name": "fixture", "kind": kind, "cwd": "source",
                  "argv": [sys.executable, "-u", "-c", code]}]
        run_id, packet = self.packet(steps, timeout)
        with packet.open("rb") as incoming:
            result = subprocess.run([sys.executable, str(SCRIPT), "_remote", "submit", str(self.root), run_id],
                                    stdin=incoming, capture_output=True, timeout=15)
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(json.loads(result.stdout)["id"], run_id)
        return run_id

    def wait(self, run_id, terminal=True):
        deadline = time.monotonic() + 15
        run = self.root / "runs" / run_id
        while time.monotonic() < deadline:
            state = runner.read_json(run / "state.json")
            if (state["state"] in runner.TERMINAL if terminal else state.get("phase") == "fixture"):
                return state
            time.sleep(0.02)
        self.fail(f"worker did not progress: {runner.read_json(run / 'state.json')}")

    def assert_clean(self, run_id):
        run = self.root / "runs" / run_id
        for name in ("source", "build", "input", "logs", "results", "upload.tar"):
            self.assertFalse((run / name).exists(), name)
        self.assertTrue((run / "results.tar.gz").is_file())
        self.assertEqual(Window(self.root / "window").status(), {"build": [], "suite": []})

    def transport(self, config, action, run_id=None, input_path=None, output_path=None):
        if action == "fetch":
            __import__("shutil").copyfile(self.root / "runs" / run_id / "results.tar.gz", output_path)
            return None
        return runner.remote_action(action, str(self.root), run_id)

    def test_snapshot_dirty_deleted_new_ignored_and_identity(self):
        (self.repo / "tracked.txt").write_text("changed\n")
        (self.repo / "deleted.txt").unlink()
        (self.repo / "new.txt").write_text("new\n")
        (self.repo / "ignored").mkdir()
        (self.repo / "ignored" / "large").write_text("not sent")
        (self.repo / ".env").write_text("not sent either")
        directory = self.directory / "snapshot"
        directory.mkdir()
        identity = runner.snapshot(self.repo, directory)
        with tarfile.open(directory / "source.tar") as archive:
            self.assertEqual(archive.getnames(), [".gitignore", "new.txt", "tracked.txt"])
            self.assertEqual(archive.extractfile("tracked.txt").read(), b"changed\n")
        self.assertEqual(identity["head"], runner.git(self.repo, "rev-parse", "HEAD").decode().strip())
        other = self.directory / "snapshot-other"
        other.mkdir()
        self.assertEqual(identity, runner.snapshot(self.repo, other))
        self.assertIn(" D deleted.txt", identity["status"])

    def test_reject_source_symlink_and_archive_traversal_links_duplicates(self):
        (self.repo / "bad-link").symlink_to(self.directory / "outside")
        directory = self.directory / "snapshot"
        directory.mkdir()
        with self.assertRaises(runner.RunnerError):
            runner.snapshot(self.repo, directory)
        for name, kind in (("../outside", tarfile.REGTYPE), ("/absolute", tarfile.REGTYPE),
                           ("symlink", tarfile.SYMTYPE), ("hardlink", tarfile.LNKTYPE)):
            with tarfile.open(directory / "bad.tar", "w") as archive:
                info = tarfile.TarInfo(name)
                info.type = kind
                archive.addfile(info)
            with self.assertRaises(runner.RunnerError):
                runner.extract(directory / "bad.tar", directory / "out", 100)
        with tarfile.open(directory / "bad.tar", "w") as archive:
            runner.add_bytes(archive, "twice", b"a")
            runner.add_bytes(archive, "twice", b"b")
        with self.assertRaises(runner.RunnerError):
            runner.extract(directory / "bad.tar", directory / "out", 100)

    def snapshot_of(self):
        directory = self.directory / ("snapshot-" + __import__("uuid").uuid4().hex)
        directory.mkdir()
        return runner.snapshot(self.repo, directory), directory

    def forge(self, rows):
        """A source archive from (name, link target or None for a file) rows."""
        path = self.directory / ("forged-" + __import__("uuid").uuid4().hex + ".tar")
        with tarfile.open(path, "w") as archive:
            for name, target in rows:
                if target is None:
                    runner.add_bytes(archive, name, b"data\n")
                else:
                    runner.add_link(archive, name, target)
        return path

    def test_contained_file_and_directory_symlinks_round_trip_through_worker(self):
        (self.repo / "examples/pkg").mkdir(parents=True)
        (self.repo / "examples/pkg/main.txt").write_text("package\n")
        (self.repo / "tests/proj").mkdir(parents=True)
        (self.repo / "tests/proj/pkg").symlink_to("../../examples/pkg")
        (self.repo / "tests/proj/chain.txt").symlink_to("pkg/main.txt")
        (self.repo / "alias.txt").symlink_to("tracked.txt")
        runner.git(self.repo, "add", ".")
        runner.git(self.repo, "commit", "-m", "contained links")
        identity, directory = self.snapshot_of()
        self.assertEqual((identity["files"], identity["symlinks"], identity["status"]), (4, 3, ""))
        with tarfile.open(directory / "source.tar") as archive:
            links = {m.name: m.linkname for m in archive.getmembers() if m.issym()}
            self.assertTrue(all(m.size == 0 for m in archive.getmembers() if m.issym()))
        # The original relative text is archived; the target is not copied.
        self.assertEqual(links, {"alias.txt": "tracked.txt", "tests/proj/pkg": "../../examples/pkg",
                                 "tests/proj/chain.txt": "pkg/main.txt"})
        # The identity covers each link's target and distinguishes a link from
        # a regular file holding the same text.
        (self.repo / "alias.txt").unlink()
        (self.repo / "alias.txt").symlink_to("examples/pkg/main.txt")
        retargeted = self.snapshot_of()[0]
        (self.repo / "alias.txt").unlink()
        (self.repo / "alias.txt").write_text("tracked.txt")
        as_file = self.snapshot_of()[0]
        (self.repo / "alias.txt").unlink()
        (self.repo / "alias.txt").symlink_to("tracked.txt")
        self.assertEqual(len({identity["snapshot_sha256"], retargeted["snapshot_sha256"],
                              as_file["snapshot_sha256"]}), 3)
        self.assertEqual(self.snapshot_of()[0], identity)
        code = ("import os,subprocess;from pathlib import Path;"
                "assert os.readlink('tests/proj/pkg') == '../../examples/pkg';"
                "assert os.readlink('tests/proj/chain.txt') == 'pkg/main.txt';"
                "assert os.readlink('alias.txt') == 'tracked.txt';"
                "assert Path('tests/proj/pkg/main.txt').read_text() == 'package\\n';"
                "assert Path('tests/proj/chain.txt').read_text() == 'package\\n';"
                "assert Path('alias.txt').read_text() == 'original\\n';"
                "assert subprocess.check_output(['git','status','--porcelain']) == b''")
        run_id = self.submit(code)
        state = self.wait(run_id)
        self.assertEqual(state["exit_code"], 0, state)
        self.assertEqual(state["final_source"]["status"], "")
        self.assert_clean(run_id)

    def test_snapshot_refuses_unsafe_symlinks(self):
        (self.directory / "outside").write_text("outside\n")
        (self.directory / "outside-dir").mkdir()
        (self.directory / "outside-dir/file").write_text("outside\n")
        (self.repo / "ignored").mkdir()
        (self.repo / "ignored/large").write_text("not sent")
        (self.repo / ".env").write_text("not sent either")
        (self.repo / "a/b").mkdir(parents=True)
        (self.repo / "a/b/keep.txt").write_text("keep\n")
        # Contained by itself: a/b/root resolves to the repository root.
        (self.repo / "a/b/root").symlink_to("../..")
        cases = [
            ({"absolute": str(self.repo / "tracked.txt")}, "relative target"),
            ({"up": "../outside"}, "escapes"),
            ({"back-in": "../repo/tracked.txt"}, "escapes"),
            ({"directory": "../outside-dir"}, "escapes"),
            ({"a/b/chained": "root/.."}, "escapes"),
            ({"hop": "a/b/root/../outside"}, "escapes"),
            ({"dangling": "missing.txt"}, "dangling"),
            ({"ignored-target": "ignored/large"}, "dangling"),
            ({"excluded-target": ".env"}, "Git metadata or an excluded"),
            ({"git-target": ".git/config"}, "Git metadata or an excluded"),
            # APFS folds case, so .GIT is the worker's .git directory.
            ({"upper-git-target": ".GIT"}, "Git metadata or an excluded"),
            ({"mixed-git-target": "a/../.Git/config"}, "Git metadata or an excluded"),
            ({"hfs-git-target": ".g\u200cit"}, "Git metadata or an excluded"),
            ({"loop-a": "loop-b", "loop-b": "loop-a"}, "loops"),
            ({"through-file": "tracked.txt/x"}, "regular file"),
        ]
        for links, pattern in cases:
            with self.subTest(links=links):
                for name, target in links.items():
                    (self.repo / name).symlink_to(target)
                try:
                    with self.assertRaisesRegex(runner.RunnerError, pattern):
                        self.snapshot_of()
                finally:
                    for name in links:
                        (self.repo / name).unlink()
        identity = self.snapshot_of()[0]
        self.assertEqual(identity["symlinks"], 1)
        # A chain the host can follow (32 links on macOS) is accepted; one more is not.
        (self.repo / "chain-1").symlink_to("tracked.txt")
        for index in range(2, 33):
            (self.repo / f"chain-{index}").symlink_to(f"chain-{index - 1}")
        self.assertEqual(self.snapshot_of()[0]["symlinks"], 33)
        self.assertEqual((self.repo / "chain-32").read_text(), "original\n")
        (self.repo / "chain-33").symlink_to("chain-32")
        with self.assertRaisesRegex(runner.RunnerError, "more than 32 links"):
            self.snapshot_of()
        for index in range(1, 34):
            (self.repo / f"chain-{index}").unlink()
        # A tracked file reached through a replaced directory symlink is refused,
        # even when that symlink is itself contained.
        (self.repo / "sub").mkdir()
        (self.repo / "sub/file.txt").write_text("tracked\n")
        runner.git(self.repo, "add", "sub")
        runner.git(self.repo, "commit", "-m", "sub")
        (self.repo / "sub").rename(self.repo / "real-sub")
        (self.repo / "sub").symlink_to("real-sub")
        with self.assertRaisesRegex(runner.RunnerError, "beyond a symlink"):
            self.snapshot_of()
        # The working tree must agree with the snapshot model.
        (self.repo / "sub").unlink()
        (self.repo / "real-sub").rename(self.repo / "sub")
        with mock.patch.object(runner, "resolve_links", return_value={"a/b/root": "a"}):
            with self.assertRaisesRegex(runner.RunnerError, "resolves to"):
                self.snapshot_of()

    def test_snapshot_rejects_restored_leaf_symlink_read_race(self):
        # The old pathname read follows this link, then sees the original
        # inode/size/mtime again after restoration and accepts outside bytes.
        leaf, saved = self.repo / "tracked.txt", self.directory / "saved"
        outside = self.directory / "outside"
        outside.write_bytes(b"outside sentinel\n")
        archive_open, read_bytes = tarfile.open, Path.read_bytes
        fired = []

        def begin(*args, **kwargs):
            if Path(args[0]).name == "source.tar" and args[1] == "w":
                leaf.rename(saved)
                leaf.symlink_to(outside)
                fired.append(True)
            return archive_open(*args, **kwargs)

        def restore_after_read(path):
            try:
                return read_bytes(path)
            finally:
                if path == leaf and saved.exists():
                    leaf.unlink()
                    saved.rename(leaf)

        try:
            with mock.patch.object(runner.tarfile, "open", side_effect=begin), \
                    mock.patch.object(Path, "read_bytes", restore_after_read):
                with self.assertRaises(runner.RunnerError):
                    self.snapshot_of()
            self.assertEqual(fired, [True])
        finally:
            if saved.exists():
                leaf.unlink()
                saved.rename(leaf)

    def test_snapshot_unchanged_archive_modes_and_empty_files(self):
        (self.repo / "tracked.txt").chmod(0o755)
        (self.repo / "empty").write_bytes(b"")
        identity, first = self.snapshot_of()
        repeated, second = self.snapshot_of()
        self.assertEqual(identity, repeated)
        self.assertEqual((first / "source.tar").read_bytes(), (second / "source.tar").read_bytes())
        with tarfile.open(first / "source.tar") as archive:
            self.assertEqual(archive.getmember("tracked.txt").mode, 0o755)
            self.assertEqual(archive.extractfile("empty").read(), b"")

    def test_snapshot_requires_nofollow_descriptor_support(self):
        with mock.patch.object(runner.os, "supports_dir_fd", set()):
            with self.assertRaisesRegex(runner.RunnerError, "descriptor-relative nofollow"):
                self.snapshot_of()

    def test_snapshot_descriptor_open_rejects_leaf_and_ancestor_swaps(self):
        directory = self.repo / "a/b"
        directory.mkdir(parents=True)
        leaf = directory / "value"
        leaf.write_bytes(b"inside\n")
        runner.git(self.repo, "add", "a/b/value")
        runner.git(self.repo, "commit", "-m", "nested file")
        outside = self.directory / "outside"
        (outside / "b").mkdir(parents=True)
        (outside / "value").write_bytes(b"outside\n")
        (outside / "b/value").write_bytes(b"outside\n")
        original_open = os.open
        for selected in ("value", "a", "b", "replacement", "fifo"):
            with self.subTest(selected=selected):
                saved = self.directory / "saved"
                victim = {"a": self.repo / "a", "b": directory}.get(selected, leaf)
                info = victim.stat()
                fired, read_inodes = [], []
                original_fdopen = os.fdopen

                def opening(path, flags, *args, **kwargs):
                    if not fired and kwargs.get("dir_fd") is not None and path == (
                            "value" if selected in ("replacement", "fifo") else selected):
                        victim.rename(saved)
                        if selected == "replacement":
                            victim.write_bytes(b"unsafe\n")  # same length, mode and mtime
                            victim.chmod(info.st_mode & 0o777)
                            os.utime(victim, ns=(info.st_atime_ns, info.st_mtime_ns))
                        elif selected == "fifo":
                            os.mkfifo(victim)
                        else:
                            target = outside / "value" if selected == "value" else outside
                            victim.symlink_to(target, target_is_directory=selected in ("a", "b"))
                        fired.append(True)
                        try:
                            return original_open(path, flags, *args, **kwargs)
                        finally:
                            victim.unlink()
                            saved.rename(victim)
                    return original_open(path, flags, *args, **kwargs)

                def reading(fd, *args, **kwargs):
                    read_inodes.append(os.fstat(fd).st_ino)
                    return original_fdopen(fd, *args, **kwargs)

                def timed_out(signum, frame):
                    raise AssertionError("snapshot blocked while opening a substituted special file")

                previous = signal.signal(signal.SIGALRM, timed_out)
                signal.alarm(2)
                try:
                    with mock.patch.object(runner.os, "open", side_effect=opening) as patched, \
                            mock.patch.object(runner.os, "supports_dir_fd", os.supports_dir_fd | {patched}), \
                            mock.patch.object(runner.os, "fdopen", side_effect=reading):
                        with self.assertRaises(runner.RunnerError):
                            self.snapshot_of()
                finally:
                    signal.alarm(0)
                    signal.signal(signal.SIGALRM, previous)
                self.assertEqual(fired, [True])
                self.assertNotIn((outside / "value").stat().st_ino, read_inodes)
                self.assertNotIn((outside / "b/value").stat().st_ino, read_inodes)

    def test_snapshot_bounded_read_rejects_truncate_and_growth(self):
        original_fdopen = os.fdopen
        leaf = self.repo / "tracked.txt"
        inode = leaf.stat().st_ino
        for replacement in (b"", b"original\nextra"):
            with self.subTest(replacement=replacement):
                fired = []

                def opening(fd, *args, **kwargs):
                    if os.fstat(fd).st_ino == inode and not fired:
                        leaf.write_bytes(replacement)
                        fired.append(True)
                    return original_fdopen(fd, *args, **kwargs)

                with mock.patch.object(runner.os, "fdopen", side_effect=opening):
                    with self.assertRaises(runner.RunnerError):
                        self.snapshot_of()
                self.assertEqual(fired, [True])
                leaf.write_bytes(b"original\n")

    def test_snapshot_reused_parent_reads_only_pinned_contents(self):
        directory = self.repo / "zz"
        directory.mkdir()
        (directory / "value").write_bytes(b"inside\n")
        runner.git(self.repo, "add", "zz/value")
        runner.git(self.repo, "commit", "-m", "pinned parent")
        outside, saved = self.directory / "outside", self.directory / "saved"
        outside.mkdir()
        (outside / "value").write_bytes(b"outside\n")
        original_read, original_git = runner.SnapshotTree.read, runner.git
        for replacement in ("symlink", "directory"):
            with self.subTest(replacement=replacement):
                data, bundles = [], []

                def read(tree, name, stamp):
                    if name != "zz/value":
                        return original_read(tree, name, stamp)
                    tree.inspect(name)  # ensure the lexical parent is cached
                    directory.rename(saved)
                    if replacement == "symlink":
                        directory.symlink_to(outside, target_is_directory=True)
                    else:
                        outside.rename(directory)
                    try:
                        result = original_read(tree, name, stamp)
                        data.append(result)
                        return result
                    finally:
                        if replacement == "symlink":
                            directory.unlink()
                        else:
                            directory.rename(outside)
                        saved.rename(directory)

                def git(repo, *args):
                    if args[:2] == ("bundle", "create"):
                        bundles.append(True)
                    return original_git(repo, *args)

                with mock.patch.object(runner.SnapshotTree, "read", read), \
                        mock.patch.object(runner, "git", side_effect=git):
                    with self.assertRaises(runner.RunnerError):
                        self.snapshot_of()
                self.assertEqual(data, [b"inside\n"])
                self.assertEqual(bundles, [True])  # final namespace check rejects

    def test_snapshot_parent_eviction_revisit_and_descriptor_bound(self):
        for index in range(40):
            directory = self.repo / f"dir{index}/nested"
            directory.mkdir(parents=True)
            (directory / "value").write_bytes(b"inside\n")
        original_open, original_dup, original_close = os.open, os.dup, os.close
        active, peaks = set(), []

        def record(fd):
            self.assertNotIn(fd, active)
            active.add(fd)
            peaks.append(len(active))
            return fd

        def opening(*args, **kwargs):
            return record(original_open(*args, **kwargs))

        def duplicate(fd):
            return record(original_dup(fd))

        def close(fd):
            active.discard(fd)
            return original_close(fd)

        with mock.patch.object(runner.os, "open", side_effect=opening) as patched, \
                mock.patch.object(runner.os, "supports_dir_fd", os.supports_dir_fd | {patched}), \
                mock.patch.object(runner.os, "dup", side_effect=duplicate), \
                mock.patch.object(runner.os, "close", side_effect=close):
            with contextlib.closing(runner.SnapshotTree(self.repo)) as tree:
                for index in [*range(40), 0, 39, 0]:
                    previous = tree.cached_parent
                    name = f"dir{index}/nested/value"
                    stamp = runner.snapshot_stamp(tree.inspect(name)[0])
                    self.assertEqual(tree.read(name, stamp), b"inside\n")
                    if previous is not None and previous != tree.cached_parent:
                        with self.assertRaises(OSError):
                            os.fstat(previous)
            self.assertFalse(active)
            self.snapshot_of()  # includes original+fresh-root final traversal
            self.assertFalse(active)
        self.assertLessEqual(max(peaks), 6)

    def test_snapshot_final_revalidation_and_descriptor_cleanup(self):
        original_open, original_dup, original_fstat, original_git = os.open, os.dup, os.fstat, runner.git
        original_fdopen = os.fdopen
        for failure in ("open", "fstat", "read", "archive", "bundle-edit"):
            with self.subTest(failure=failure):
                descriptors = []

                def opening(path, flags, *args, **kwargs):
                    if failure == "open" and path == "tracked.txt":
                        raise OSError("injected leaf open failure")
                    fd = original_open(path, flags, *args, **kwargs)
                    descriptors.append(fd)
                    return fd

                def duplicate(fd):
                    result = original_dup(fd)
                    descriptors.append(result)
                    return result

                def inspect(fd):
                    if failure == "fstat":
                        raise OSError("injected descriptor stat failure")
                    return original_fstat(fd)

                def git(repo, *args):
                    result = original_git(repo, *args)
                    if failure == "bundle-edit" and args[:2] == ("bundle", "create"):
                        (self.repo / "tracked.txt").write_bytes(b"changed\n")
                    return result

                def unreadable(fd, *args, **kwargs):
                    stream = original_fdopen(fd, *args, **kwargs)

                    class FailedRead:
                        def __enter__(self):
                            return self

                        def read(self, size):
                            raise OSError("injected read failure")

                        def __exit__(self, *args):
                            stream.close()

                    return FailedRead()

                with mock.patch.object(runner.os, "open", side_effect=opening) as patched, \
                        mock.patch.object(runner.os, "supports_dir_fd", os.supports_dir_fd | {patched}), \
                        mock.patch.object(runner.os, "dup", side_effect=duplicate), \
                        mock.patch.object(runner.os, "fstat", side_effect=inspect), \
                        mock.patch.object(runner, "git", side_effect=git), \
                        contextlib.ExitStack() as stack:
                    if failure == "read":
                        stack.enter_context(mock.patch.object(runner.os, "fdopen", side_effect=unreadable))
                    if failure == "archive":
                        stack.enter_context(mock.patch.object(runner, "add_bytes", side_effect=OSError("archive")))
                    with self.assertRaises(runner.RunnerError):
                        self.snapshot_of()
                self.assertTrue(descriptors)
                for fd in set(descriptors):
                    with self.assertRaises(OSError):
                        original_fstat(fd)
                (self.repo / "tracked.txt").write_bytes(b"original\n")

    def test_source_extraction_refuses_forged_symlink_members(self):
        cases = {
            "absolute": [("a", "/etc")],
            "traversing name": [("b", None), ("../a", "b")],
            "escape": [("a", "../outside")],
            "chained escape": [("d/f", None), ("d/up", ".."), ("d/t", "up/..")],
            "write through link": [("dir/x", None), ("link", "dir"), ("link/evil", None)],
            "write before link": [("link/evil", None), ("link", "dir"), ("dir/x", None)],
            "link replaces file": [("x", None), ("x", "dir/x"), ("dir/x", None)],
            "file replaces link": [("dir/x", None), ("x", "dir/x"), ("x", None)],
            "git member": [(".git/hooks/post-checkout", None)],
            "git target": [("a", ".git/config")],
            "dangling": [("a", "missing")],
            "loop": [("a", "b"), ("b", "a")],
            "through file": [("f", None), ("a", "f/x")],
            "backslash": [("f", None), ("a", "..\\f")],
            "empty": [("a", "")],
            # Case-, normalization- and HFS-insensitive hosts reach .git and
            # .env through other spellings, and fold distinct names into one.
            "upper git": [(".GIT/hooks/post-index-change", None)],
            "mixed git": [("sub/.Git/config", None)],
            "hfs git": [(".g\u200cit/hooks/x", None)],
            "upper env": [(".ENV", None)],
            "link to upper git": [("g", ".GIT")],
            "link through upper git member": [(".GIT/hooks/x", None), ("g", ".GIT")],
            "case collision": [("A", None), ("a", None)],
            "normalization collision": [("\u00e9", None), ("e\u0301", None)],
            "link case collision": [("d/x", None), ("L", "d"), ("l/evil", None)],
            "directory case collision": [("Dir/x", None), ("dir/y", None)],
            "overlong target": [("f", None), ("a", "./" * 511 + "xf")],  # 1024 bytes
            # Unassigned in this Python's Unicode 16 tables; APFS folds the pair.
            "unassigned directories": [("\ua7ce/x", None), ("\ua7cf/y", None)],
            "unassigned files": [("\ua7ce", None), ("\ua7cf", None)],
            "unassigned target": [("x", None), ("a", "\ua7cf/../x")],
            "chain too long": [("l0", None), *((f"l{i}", f"l{i - 1}") for i in range(1, 34))],
        }
        for label, rows in cases.items():
            with self.subTest(label):
                destination = self.directory / ("out-" + label.replace(" ", "-"))
                destination.mkdir()
                with self.assertRaises(runner.RunnerError):
                    runner.extract(self.forge(rows), destination, 1000, links=True)
                self.assertEqual(list(destination.iterdir()), [], "validation precedes any write")
        with tarfile.open(self.directory / "hard.tar", "w") as archive:
            runner.add_bytes(archive, "f", b"data")
            info = tarfile.TarInfo("h")
            info.type, info.linkname = tarfile.LNKTYPE, "f"
            archive.addfile(info)
        with self.assertRaises(runner.RunnerError):
            runner.extract(self.directory / "hard.tar", self.directory / "out-hard", 1000, links=True)
        contained = self.forge([("top", "d/up/d"), ("l", "d/f"), ("d/f", None), ("d/up", "..")])
        # The longest target the host accepts (1023 bytes) extracts and resolves.
        longest = self.directory / "out-longest"
        longest.mkdir()
        runner.extract(self.forge([("f", None), ("a", "./" * 511 + "f")]), longest, 1000, links=True)
        self.assertEqual(len(os.readlink(longest / "a")), 1023)
        self.assertEqual((longest / "a").read_bytes(), b"data\n")
        # The longest chain the host follows (32 links) extracts and opens.
        chain = self.directory / "out-chain"
        chain.mkdir()
        runner.extract(self.forge([("l0", None), *((f"l{i}", f"l{i - 1}") for i in range(1, 33))]),
                       chain, 1000, links=True)
        self.assertEqual((chain / "l32").read_bytes(), b"data\n")
        # Upload and result archives stay regular-file only.
        with self.assertRaises(runner.RunnerError):
            runner.extract(contained, self.directory / "out-plain", 1000)
        # An existing destination symlink is never written through.
        outside = self.directory / "outside-dir"
        outside.mkdir()
        (self.directory / "out-existing").mkdir()
        (self.directory / "out-existing/d").symlink_to(outside)
        with self.assertRaisesRegex(runner.RunnerError, "symlinks are not permitted"):
            runner.extract(contained, self.directory / "out-existing", 1000, links=True)
        self.assertEqual(list(outside.iterdir()), [])
        # Links are created last, as links, and confirmed on the real filesystem.
        destination = self.directory / "out-contained"
        destination.mkdir()
        runner.extract(contained, destination, 1000, links=True)
        self.assertEqual({name: os.readlink(destination / name) for name in ("top", "l", "d/up")},
                         {"top": "d/up/d", "l": "d/f", "d/up": ".."})
        self.assertEqual((destination / "top/f").read_bytes(), b"data\n")
        self.assertEqual((destination / "l").resolve(), destination / "d/f")
        with mock.patch.object(runner, "resolve_links", return_value={"top": "d", "l": "d", "d/up": ""}):
            other = self.directory / "out-mismatch"
            other.mkdir()
            with self.assertRaisesRegex(runner.RunnerError, "resolves to"):
                runner.extract(contained, other, 1000, links=True)

    def test_folded_git_spellings_never_reach_the_worker_git_directory(self):
        destination = self.directory / "source"
        runner.git(self.directory, "init", "--template=", str(destination))
        hooks = destination / ".git" / "hooks"
        before = sorted(hooks.iterdir()) if hooks.exists() else []
        for rows in ([(".GIT/hooks/post-index-change", None), ("g", ".GIT")],
                     [(".Git/hooks/post-index-change", None)], [("g", ".GIT")]):
            with self.subTest(rows=rows):
                path = self.directory / ("hook-" + __import__("uuid").uuid4().hex + ".tar")
                with tarfile.open(path, "w") as archive:
                    for name, target in rows:
                        if target is None:
                            runner.add_bytes(archive, name, b"#!/bin/sh\necho ran\n", 0o755)
                        else:
                            runner.add_link(archive, name, target)
                with self.assertRaises(runner.RunnerError):
                    runner.extract(path, destination, 10 ** 6, links=True)
                self.assertEqual(sorted(hooks.iterdir()) if hooks.exists() else [], before)
                self.assertEqual(sorted(p.name for p in destination.iterdir()), [".git"])

    def test_snapshot_excludes_folded_git_and_env_spellings(self):
        (self.repo / ".gitignore").write_text("ignored/\n")
        secrets = [".ENV", ".Env.local", "config/.eNv.prod", ".g\u200cit/x"]
        if not (self.repo / ".GIT").exists():  # only a case-sensitive host can hold .GIT
            secrets.append(".GIT/hooks/x")
        for name in secrets:
            (self.repo / name).parent.mkdir(parents=True, exist_ok=True)
            (self.repo / name).write_text("secret\n")
        identity, directory = self.snapshot_of()
        self.assertEqual(sorted(identity["excluded"]), sorted(secrets))
        with tarfile.open(directory / "source.tar") as archive:
            self.assertEqual(archive.getnames(), [".gitignore", "deleted.txt", "tracked.txt"])
        for folded, plain in (("A.txt", "a.txt"), ("\u00e9.txt", "e\u0301.txt")):
            with self.subTest(folded=folded):
                with self.assertRaisesRegex(runner.RunnerError, "one name"):
                    runner.resolve_links({folded, plain}, {})
        # APFS folds U+A7CE/U+A7CF; a Python whose tables lack them must refuse
        # them (unassigned) and one that has them sees a collision.
        for rows in ({"\ua7ce/x", "\ua7cf/y"}, {"\ua7ce", "\ua7cf"}):
            with self.subTest(rows=rows):
                with self.assertRaises(runner.RunnerError):
                    runner.resolve_links(rows, {})
        # APFS rejects code points unassigned in its own tables (EILSEQ); use
        # one this Python lacks but the host accepts, if there is one.
        for code in (0xA7CE, 0xA7D2, 0x0378):
            odd = chr(code)
            if __import__("unicodedata").category(odd) != "Cn":
                continue
            try:
                (self.repo / (odd + ".txt")).write_text("odd\n")
            except OSError:
                continue
            with self.subTest(code=hex(code)):
                with self.assertRaisesRegex(runner.RunnerError, "unassigned code point"):
                    self.snapshot_of()
                (self.repo / (odd + ".txt")).unlink()
                (self.repo / "odd-link").symlink_to(odd + "/x")
                with self.assertRaisesRegex(runner.RunnerError, "unassigned code point"):
                    self.snapshot_of()
                (self.repo / "odd-link").unlink()
            break

    def test_pass_and_failure_retrieve_results_and_remove(self):
        for code, expected in (("print('success')", 0), ("print('failed output');raise SystemExit(7)", 7)):
            run_id = self.submit(code)
            state = self.wait(run_id)
            self.assertEqual(state["exit_code"], expected)
            self.assert_clean(run_id)
            destination = self.directory / run_id
            with mock.patch.object(runner, "connection", side_effect=self.transport):
                report = runner.fetch({}, run_id, destination)
            self.assertEqual(report, state)
            self.assertIn("output" if expected else "success", (destination / "logs/fixture.log").read_text())
            self.assertFalse((self.root / "runs" / run_id).exists())

    def test_worker_builds_actual_dirty_snapshot_with_original_head(self):
        (self.repo / "tracked.txt").write_text("changed\n")
        (self.repo / "deleted.txt").unlink()
        (self.repo / "new.txt").write_text("new\n")
        head = runner.git(self.repo, "rev-parse", "HEAD").decode().strip()
        code = ("from pathlib import Path;import subprocess;"
                "assert Path('tracked.txt').read_text() == 'changed\\n';"
                "assert not Path('deleted.txt').exists();"
                "assert Path('new.txt').read_text() == 'new\\n';"
                f"assert subprocess.check_output(['git','rev-parse','HEAD']).decode().strip() == '{head}';"
                "print(subprocess.check_output(['git','status','--porcelain']).decode())")
        run_id = self.submit(code)
        self.assertEqual(self.wait(run_id)["exit_code"], 0)
        self.assert_clean(run_id)

    def test_invalid_step_plans_and_optimized_defaults(self):
        for steps in ([], {}, [{"name": None, "kind": "suite", "cwd": "source", "argv": ["true"]}],
                      [{"name": "bad", "kind": "unknown", "cwd": "source", "argv": ["true"]}],
                      [{"name": "bad", "kind": "suite", "cwd": "../", "argv": ["true"]}]):
            with self.assertRaises(runner.RunnerError):
                runner.validate_steps(steps)
        steps = runner.default_steps({"build_type": "Release", "cmake_args": [], "targets": ["gti"],
                                      "full_suite": True, "ctest_regex": None})
        self.assertIn("-DCMAKE_BUILD_TYPE=Release", steps[0]["argv"])
        self.assertIn("--no-tests=error", steps[-1]["argv"])
        self.assertIn("--test-load", steps[-1]["argv"])
        with mock.patch.object(runner, "local_directory", return_value=self.directory):
            with self.assertRaises(runner.RunnerError):
                runner.main(["--host", "example", "run", "--cmake-arg=-DCMAKE_BUILD_TYPE=Debug"])

    def test_successful_step_reports_source_mutation_before_cleanup(self):
        head = runner.git(self.repo, "rev-parse", "HEAD").decode().strip()
        run_id = self.submit("from pathlib import Path;Path('tracked.txt').write_text('modified by test')")
        report = self.wait(run_id)
        self.assertEqual(report["exit_code"], 0)
        self.assertEqual(report["source"]["status"], "")
        self.assertEqual(report["final_source"]["head"], head)
        self.assertIn(" M tracked.txt", report["final_source"]["status"])
        self.assert_clean(run_id)

    def test_fetch_failure_retains_remote_evidence(self):
        run_id = self.submit()
        self.wait(run_id)
        destination = self.directory / "results"
        destination.mkdir()
        with self.assertRaises(runner.RunnerError):
            runner.fetch({}, run_id, destination)
        with mock.patch.object(runner, "connection", side_effect=runner.RunnerError("network lost")):
            with self.assertRaises(runner.RunnerError):
                runner.fetch({}, run_id, self.directory / "other")
        self.assert_clean(run_id)

    def test_cancel_timeout_and_active_cleanup_refusal(self):
        for timeout, expected in ((30, 130), (1, 124)):
            run_id = self.submit("import time;print('started');time.sleep(60)", timeout=timeout)
            self.wait(run_id, terminal=False)
            with self.assertRaises(runner.RunnerError):
                runner.remote_action("remove", str(self.root), run_id)
            if expected == 130:
                runner.remote_action("cancel", str(self.root), run_id)
            self.assertEqual(self.wait(run_id)["exit_code"], expected)
            self.assert_clean(run_id)

    def test_shared_window_serializes_workers_and_cancels_waiter(self):
        window = Window(self.root / "window", slots={"suite": 1})
        with window.acquire("suite", ["test holds suite"]):
            first = self.submit("raise SystemExit('must not run')")
            second = self.submit("print('after holder exits')")
            for run_id in (first, second):
                self.wait(run_id, terminal=False)
                self.assertIsNone(runner.read_json(self.root / "runs" / run_id / "state.json")["child_pid"])
            runner.remote_action("cancel", str(self.root), first)
            self.assertEqual(self.wait(first)["exit_code"], 130)
            self.assertEqual(len(window.holders("suite")), 1)
        self.assertEqual(self.wait(second)["exit_code"], 0)
        self.assert_clean(second)

    def abandoned(self, state):
        run_id = "run-" + __import__("uuid").uuid4().hex
        run = self.root / "runs" / run_id
        run.mkdir()
        runner.write_json(run / "owner.json", {"schema": runner.SCHEMA, "id": run_id})
        runner.write_json(run / "state.json", {"id": run_id, **state})
        (run / "source").mkdir()
        (run / "upload.tar").write_bytes(b"incomplete upload")
        return run_id

    def test_prune_crash_partial_upload_and_only_owned_dead_runs(self):
        for key in ("created", "started"):
            run_id = self.abandoned({"state": "running", key: time.time() - 120, "pid": None})
            runner.prune(self.root)
            state = runner.read_json(self.root / "runs" / run_id / "state.json")
            self.assertEqual(state["state"], "interrupted")
            self.assert_clean(run_id)
        old = self.abandoned({"state": "failed", "finished": time.time() - runner.RETENTION - 1})
        live = self.abandoned({"state": "running", "started": 0, "pid": os.getpid()})
        foreign = self.root / "runs" / ("run-" + "f" * 32)
        foreign.mkdir()
        runner.write_json(foreign / "owner.json", {"not": "ours"})
        self.assertIn(old, runner.prune(self.root))
        self.assertTrue((self.root / "runs" / live / "source").exists())
        self.assertTrue(foreign.exists())

    def test_concurrent_prune_serializes_recovery(self):
        run_id = self.abandoned({"state": "running", "started": time.time() - 120, "pid": None})
        commands = [[sys.executable, str(SCRIPT), "_remote", "clean", str(self.root)]] * 3
        processes = [subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE) for argv in commands]
        outputs = [process.communicate(timeout=10) for process in processes]
        for process, (out, err) in zip(processes, outputs):
            self.assertEqual(process.returncode, 0, err.decode())
            json.loads(out)
        self.assert_clean(run_id)

    def test_refuse_unsafe_root_and_unmarked_existing_root(self):
        for value in ("/", str(self.directory), "relative/gti-remote-runner", str(self.root / ".." / "gti-remote-runner")):
            with self.assertRaises(runner.RunnerError):
                runner.root_directory(value, create=True)
        other = self.directory / "other" / "gti-remote-runner"
        other.mkdir(parents=True)
        with self.assertRaises(runner.RunnerError):
            runner.root_directory(str(other), create=True)
        (self.directory / "alias").symlink_to(self.directory / "other", target_is_directory=True)
        with self.assertRaises(runner.RunnerError):
            runner.root_directory(str(self.directory / "alias" / "gti-remote-runner"), create=True)
        with self.assertRaises(runner.RunnerError):
            runner.run_directory(self.root, "../../")

    def prepare_inline_worker(self):
        run_id, packet = self.packet([{"name": "fixture", "kind": "suite", "cwd": "source",
                                      "argv": [sys.executable, "-c", "import time;time.sleep(60)"]}])
        run = self.root / "runs" / run_id
        run.mkdir()
        runner.write_json(run / "owner.json", {"schema": runner.SCHEMA, "id": run_id})
        (run / "input").mkdir()
        runner.extract(packet, run / "input", runner.MAX_INPUT)
        return run_id

    def test_cancel_during_spawn_tracks_and_stops_child_before_slot_release(self):
        run_id = self.prepare_inline_worker()
        real_popen = subprocess.Popen
        children = []

        def spawn(argv, **options):
            process = real_popen(argv, **options)
            children.append(process)
            if argv[0] == sys.executable:
                signal.getsignal(signal.SIGTERM)(signal.SIGTERM, None)
            return process

        with mock.patch.object(runner.subprocess, "Popen", side_effect=spawn):
            self.assertEqual(runner.worker(str(self.root), run_id), 130)
        self.assertTrue(all(process.poll() is not None for process in children))
        self.assert_clean(run_id)

    def test_terminal_publication_allows_immediate_result_removal(self):
        run_id = self.prepare_inline_worker()
        run = self.root / "runs" / run_id
        path = run / "input/request.json"
        request = runner.read_json(path)
        request["steps"][0]["argv"] = [sys.executable, "-c", "pass"]
        runner.write_json(path, request)
        write_json = runner.write_json
        removed = []

        def publish(path, value):
            write_json(path, value)
            if Path(path) == run / "state.json" and value["state"] in runner.TERMINAL:
                # A client may fetch/remove immediately after observing completion.
                self.assert_clean(run_id)
                runner.remote_action("remove", str(self.root), run_id)
                removed.append(run_id)

        with mock.patch.object(runner, "write_json", side_effect=publish):
            self.assertEqual(runner.worker(str(self.root), run_id), 0)
        self.assertEqual(removed, [run_id])
        self.assertFalse(run.exists())

    def test_cleanup_error_cannot_be_reported_as_passed(self):
        run_id = self.prepare_inline_worker()
        path = self.root / "runs" / run_id / "input/request.json"
        request = runner.read_json(path)
        request["steps"][0]["argv"] = [sys.executable, "-c", "pass"]
        runner.write_json(path, request)
        with mock.patch.object(runner, "cleanup_heavy", side_effect=runner.RunnerError("cannot remove build")):
            self.assertEqual(runner.worker(str(self.root), run_id), 1)
        run = self.root / "runs" / run_id
        with tarfile.open(run / "results.tar.gz") as archive:
            report = json.load(archive.extractfile("report.json"))
        self.assertEqual(report["state"], "failed")
        self.assertEqual(report["cleanup_error"], "cannot remove build")
        with self.assertRaises(runner.RunnerError):
            runner.remote_action("remove", str(self.root), run_id)

    def test_wrong_remote_platform_fails_before_commands_and_still_cleans_up(self):
        run_id = self.prepare_inline_worker()
        path = self.root / "runs" / run_id / "input/request.json"
        request = runner.read_json(path)
        request["required_platform"] = "Linux" if runner.platform.system() == "Darwin" else "Darwin"
        runner.write_json(path, request)
        self.assertEqual(runner.worker(str(self.root), run_id), 1)
        report = runner.read_json(self.root / "runs" / run_id / "state.json")
        self.assertIn("run requires", report["error"])
        self.assertEqual(report["steps"], [])
        self.assert_clean(run_id)

    def test_detached_submission_records_host_and_resource_defaults_before_upload(self):
        local = self.directory / "client"
        submitted = []

        def submit(config, action, run_id=None, input_path=None, output_path=None):
            self.assertEqual(action, "submit")
            saved = runner.read_json(local / "runs" / (run_id + ".json"))
            self.assertEqual(saved["runner"], "ubuntu-8")
            self.assertEqual(saved["connection"], config)
            with tarfile.open(input_path) as archive:
                submitted.append(json.load(archive.extractfile("request.json")))
            return {"id": run_id}

        with mock.patch.object(runner, "local_directory", return_value=local), \
                mock.patch.object(runner, "connection", side_effect=submit), \
                mock.patch.dict(os.environ, {"GTI_REMOTE_HOST": "", "GTI_REMOTE_ROOT": ""}), \
                mock.patch("sys.stdout", new_callable=io.StringIO):
            self.assertEqual(runner.main(["--repo", str(self.repo), "--runner", "ubuntu-8",
                                         "run", "--detach", "--target", "gti"]), 0)
        self.assertEqual(submitted[0]["runner"], {"name": "ubuntu-8", "host": "root@100.81.111.76"})
        self.assertEqual(submitted[0]["jobs"], 3)
        self.assertEqual(submitted[0]["test_jobs"], 6)
        self.assertEqual(submitted[0]["required_platform"], "Linux")
        self.assertEqual(submitted[0]["cc"], "/usr/bin/gcc-14")
        self.assertEqual(submitted[0]["cxx"], "/usr/bin/g++-14")


    def test_provision_hook_follows_snapshot_and_precedes_submission(self):
        args = runner.parser().parse_args(["--repo", str(self.repo), "run", "--detach", "--timeout", "10", "--target", "gti"])
        hook = mock.Mock()
        config = dict(runner.HOSTS["mini"], prefer_external_storage=False)
        def submit(*unused, **kwargs):
            hook.assert_called_once_with()
            self.assertTrue(Path(kwargs["input_path"]).is_file())
            return {}
        with mock.patch.object(runner, "connection", side_effect=submit), mock.patch("sys.stdout", new_callable=io.StringIO):
            self.assertEqual(runner.execute_run(args, self.directory / "local", "fixture", config, before_submit=hook), 0)
        hook.reset_mock()
        with mock.patch.object(runner, "snapshot", side_effect=runner.RunnerError("invalid snapshot")), \
             mock.patch.object(runner, "connection") as connection:
            with self.assertRaises(runner.RunnerError):
                runner.execute_run(args, self.directory / "other", "fixture", config, before_submit=hook)
            hook.assert_not_called()
            connection.assert_not_called()


class RunnerConnections(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="gti-runner-connections-")
        self.local = Path(self.temporary.name).resolve()
        self.path = self.local / "config.json"
        self.environment = mock.patch.dict(os.environ, {
            "GTI_REMOTE_RUNNER": "", "GTI_REMOTE_HOST": "", "GTI_REMOTE_ROOT": ""})
        self.environment.start()

    def tearDown(self):
        self.environment.stop()
        self.temporary.cleanup()

    def args(self, *argv):
        return runner.parser().parse_args(argv or ["status"])

    def test_three_presets_and_legacy_single_host_migration(self):
        settings = runner.load_settings(self.path)
        self.assertEqual(set(settings["hosts"]), {"mini", "ubuntu-6", "ubuntu-8"})
        self.assertEqual(settings["default"], "mini")
        old = {"host": "custom-mini", "python": "/usr/local/bin/python3",
               "root": "/custom/gti-remote-runner"}
        runner.write_json(self.path, old)
        settings = runner.load_settings(self.path)
        name, config = runner.select_connection(self.args(), settings, self.local)
        self.assertEqual(name, "mini")
        for key, value in old.items():
            self.assertEqual(config[key], value)
        self.assertNotIn("platform", config)
        self.assertEqual(runner.read_json(self.path), old)  # reads do not migrate on disk

    def test_named_cli_environment_and_default_precedence(self):
        settings = runner.load_settings(self.path)
        settings["default"] = "ubuntu-6"
        self.assertEqual(runner.select_connection(self.args(), settings, self.local)[0], "ubuntu-6")
        with mock.patch.dict(os.environ, {"GTI_REMOTE_RUNNER": "ubuntu-8"}):
            self.assertEqual(runner.select_connection(self.args(), settings, self.local)[0], "ubuntu-8")
            self.assertEqual(runner.select_connection(self.args("--runner", "mini", "status"),
                                                     settings, self.local)[0], "mini")
        with mock.patch.dict(os.environ, {"GTI_REMOTE_HOST": "environment-alias"}):
            config = runner.select_connection(self.args("--runner", "ubuntu-6", "--host", "explicit-alias",
                                                        "status"), settings, self.local)[1]
            self.assertEqual(config["host"], "explicit-alias")
        self.assertEqual(settings["hosts"]["ubuntu-6"]["host"], "root@100.77.66.96")

    def test_configure_preserves_other_hosts_and_only_changes_default_on_request(self):
        runner.save_connection(self.path, "ubuntu-6", dict(runner.HOSTS["ubuntu-6"], jobs=2))
        runner.save_connection(self.path, "ubuntu-8", dict(runner.HOSTS["ubuntu-8"], jobs=1))
        settings = runner.load_settings(self.path)
        self.assertEqual(settings["default"], "mini")
        self.assertEqual(settings["hosts"]["ubuntu-6"]["jobs"], 2)
        self.assertEqual(settings["hosts"]["ubuntu-8"]["jobs"], 1)
        # Old worktrees still use these flat fields during rolling updates.
        saved = runner.read_json(self.path)
        for key in ("host", "root", "python"):
            self.assertEqual(saved[key], runner.HOSTS["mini"][key])
        runner.save_connection(self.path, "ubuntu-8", runner.HOSTS["ubuntu-8"], make_default=True)
        self.assertEqual(runner.load_settings(self.path)["default"], "ubuntu-8")
        self.assertEqual(runner.read_json(self.path)["host"], runner.HOSTS["ubuntu-8"]["host"])

    def test_cli_configure_validates_os_and_preserves_default(self):
        with mock.patch.object(runner, "local_directory", return_value=self.local), \
                mock.patch.object(runner, "connection", return_value={"platform": "Linux"}) as connection, \
                mock.patch("sys.stdout", new_callable=io.StringIO):
            self.assertEqual(runner.main(["--runner", "ubuntu-8", "configure"]), 0)
            self.assertEqual(connection.call_args.args[0]["host"], "root@100.81.111.76")
            self.assertEqual(runner.load_settings(self.path)["default"], "mini")
            self.assertEqual(runner.main(["--runner", "ubuntu-8", "configure", "--default"]), 0)
            self.assertEqual(runner.load_settings(self.path)["default"], "ubuntu-8")

    def test_cli_configure_rejects_wrong_os_without_saving(self):
        with mock.patch.object(runner, "local_directory", return_value=self.local), \
                mock.patch.object(runner, "connection", return_value={"platform": "Darwin"}):
            with self.assertRaisesRegex(runner.RunnerError, "platform differs"):
                runner.main(["--runner", "ubuntu-6", "configure"])
        self.assertFalse(self.path.exists())

    def test_concurrent_configuration_updates_preserve_every_named_host(self):
        commands = []
        for index in range(3):
            code = ("import sys;sys.path.insert(0," + repr(str(SCRIPT.parent)) + ");"
                    "import remote_runner as r;"
                    f"r.save_connection(r.Path({str(self.path)!r}), 'custom-{index}',"
                    f"dict(r.HOSTS['ubuntu-6'],jobs={index + 1}))")
            commands.append([sys.executable, "-c", code])
        processes = [subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                     for argv in commands]
        for process in processes:
            out, err = process.communicate(timeout=10)
            self.assertEqual(process.returncode, 0, err.decode())
        settings = runner.load_settings(self.path)
        for index in range(3):
            self.assertEqual(settings["hosts"][f"custom-{index}"]["jobs"], index + 1)

    def test_detached_run_uses_origin_after_default_environment_and_profile_change(self):
        run_id = "run-" + "a" * 32
        original = dict(runner.HOSTS["ubuntu-6"])
        runner.record_connection(self.local, run_id, "ubuntu-6", original)
        settings = runner.load_settings(self.path)
        settings["default"] = "ubuntu-8"
        settings["hosts"]["ubuntu-6"]["host"] = "new-address"
        with mock.patch.dict(os.environ, {"GTI_REMOTE_RUNNER": "mini", "GTI_REMOTE_HOST": "wrong-address",
                                         "GTI_REMOTE_ROOT": "/wrong/gti-remote-runner"}):
            for command in ("status", "fetch", "cancel", "clean"):
                name, config = runner.select_connection(self.args(command, run_id), settings,
                                                        self.local, run_id)
                self.assertEqual((name, config), ("ubuntu-6", original))
        with self.assertRaisesRegex(runner.RunnerError, "belongs to ubuntu-6"):
            runner.select_connection(self.args("--runner", "ubuntu-8", "fetch", run_id),
                                     settings, self.local, run_id)
        with self.assertRaisesRegex(runner.RunnerError, "redirect"):
            runner.select_connection(self.args("--host", "wrong", "cancel", run_id),
                                     settings, self.local, run_id)
        with self.assertRaisesRegex(runner.RunnerError, "overwrite"):
            runner.record_connection(self.local, run_id, "ubuntu-8", runner.HOSTS["ubuntu-8"])

    def test_legacy_unrecorded_runs_use_the_selected_connection(self):
        settings = runner.load_settings(self.path)
        run_id = "run-" + "b" * 32
        name, config = runner.select_connection(self.args("--runner", "mini", "fetch", run_id),
                                                settings, self.local, run_id)
        self.assertEqual(name, "mini")
        self.assertEqual(config, runner.HOSTS["mini"])

    def test_reject_malformed_settings_connections_names_and_identity(self):
        for value in ([], {"schema": 99}, {"schema": 2, "hosts": {}, "default": []},
                      dict(runner.HOSTS["mini"], token="must not be printed"),
                      {"schema": 2, "hosts": {"bad name": {}}, "default": "mini"}):
            runner.write_json(self.path, value)
            with self.assertRaises(runner.RunnerError):
                runner.load_settings(self.path)
        for key, value in (("host", "-option"), ("host", "host with space"), ("root", "/"),
                           ("root", "/tmp/../gti-remote-runner"), ("transport", "unverified"),
                           ("python", ""), ("jobs", 0), ("test_jobs", True), ("token", "secret")):
            with self.assertRaises(runner.RunnerError):
                runner.validate_connection(dict(runner.HOSTS["ubuntu-6"], **{key: value}))
        self.path.unlink()
        settings = runner.load_settings(self.path)
        for name in ("unknown", "bad/name", ""):
            with self.assertRaises(runner.RunnerError):
                runner.select_connection(self.args("--runner", name, "status"), settings, self.local)
        run_id = "run-" + "c" * 32
        with self.assertRaisesRegex(runner.RunnerError, "invalid run"):
            runner.record_connection(self.local, run_id, "request.json", runner.HOSTS["mini"])
        runner.record_connection(self.local, run_id, "mini", runner.HOSTS["mini"])
        path = self.local / "runs" / (run_id + ".json")
        record = runner.read_json(path)
        record["id"] = "run-" + "d" * 32
        runner.write_json(path, record)
        with self.assertRaisesRegex(runner.RunnerError, "identity mismatch"):
            runner.select_connection(self.args("fetch", run_id), settings, self.local, run_id)

    def test_ssh_and_tailscale_transports_keep_noninteractive_host_verification(self):
        for name in ("mini", "ubuntu-6"):
            config = runner.HOSTS[name]
            with mock.patch.object(runner.subprocess, "run",
                                   return_value=subprocess.CompletedProcess([], 0, b"{}")) as run:
                runner.connection(config, "status")
            argv = run.call_args.args[0]
            if name == "mini":
                self.assertEqual(argv[0], "ssh")
                self.assertIn("--", argv)
            else:
                self.assertEqual(argv[:3], ["tailscale", "ssh", config["host"]])
            self.assertIn("BatchMode=yes", argv)
            self.assertIn("ConnectTimeout=10", argv)
            self.assertNotIn("StrictHostKeyChecking=no", argv)
        with mock.patch.object(runner.subprocess, "run",
                               return_value=subprocess.CompletedProcess([], 255, b"")) as run:
            with self.assertRaisesRegex(runner.RunnerError, "SSH runner action"):
                runner.connection(runner.HOSTS["ubuntu-6"], "status")
            self.assertEqual(run.call_count, 1)  # no unverified fallback

    def test_linux_and_macos_window_policy_and_llvm_discovery(self):
        for system, slots in (("Darwin", {"build": 2, "suite": 1}), ("Linux", {"build": 1, "suite": 1})):
            with mock.patch.object(runner.platform, "system", return_value=system):
                self.assertEqual(runner.window_slots(), slots)
        llvm = self.local / "llvm"
        llvm.mkdir()
        (llvm / "LLVMConfig.cmake").write_text("fixture")
        sys.path.insert(0, str(Path(runner.__file__).resolve().parent))
        import llvm_pin as pin
        sys.path.pop(0)
        # The runner must use this very module, so these patches reach it;
        # a separately loaded copy would discover the host's real LLVM.
        self.assertIs(runner.sibling_llvm_pin(), pin)
        major = pin.pinned_major()
        configs = {f"llvm-config-{major}": f"/usr/bin/llvm-config-{major}"}
        for found, expected in ((f"{major}.1.0", str(llvm.resolve())), (f"{major - 1}.1.8", None)):
            (llvm / "LLVMConfigVersion.cmake").write_text(f'set(PACKAGE_VERSION "{found}")')
            with mock.patch.object(pin.shutil, "which", side_effect=configs.get), \
                    mock.patch.object(pin, "standard_paths", return_value=[]), \
                    mock.patch.object(pin.subprocess, "run",
                                      return_value=subprocess.CompletedProcess([], 0, str(llvm) + "\n")) as run:
                self.assertEqual(runner.llvm_directory(), expected, found)
                self.assertEqual(run.call_args.args[0], [f"/usr/bin/llvm-config-{major}", "--cmakedir"])
        # A deployed worker has no sibling llvm_pin.py: it uses the snapshot's
        # own module with the snapshot as root, not the host's default
        # llvm-config (an older Ubuntu major refused by CMake).
        snapshot = self.local / "snapshot"
        (snapshot / "scripts").mkdir(parents=True)
        (snapshot / "scripts/llvm_pin.py").write_text(
            "import pathlib\n"
            "def discover(root=None):\n"
            "    return pathlib.Path(root) / 'pinned-llvm' if root else None\n")
        with mock.patch.object(runner, "sibling_llvm_pin", return_value=None), \
                mock.patch.object(runner.shutil, "which", return_value=None):
            self.assertEqual(runner.llvm_directory(str(snapshot)), str(snapshot / "pinned-llvm"))
            self.assertIsNone(runner.llvm_directory(str(self.local / "no-snapshot")))
            self.assertIsNone(runner.llvm_directory())
            request = {"build_type": "Release", "cmake_args": [], "targets": ["gti"],
                       "full_suite": True, "ctest_regex": None, "jobs": 3, "test_jobs": 6}
            with mock.patch.object(runner.platform, "system", return_value="Linux"):
                self.assertIn("-DLLVM_DIR=" + str(snapshot / "pinned-llvm"),
                              runner.default_steps(request, str(snapshot))[0]["argv"])
        request = {"build_type": "Release", "cmake_args": [], "targets": ["gti"],
                   "full_suite": True, "ctest_regex": None, "jobs": 3, "test_jobs": 6}
        with mock.patch.object(runner.platform, "system", return_value="Linux"), \
                mock.patch.object(runner, "llvm_directory", return_value=str(llvm)):
            steps = runner.default_steps(request)
        self.assertIn("-DLLVM_DIR=" + str(llvm), steps[0]["argv"])
        self.assertFalse(any("CMAKE_CXX_COMPILER=" in arg for arg in steps[0]["argv"]))
        self.assertEqual(steps[1]["argv"][4], "3")
        self.assertIn("6", steps[2]["argv"])
        request["cmake_args"] = ["-DCMAKE_CXX_COMPILER=/custom/cxx"]
        request.update(cc="/usr/bin/gcc-14", cxx="/usr/bin/g++-14")
        with mock.patch.object(runner, "llvm_directory", return_value=None), \
                mock.patch.dict(os.environ, {"CC": "", "CXX": ""}):
            configure = runner.default_steps(request)[0]["argv"]
            self.assertIn("-DCMAKE_C_COMPILER=/usr/bin/gcc-14", configure)
            self.assertIn("-DCMAKE_CXX_COMPILER=/usr/bin/g++-14", configure)
            self.assertEqual(configure[-1], "-DCMAKE_CXX_COMPILER=/custom/cxx")
        with mock.patch.object(runner, "llvm_directory", return_value=None), \
                mock.patch.dict(os.environ, {"CC": "/env/cc", "CXX": "/env/cxx"}):
            configure = runner.default_steps(request)[0]["argv"]
            self.assertFalse(any(arg.endswith("=/usr/bin/gcc-14") or arg.endswith("=/usr/bin/g++-14")
                                 for arg in configure))
        config = runner.select_connection(self.args("--runner", "ubuntu-6", "--cc", "/custom/cc",
                                                     "--cxx", "/custom/cxx", "status"),
                                          runner.load_settings(self.path), self.local)[1]
        self.assertEqual((config["cc"], config["cxx"]), ("/custom/cc", "/custom/cxx"))

    def test_platform_selection_rejects_wrong_host_before_snapshot(self):
        with mock.patch.object(runner, "local_directory", return_value=self.local), \
                mock.patch.object(runner, "snapshot") as snapshot:
            with self.assertRaisesRegex(runner.RunnerError, "requires Darwin"):
                runner.main(["--runner", "ubuntu-6", "run", "--platform", "Darwin"])
            snapshot.assert_not_called()

    def test_hosts_is_offline_and_status_all_preserves_partial_failures(self):
        with mock.patch.object(runner, "local_directory", return_value=self.local), \
                mock.patch.object(runner, "connection") as connection, \
                mock.patch("sys.stdout", new_callable=io.StringIO) as output:
            self.assertEqual(runner.main(["hosts"]), 0)
            self.assertEqual(len(json.loads(output.getvalue())["hosts"]), 3)
            connection.assert_not_called()

        def status(config, action):
            if config["host"] == runner.HOSTS["mini"]["host"]:
                raise runner.RunnerError("offline")
            return {"platform": "Linux", "window": {"build": [], "suite": []}, "runs": [
                {"id": "active", "state": "running", "phase": "build", "source": {"large": "metadata"}},
                {"id": "done", "state": "passed", "phase": "finished", "steps": ["long history"]}]}

        with mock.patch.object(runner, "local_directory", return_value=self.local), \
                mock.patch.object(runner, "connection", side_effect=status), \
                mock.patch("sys.stdout", new_callable=io.StringIO) as output:
            self.assertEqual(runner.main(["status", "--all"]), 1)
            result = json.loads(output.getvalue())
        self.assertEqual(result["mini"], {"error": "offline"})
        self.assertIn("window", result["ubuntu-6"])
        self.assertIn("window", result["ubuntu-8"])
        self.assertEqual(result["ubuntu-8"]["active_runs"],
                         [{"id": "active", "state": "running", "phase": "build"}])
        self.assertEqual(result["ubuntu-8"]["retained_results"], 1)
        self.assertNotIn("runs", result["ubuntu-8"])


if __name__ == "__main__":
    unittest.main()
